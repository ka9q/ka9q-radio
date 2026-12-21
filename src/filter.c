// filter using fast convolution (overlap-save) and the FFTW3 FFT package
// for the ka9q-radio 'radiod' program
// Generates transfer functions using Kaiser window
// Optional output decimation by integer factor
// Complex input and transfer functions, complex or real output
// Copyright 2017-2023, Phil Karn, KA9Q, karn@ka9q.net
//#define LIQUID 1 // Experimental use of parks-mcclellan in filter generation
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdbool.h>
#include <limits.h>
#include <pthread.h>
#include <memory.h>
#include <complex.h>
#include <math.h>
#include <fftw3.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include <stdatomic.h>
#if LIQUID
// Otherwise generates a bazillion warnings
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <liquid/liquid.h>
#pragma GCC diagnostic pop
#endif
#include "misc.h"
#include "sched.h"
#include "timing.h"
#include "filter.h"
#include "window.h"
#include "config_paths.h"
#include "defaults.h"

#ifndef STATEDIR
#define STATEDIR "/var/lib/ka9q-radio"
#endif
#define FFT_LOG_FILE "fft.log"
const char *Wisdom_file; // Set in radio.c when reading config file
//#define FILTER_DEBUG 1 // turn on lots of printfs in the window creation code
// Settable from main
char const *System_wisdom_file = "/etc/fftw/wisdomf"; // only valid for float version
int N_worker_threads = 1;
int N_internal_threads = 1; // Usually most efficient
// Desired FFTW planning level
// If wisdom at this level is not present for some filter, the filter parameters are appended to FFT_LOG_FILE for offline wisdom generation
unsigned FFTW_planning_level = FFTW_PATIENT;
static FILE *FFT_log;
// FFTW3 doc strongly recommends doing your own locking around planning routines, so I now am
static pthread_mutex_t FFTW_planning_mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_flag FFTW_init = ATOMIC_FLAG_INIT;
// FFT job descriptor
struct fft_job {
  struct fft_job *next;
  unsigned int jobnum;
  struct filter_in *fin;
  void *input; // either "float complex *" or "float *"
  float complex *output;
  size_t input_dropsize;      // byte counts to drop from cache when FFT finishes
  bool terminate; // set to tell fft thread to quit
  uint64_t start; // stream position of first input sample, for the lateness check
};
#define NTHREADS_MAX 20  // More than I'll ever need

// Did the FFT read its input before the front end overwrote it?
// Nothing stops the input ring from lapping a slow FFT: the job queue has no limit and the writer never looks.
// The FFT then transforms newer samples under an old block number. Every channel gets a full-strength but wrong
// block, and block_drops, which only watches the output side, stays at zero.
// Counts only; the block is still used as before.
// One front end per process, so one set of counters, kept out of struct filter_in to leave the plugins' view of it alone.
static struct {
  struct filter_in *f;          // the front end's filter (nd > 1)
  _Atomic uint64_t written;     // stream position just past the last sample handed over
  uint64_t start;               // stream position of the next job's input; front end thread only
  // The rest belongs to the FFT threads, under mutex
  pthread_mutex_t mutex;
  uint64_t total;               // blocks overwritten since start
  unsigned run;                 // in the current episode
  double run_lag, minute_lag;   // worst lag, seconds
  uint64_t minute_jobs, minute_bad;
  int64_t run_start, minute_start; // gps_time_ns
} Late = { .mutex = PTHREAD_MUTEX_INITIALIZER };

static void late_init(struct filter_in *f){
  Late.f = NULL;
  Late.start = 0;
  atomic_store(&Late.written,(uint64_t)f->impulse_length - 1); // create_filter_input() starts writing here
  Late.f = f;
}
static void late_wrote(struct filter_in const *f,int size){
  if(f == Late.f)
    atomic_fetch_add_explicit(&Late.written,size,memory_order_release);
}
// Call when the FFT has finished with its input
static void late_check(struct filter_in const *f,uint64_t start){
  if(f != Late.f)
    return;
  size_t const item = f->in_type == REAL ? sizeof(float) : sizeof(float complex);
  uint64_t const ring = f->input_buffer_size / item;
  uint64_t const written = atomic_load_explicit(&Late.written,memory_order_acquire);
  // Samples not yet handed over may already be in the ring, so this can miss a marginal case by one transfer
  bool const bad = written > start + ring;
  double const lag = ((double)written - (double)(start + f->points)) / f->ilen; // in blocks
  int64_t const now = gps_time_ns();
  pthread_mutex_lock(&Late.mutex);
  if(Late.minute_start == 0)
    Late.minute_start = now;
  Late.minute_jobs++;
  if(lag > Late.minute_lag)
    Late.minute_lag = lag;
  if(bad){
    if(Late.run++ == 0){
      Late.run_start = now;
      Late.run_lag = 0;
    }
    if(lag > Late.run_lag)
      Late.run_lag = lag;
    Late.total++;
    Late.minute_bad++;
  }
  double const limit = (double)(ring - f->points) / f->ilen;
  // Say it when the FFT has caught up, not while it is behind, unless that takes very long
  if(Late.run != 0 && (!bad || now > Late.run_start + 10 * BILLION)){
    fprintf(stderr,"FFT LATE: %u input blocks overwritten before the FFT read them, over %.2lf s from GPS time %lld ns; worst lag %.1lf blocks, limit %.1lf; total %llu\n",
	    Late.run,(now - Late.run_start) * 1e-9,(long long)Late.run_start,Late.run_lag,limit,(unsigned long long)Late.total);
    Late.run = 0;
  }
  if(!bad && now >= Late.minute_start + 60 * BILLION){
    fprintf(stderr,"FFT margin: worst lag %.2lf of %.1lf blocks in %llu blocks; overwritten +%llu, total %llu\n",
	    Late.minute_lag,limit,(unsigned long long)Late.minute_jobs,(unsigned long long)Late.minute_bad,(unsigned long long)Late.total);
    Late.minute_start = now;
    Late.minute_lag = 0;
    Late.minute_jobs = Late.minute_bad = 0;
  }
  pthread_mutex_unlock(&Late.mutex);
}
struct fft {
  pthread_mutex_t queue_mutex; // protects job_queue
  pthread_cond_t queue_cond;   // signaled when job put on job_queue
  struct fft_job *job_queue;
  pthread_t thread[NTHREADS_MAX];  // Worker threads
};

static struct fft FFT = {
  .queue_mutex = PTHREAD_MUTEX_INITIALIZER,
  .queue_cond = PTHREAD_COND_INITIALIZER
};
// Custom version of malloc that aligns to a cache line
static void *lmalloc(size_t size);
static void fft_init(void);
static void drop_cache(void const *mem,size_t bytes);

// Create allocation followed immediately by its mirror, useful for ring buffers
// size is rounded up to next page boundary
void *mirror_alloc(size_t *truesize, size_t size);
void mirror_free(void **p,size_t size);

// Wrap pointer p to keep it in range (base, base + size), where size is in bytes
// The callers use C casts in a somewhat dodgy fashion, but is OK because size is always a multiple of the page size,
// and there's an integral number of the objects we're pointing to in a page (we hope!!)
static inline void mirror_wrap(void const **p, void const * const base,size_t const size){
  assert(*p >= base); // Shouldn't be THIS low
  assert(*p < base + 2 * size); // Or this high
  if((uint8_t *)*p >= (uint8_t *)base + size)
    *p = (uint8_t *)*p - size;
}


// in MAY be the same as out, meaning a in-place transform.
fftwf_plan plan_complex(int N, float complex *in, float complex *out, int direction, bool preserve){
  bool notify = false;
  pthread_mutex_lock(&FFTW_planning_mutex);
  if(N_internal_threads > 0)
    fftwf_plan_with_nthreads(N_internal_threads);
  unsigned flags = FFTW_WISDOM_ONLY | FFTW_planning_level;
  if(in != out)
    flags |= preserve ? FFTW_PRESERVE_INPUT : FFTW_DESTROY_INPUT;
  fftwf_plan plan = fftwf_plan_dft_1d(N, in, out, direction, flags);
  if(plan == NULL && in != out && !preserve){
    // See if an input-preserving plan exists
    notify = true; // still log the one we really wanted
    flags = FFTW_WISDOM_ONLY | FFTW_planning_level | FFTW_PRESERVE_INPUT;
    plan = fftwf_plan_dft_1d(N, in, out, direction, flags);
  }
  if(plan == NULL){
    notify = true;
    flags = FFTW_ESTIMATE;
    if(in != out)
      flags |= preserve ? FFTW_PRESERVE_INPUT : FFTW_DESTROY_INPUT;
    plan = fftwf_plan_dft_1d(N, in, out, direction, flags);
  }
  pthread_mutex_unlock(&FFTW_planning_mutex);
  if(notify && FFT_log != NULL){
    fprintf(FFT_log,"%c%c%c%d\n",
	    'c',
	    in == out ? 'i' : preserve ? 'o' : 'd', // d now means out of place, input destroying
	    direction == FFTW_FORWARD ? 'f' : 'b',
	    N);
    fflush(FFT_log);
  }
  return plan;
}
fftwf_plan plan_r2c(int N, float *in, float complex *out, bool preserve){
  bool notify = false;
  pthread_mutex_lock(&FFTW_planning_mutex);
  if(N_internal_threads > 0)
    fftwf_plan_with_nthreads(N_internal_threads);
  unsigned flags = FFTW_WISDOM_ONLY | FFTW_planning_level;
  flags |= preserve ? FFTW_PRESERVE_INPUT : FFTW_DESTROY_INPUT;
  fftwf_plan plan = fftwf_plan_dft_r2c_1d(N, in, out, flags);
  if(plan == NULL && !preserve){
    // See if an input-preserving plan exists
    notify = true;
    flags = FFTW_WISDOM_ONLY | FFTW_planning_level | FFTW_PRESERVE_INPUT;
    plan = fftwf_plan_dft_r2c_1d(N, in, out, flags);
  }
  if(plan == NULL){
    notify = true;
    flags = FFTW_ESTIMATE;
    flags |= preserve ? FFTW_PRESERVE_INPUT : FFTW_DESTROY_INPUT;
    plan = fftwf_plan_dft_r2c_1d(N, in, out, flags);
  }
  pthread_mutex_unlock(&FFTW_planning_mutex);
  if(notify && FFT_log != NULL){
    fprintf(FFT_log,"%c%c%c%d\n",
	    'r',
	    preserve ? 'o' : 'd',
	    'f',
	    N);
    fflush(FFT_log);
  }
  return plan;
}
fftwf_plan plan_c2r(int N, float complex *in, float *out, bool preserve){
  bool notify = false;
  pthread_mutex_lock(&FFTW_planning_mutex);
  if(N_internal_threads > 0)
    fftwf_plan_with_nthreads(N_internal_threads);
  unsigned flags = FFTW_WISDOM_ONLY | FFTW_planning_level;
  flags |= preserve ? FFTW_PRESERVE_INPUT : FFTW_DESTROY_INPUT;
  fftwf_plan plan = fftwf_plan_dft_c2r_1d(N, in, out, flags);
  if(plan == NULL && !preserve){
    // See if an input-preserving plan exists
    notify = true;
    flags = FFTW_WISDOM_ONLY | FFTW_planning_level | FFTW_PRESERVE_INPUT;
    plan = fftwf_plan_dft_c2r_1d(N, in, out, flags);
  }
  if(plan == NULL){
    notify = true;
    flags = FFTW_ESTIMATE;
    flags |= preserve ? FFTW_PRESERVE_INPUT : FFTW_DESTROY_INPUT;
    plan = fftwf_plan_dft_c2r_1d(N, in, out, flags);
  }
  pthread_mutex_unlock(&FFTW_planning_mutex);
  if(notify && FFT_log != NULL){
    fprintf(FFT_log,"%c%c%c%d\n",
	    'r',
	    preserve ? 'o' : 'd',
	    'b',
	    N);
    fflush(FFT_log);
  }
  return plan;
}
// FFTW only guarantees thread-safe execution of existing plans. Plan creation
// and destruction must be serialized by the application. Use the same mutex for
// both sides of the plan lifecycle so one demod cannot destroy FFTW planner state
// while another demod is creating or destroying a plan.
void destroy_plan(fftwf_plan *plan){
  if(plan == NULL || *plan == NULL)
    return;
  pthread_mutex_lock(&FFTW_planning_mutex);
  fftwf_destroy_plan(*plan);
  pthread_mutex_unlock(&FFTW_planning_mutex);
  *plan = NULL;
}

// Create fast convolution filters
// The filters are in two parts, filter_in (the master) and filter_out (the slave)
// Filter_in holds the original time-domain input and its frequency domain version
// Filter_out holds the frequency response and decimation information for one of several output filters that can share the same input
// create_filter_input() parameters, shared by all slaves:
// L = input data blocksize
// M = impulse response duration
// in_type = REAL, COMPLEX
// nd = ring buffer depth. 1 implies synchronous use, the same thread writes the input and reads the output
int create_filter_input(struct filter_in *master,int const L,int const M, enum filtertype const in_type, int const nd){
  return create_filter_input_ring(master,L,M,in_type,nd,0);
}
// Same, but with room in the time domain input ring for a single write of up to max_write samples,
// e.g., a whole USB transfer converted in place at input_write_pointer before write_cfilter() is called
// Up to nd-1 FFT jobs may still be reading N samples each behind input_read_pointer, and the M-1 overlap
// and a partial block (wcnt < L) sit ahead of it. nd * N samples covers all that with little left over
// for the write itself, so max_write is added on top. 0 gives the old nd * N ring
int create_filter_input_ring(struct filter_in *master,int const L,int const M, enum filtertype const in_type, int const nd, int const max_write){
  assert(master != NULL);
  assert(master != (void *)-1);
  assert(nd > 0 && nd <= MAX_ND);
  if(nd <= 0 || nd > MAX_ND)
    return -1;
  if(master == NULL)
    return -1;
  assert(max_write >= 0);
  if(max_write < 0)
    return -1;
  assert(L > 0);
  assert(M > 0);
  int const N = L + M - 1;
  size_t const ring = (size_t)nd * N + max_write; // Samples in input ring, before rounding up to whole pages
  size_t const ring_bytes = ring * (in_type == REAL ? sizeof(float) : sizeof(float complex));
  if(master->init && master->ilen == L && master->impulse_length == M && in_type == master->in_type && nd == master->nd
     && master->input_buffer_size >= ring_bytes)
    return 0; // nothing changed

  int const bins = (in_type == COMPLEX) ? N : (N/2 + 1);
  if(bins < 2)
    return -1; // Unreasonably small - will segfault. Can happen if sample rate is garbled

  int old_prio = norealtime(); // No need to hurry
  if(!goodchoice(N))
    fprintf(stderr,"create_filter_input(L=%'d  M=%'d): N=%'d is not an efficient blocksize for FFTW3\n",L,M,N);
  master->points = N;
  // Always do synchronous filter input inline (can also be set optionally for nd > 1)
  master->perform_inline = (nd == 1);
  master->nd = nd;

  for(int i=0; i < MAX_ND; i++)
    FREE(master->fdomain[i]); // Free any old buffers
  for(int i=0; i < nd; i++){
    master->completed_jobs[i] = UINT_MAX; // So startup won't drop any blocks
    master->fdomain[i] = lmalloc(sizeof(float complex) * bins);
    if(master->fdomain[i] == NULL){
      for(int j=0; j < i; j++)
	FREE(master->fdomain[j]);
      realtime(old_prio);
      return -1;
    }
  }
  master->bins = bins;
  master->ilen = L;
  master->impulse_length = M;
#if !defined(__linux__) || !defined(SYS_futex)
  if(!master->init){
    pthread_mutex_init(&master->filter_mutex,NULL);
    pthread_cond_init(&master->filter_cond,NULL);
    master->init = true;
  }
#endif
  fft_init();
  switch(in_type){
  case SPECTRUM:
    realtime(old_prio);
    return -1; // Not valid on input type
  default:
    assert(false); // shouldn't happen
    realtime(old_prio);
    return -1;
  case COMPLEX:
    master->in_type = COMPLEX;
    // Allocate input_buffer_size bytes immediately followed by its mirror
    mirror_free(&master->input_buffer, master->input_buffer_size); // no op if input_buffer is already NULL
    master->input_buffer = mirror_alloc(&master->input_buffer_size, ring_bytes);
    assert(master->input_buffer != NULL && master->input_buffer_size != 0);
    memset(master->input_buffer,0, master->input_buffer_size);
    master->input_read_pointer.c = master->input_buffer;              // FFT starts reading here
    master->input_write_pointer.c = master->input_read_pointer.c + (M-1); // start writing here
    master->input_read_pointer.r = NULL;
    master->input_write_pointer.r = NULL;
    destroy_plan(&master->fwd_plan);
    master->fwd_plan = plan_complex(N,master->input_read_pointer.c, master->fdomain[0], FFTW_FORWARD, true);
    assert(master->fwd_plan != NULL);
    break;
  case REAL:
    master->in_type = REAL;
    mirror_free(&master->input_buffer, master->input_buffer_size);
    master->input_buffer = mirror_alloc(&master->input_buffer_size, ring_bytes);
    assert(master->input_buffer != NULL && master->input_buffer_size != 0);
    memset(master->input_buffer,0, master->input_buffer_size);
    master->input_read_pointer.r = master->input_buffer;
    master->input_write_pointer.r = master->input_read_pointer.r + (M-1); // start writing here
    master->input_read_pointer.c = NULL;
    master->input_write_pointer.c = NULL;
    destroy_plan(&master->fwd_plan);
    master->fwd_plan = plan_r2c(N,master->input_read_pointer.r, master->fdomain[0], true);
    assert(master->fwd_plan != NULL);
    break;
  }
  if(nd > 1)
    late_init(master);
  realtime(old_prio);
  return 0;
}
/* create an instance of an output filter stage attached to some common master stage
   Many output filters can share a common input, each with its own frequency shift, response, output sample rate and type
   But all must operate at the same block rate and with M limited to the time domain overlap in the master

   The number of IFFT frequency points N = L + M - 1; L = length of data, M = length of filter impulse response in time domain
   In the master, L and M refer to the input sample rate Rm; in the slave they refer to the output rate Rs
   I.e., Nm / Ns = Rm / Rs = Lm / Ls = (Mm - 1) / (Ms - 1), where M-1 is the filter 'order' (one less than the # of FIR taps)

   master = pointer to associated shared master (input) filter
   slave->response is the complex frequency response; it is set later with set_filter()
     This is always complex, even if the input and/or output are real in the time domain
     However the length is shorter for real output because the complex spectrum is symmetrical around DC
     response array length = Ns = Ls + Ms - 1 when output is complex
                           = Ns/2 + 1 = (Ls + Ms - 1)/2+1 when output is real
     Must be SIMD-aligned and will be freed by delete_filter()

   len = number of time domain points in output = Ls
   out_type = REAL, COMPLEX, or SPECTRUM (dummy for spectrum analyzer)

   All demodulators currently require COMPLEX output because a complex exponential is applied to the time domain
   output for fine frequency tuning
   Before fine tuning was added, SSB(CW) could (and did) use the REAL mode since the imaginary component is unneeded
   and the c2r IFFT is faster

   Baseband FM audio filtering for de-emphasis and PL separation can use REAL output because there's no baseband fine tuning

   An output filter must not be used after its master is deleted, a segfault will occur
*/
int create_filter_output(struct filter_out *slave,struct filter_in * master,int len, enum filtertype out_type){
  assert(master != NULL && slave != NULL && (out_type == SPECTRUM || len > 0));
  if(master == NULL || slave == NULL || (out_type != SPECTRUM && len <= 0))
    return -1;

  if(slave->master == master && slave->olen == len && slave->out_type == out_type && slave->init)
    goto done; // nothing changed

  if(out_type == SPECTRUM)
    len = 0;
  // N / L = Total FFT points / time domain points
  int const N = master->ilen + master->impulse_length - 1;
  int const L = master->ilen;
#if defined(__linux__) && defined(SYS_futex)
  // for future experimentation
  // 0x55555555 or 0xaaaaaaaa means "wake up only every other frame (2 phases)"
  // 0x49249249 wake every 3rd frame (approximately)
  // 0x11111111 / 0x22222222 / 0x44444444 / 0x88888888 means wake on every 4th frame (4 phases), etc
  slave->futex_mask = 0xffffffff; // Always wake for now
#endif
  slave->olen = len;
  slave->points = (int)((long)len * N / L);
  if(((long)len * N % L) != 0){
    fprintf(stderr,"Invalid filter output length %d (fft size %d) for input N=%d, L=%d\n",len,slave->points,N,L);
    return -1;
  }
  if(!slave->init){
    pthread_mutex_init(&slave->response_mutex,NULL);
    slave->init = true;
    // First time through all allocations should be empty
    assert(slave->response == NULL);
    assert(slave->fdomain == NULL);
    assert(slave->rev_plan == NULL);
    assert(slave->output_buffer.c == NULL);
    assert(slave->output_buffer.r == NULL);
  } else {
    // Free old buffers and plan, we'll need new ones
    pthread_mutex_lock(&slave->response_mutex);
    FREE(slave->response);
    pthread_mutex_unlock(&slave->response_mutex);
    FREE(slave->fdomain);
    destroy_plan(&slave->rev_plan);
    FREE(slave->output_buffer.c);
    FREE(slave->output_buffer.r);
    slave->output.r = NULL;
    slave->output.c = NULL;
  }
  // Share all but output fft bins, response, output and output type
  slave->master = master;
  slave->out_type = out_type;
  set_filter_weights(slave,1.0,0.0); // defaults select A input only, can be changed by set_filter_weights(). Used only when beam == true
  switch(slave->out_type){
  default:
  case COMPLEX: // note fall-through
    {
      slave->bins = slave->points;
      slave->fdomain = lmalloc(sizeof(float complex) * slave->bins);
      assert(slave->fdomain != NULL);
      if(slave->fdomain == NULL)
	return -1;
      slave->output_buffer.c = lmalloc(sizeof(float complex) * slave->points);
      assert(slave->output_buffer.c != NULL);
      if(slave->output_buffer.c == NULL){
	FREE(slave->fdomain);
	return -1;
      }
      slave->output.c = slave->output_buffer.c + slave->bins - len;
      int old_prio = norealtime(); // Could this cause a priority inversion?
      slave->rev_plan = plan_complex(slave->points,slave->fdomain,slave->output_buffer.c,FFTW_BACKWARD, false);
      realtime(old_prio);
      if(slave->rev_plan == NULL){
	FREE(slave->output_buffer.c);
	FREE(slave->fdomain);
	return -1;
      }
    }
    break;
  case SPECTRUM: // Like complex, but no IFFT or output time domain buffer
    // Recent change: spectrum will read directly from master frequency bins
    // Also don't set up an IFFT
    break;
  case REAL:
    {
      slave->bins = slave->points / 2 + 1;
      slave->fdomain = lmalloc(sizeof(float complex) * slave->bins);
      assert(slave->fdomain != NULL);
      if(slave->fdomain == NULL)
	return -1;
      slave->output_buffer.r = lmalloc(sizeof(float) * slave->points);
      assert(slave->output_buffer.r != NULL);
      if(slave->output_buffer.r == NULL){
	FREE(slave->fdomain);
	return -1;
      }
      slave->output.r = slave->output_buffer.r + slave->points - len;
      int old_prio = norealtime();
      slave->rev_plan = plan_c2r(slave->points,slave->fdomain,slave->output_buffer.r, false);
      realtime(old_prio);
      if(slave->rev_plan == NULL){
	FREE(slave->output_buffer.r);
	FREE(slave->fdomain);
	return -1;
      }
    }
    break;
  }
  if(slave->points != 0 && !goodchoice(slave->points)){
    int const ell = slave->olen;
    int const overlap = slave->points / (slave->points - ell);
    int const step = overlap;

    for(int nn = slave->points + step; nn < master->ilen + master->impulse_length - 1; nn += step){
      if(goodchoice(nn)){
	int nell = (int)((int64_t)nn * ell / slave->points); // nn * ell exceeds INT_MAX for outputs above ~2.3 MHz at 20 ms blocks
	int nm = nn - nell + 1;
	fprintf(stderr,"create_filter_output: N=%d is not an efficient blocksize for FFTW3.",slave->points);
	fprintf(stderr," Next good choice is N = %d (L=%d, M=%d); set samprate = %d * blockrate\n",nn,nell,nm,nell);
	break;
      }
    }
  }
 done:;
  // Start with the block after the newest one the FFT workers have finished, not with
  // master->next_jobnum. next_jobnum is the next block the input thread will *submit*;
  // when the FFT workers fall behind (e.g., a loaded Pi 5 with an RX888) the job queue
  // grows without limit, and a new output starting at next_jobnum blocked in
  // execute_filter_output() until the whole backlog drained - minutes after a day of
  // uptime - so a newly created channel never answered its first command or sent RTP,
  // while channels that already existed kept working.
  // Every completed_jobs[] entry is UINT_MAX at startup, so this still yields job 0 then.
  {
    uint32_t newest = atomic_load_explicit(&master->completed_jobs[0], memory_order_acquire);
    for(int i=1; i < master->nd; i++){
      uint32_t const j = atomic_load_explicit(&master->completed_jobs[i], memory_order_acquire);
      if((int)(j - newest) > 0)
	newest = j;
    }
    slave->next_jobnum = newest + 1;
  }
  return 0;
}
// Assist with choosing good blocksizes for FFTW3
static const int small_primes[6] = {2, 3, 5, 7, 11, 13};
static long factor_small_primes(long n, int exponents[6]);
/**
 * Factor n into the primes 2,3,5,7,11,13.
 * exponents[] should be an array of length 6, each slot will hold
 *   the exponent for 2,3,5,7,11,13 respectively.
 *
 * Return value:
 *   - If the returned value is 1, then n was fully factored by {2,3,5,7,11,13}.
 *   - Otherwise, the leftover (return value) is the part that couldn't
 *     be factored into those primes.
 */
static long factor_small_primes(long n, int exponents[6]){
  if(n <= 0)
    return 0; // avoid looping if n == 0
  // Divide out each prime in turn
  for (int i = 0; i < 6; i++) {
    exponents[i] = 0;
    while (n % small_primes[i] == 0) {
      exponents[i]++;
      n /= small_primes[i];
    }
  }
  return n;  // The remainder is what's left
}
// Is this a good blocksize for FFTW3?
// Any number of factors of 2, 3, 5, 7 plus one of either 11 or 13
bool goodchoice(long n){
  int exponents[6];
  long r = factor_small_primes(n,exponents);
  return (r == 1) && (exponents[4] + exponents[5] <= 1); // note boolean return
}
unsigned ceil_pow2(uint32_t x) {
  if (x <= 1)
    return 1;
  x--;
  x |= x >> 1;
  x |= x >> 2;
  x |= x >> 4;
  x |= x >> 8;
  x |= x >> 16;
  return x + 1u;
}
// Apply notch filters in the frequency domain to the output of a forward FFT
// When a list exists, DC is implicitly at the end
static void apply_notch_filters(struct notch_state *notches,float complex *output){
  if(notches == NULL || output == NULL)
    return;
  while(true){
    notches->state += notches->alpha * (output[notches->bin] - notches->state);
    output[notches->bin] -= notches->state;
    if(notches->bin == 0)
      break; // DC entry is last
    notches++;
  }
}

int64_t Min_fft_time = 0x7fffffffffffffff;
int64_t Max_fft_time = 0;
int64_t Avg_fft_time = 0;
int64_t Mean_dev = 0;

// Worker thread(s) that actually execute FFTs
// Used for input FFTs since they tend to be large and CPU-consuming
// Lets the input thread process the next input block in parallel on another core
// Frees the input buffer and the job descriptor when done
void *run_fft(void *p){
  pthread_detach(pthread_self());
  pthread_setname("fft");
  (void)p; // Unused
  realtime(1 + DEFAULT_PRIO); // one notch above channels, but below input thread
  stick_core();
  bool terminate = false;
  do {
    // Get next job
    pthread_mutex_lock(&FFT.queue_mutex);
    while(FFT.job_queue == NULL)
      pthread_cond_wait(&FFT.queue_cond,&FFT.queue_mutex);
    struct fft_job *job = FFT.job_queue;
    FFT.job_queue = job->next;
    pthread_mutex_unlock(&FFT.queue_mutex);
    struct filter_in * const f = job->fin;
    struct timespec t0 = {0};
    clock_gettime(CLOCK_MONOTONIC, &t0); // start of measurement
    if(job->input != NULL && job->output != NULL && f->fwd_plan != NULL){
      switch(f->in_type){
      case COMPLEX:
	fftwf_execute_dft(f->fwd_plan, job->input, job->output);
	break;
      case REAL:
	fftwf_execute_dft_r2c(f->fwd_plan, job->input, job->output);
	break;
      default:
	break;
      }
      late_check(f,job->start);
    }
    drop_cache(job->input,job->input_dropsize);
    // Apply notches, if any
    if(f->notches != NULL)
      apply_notch_filters(f->notches,job->output);
    // Stop timer before we block
    struct timespec t1 = {0};
    clock_gettime(CLOCK_MONOTONIC, &t1);
    // Signal we're done with this job
    int const in = job->jobnum % f->nd;
    atomic_store_explicit(&f->completed_jobs[in], job->jobnum, memory_order_release);
#if defined(__linux__) && defined(SYS_futex)
    uint32_t phase = atomic_fetch_add_explicit(&f->completion_counter, 1, memory_order_release);
    uint32_t mask = 1U << (phase & 31);
    syscall(SYS_futex, &f->completion_counter, FUTEX_PRIVATE_FLAG | FUTEX_WAKE_BITSET, INT_MAX, NULL, NULL, mask);
#else
    // Use conventional posix condition variable and mutex
    pthread_mutex_lock(&f->filter_mutex);
    pthread_cond_broadcast(&f->filter_cond);
    pthread_mutex_unlock(&f->filter_mutex);
#endif
    terminate = job->terminate; // Don't use job pointer after free
    FREE(job);

    // Compute timing statistics
    int64_t ns = t1.tv_nsec - t0.tv_nsec + 1000000000LL * (t1.tv_sec - t0.tv_sec);

    if(ns > Max_fft_time)
      Max_fft_time = ns;
    if(ns < Min_fft_time)
      Min_fft_time = ns;
    int64_t dev =  ns - Avg_fft_time ;
    Avg_fft_time += dev >> 4; // alpha = 1/16
    Mean_dev += (llabs(dev) - Mean_dev) >> 4;    // alpha = 1/16
  } while (!terminate);
  return NULL;
}
// Execute the input side of a filter:
// We use the FFTW3 functions that specify the input and output arrays
int execute_filter_input(struct filter_in * const f){
  assert(f != NULL);
  if(f == NULL)
    return -1;
  if(f->perform_inline){ // f->nd == 1 implies perform_inline = true
    // Just execute it here
    unsigned const jobnum = f->next_jobnum++;
    int const in = jobnum % f->nd;
    float complex * const output = f->fdomain[in];
    switch(f->in_type){
    default:
    case COMPLEX:
      {
	float complex * const input = f->input_read_pointer.c;
	f->input_read_pointer.c += f->ilen;
	mirror_wrap((void *)&f->input_read_pointer.c, f->input_buffer, f->input_buffer_size);
	fftwf_execute_dft(f->fwd_plan, input, output);
	drop_cache(input,f->ilen * sizeof *input);
      }
      break;
    case REAL:
      {
	float * const input = f->input_read_pointer.r;
	f->input_read_pointer.r += f->ilen;
	mirror_wrap((void *)&f->input_read_pointer.r, f->input_buffer, f->input_buffer_size);
	fftwf_execute_dft_r2c(f->fwd_plan, input, output);
	drop_cache(input, f->ilen * sizeof *input);
      }
      break;
    }
    // Apply notches, if any
    if(f->notches != NULL)
      apply_notch_filters(f->notches,output);
    // Signal we're done with this job
    f->samples_by_job[in] = f->sample_index;
    atomic_store_explicit(&f->completed_jobs[in], jobnum, memory_order_release);
#if defined(__linux__) && defined(SYS_futex)
    uint32_t phase = atomic_fetch_add_explicit(&f->completion_counter, 1, memory_order_release);
    uint32_t mask = 1U << (phase & 31);
    syscall(SYS_futex, &f->completion_counter, FUTEX_PRIVATE_FLAG | FUTEX_WAKE_BITSET, INT_MAX, NULL, NULL, mask);
#else
    pthread_mutex_lock(&f->filter_mutex);
    pthread_cond_broadcast(&f->filter_cond);
    pthread_mutex_unlock(&f->filter_mutex);
#endif
    f->sample_index += f->ilen;
    return 0;
  }
  struct fft_job *job = calloc(1,sizeof(struct fft_job)); // Otherwise create a new one
  // A descriptor from the free list won't be blank, but we set everything below
  assert(job != NULL);
  if(job == NULL)
    return -1;
  job->fin = f;
  job->jobnum = f->next_jobnum++; // Can wrap, hence jobnum is unsigned
  int const in = job->jobnum % f->nd;
  job->output = f->fdomain[in];
  f->samples_by_job[in] = f->sample_index;
  f->sample_index += f->ilen;
  job->terminate = false;
  if(f == Late.f){
    job->start = Late.start;
    Late.start += f->ilen;
  }
  // Set up the job and next input buffer
  // We're assuming that the time-domain pointers we're passing to the FFT are always aligned the same
  // as we increment the FFT pointer by f->ilen (L) modulo the mirror buffer size.
  // They seem to be as long as ilen (L) has several factors of 2. For the real->complex transform,
  // each element is 4 bytes long, so if L is divisible by 8 then the pointers will be aligned to 64 bytes,
  // the usual size of a cache line. For complex->complex transforms, L has to be divisible by 4.
  switch(f->in_type){
  default:
  case COMPLEX:
    job->input = f->input_read_pointer.c;
    job->input_dropsize = f->ilen * sizeof *f->input_read_pointer.c;
    f->input_read_pointer.c += f->ilen;
    mirror_wrap((void *)&f->input_read_pointer.c,f->input_buffer,f->input_buffer_size);
    break;
  case REAL:
    job->input = f->input_read_pointer.r;
    job->input_dropsize = f->ilen * sizeof *f->input_read_pointer.r;
    f->input_read_pointer.r += f->ilen;
    mirror_wrap((void *)&f->input_read_pointer.r,f->input_buffer,f->input_buffer_size);
    break;
  }
  assert(job->input != NULL); // Should already be allocated in create_filter_input, or in our last call
  // Append job to worker queue, wake FFT worker thread
  struct fft_job *jp_prev = NULL;
  pthread_mutex_lock(&FFT.queue_mutex);
  for(struct fft_job *jp = FFT.job_queue; jp != NULL; jp = jp->next)
    jp_prev = jp;
  if(jp_prev)
    jp_prev->next = job;
  else
    FFT.job_queue = job; // Head of list
  pthread_cond_signal(&FFT.queue_cond); // Alert only one FFT worker
  pthread_mutex_unlock(&FFT.queue_mutex);
  return 0;
}
/* Execute the output side of a filter:
   1 - wait for a forward FFT job to complete
   frequency domain data is in a circular queue 'nd' buffers deep to tolerate scheduling jitter

   2 - multiply the selected frequency bin range by the filter frequency response
   This is the hard part; handle all combinations of real/complex input/output, wraparound, etc

   3 - convert back to time domain with IFFT

   'shift' is the number of FFT bins to shift *down*; a positive 'shift' means that a positive input
   frequency will become zero frequency on output
   if master->nd == 1, then don't block for data; the input and output sides are used in the same thread
*/
int execute_filter_output(struct filter_out * const slave,int const shift){
  assert(slave != NULL);
  if(slave == NULL)
    return -1;
  slave->blocks_skipped = 0; // ahead of every return, so a stale skip is never applied twice
  // We do have to modify the master's data structure, notably mutex locks
  // So the dereferenced pointer can't be const
  struct filter_in * restrict const master = slave->master;
  if(master == NULL) // Not an assert, can happen transiently
    return -1;
  assert(slave->out_type == SPECTRUM || (slave->rev_plan != NULL && slave->bins > 0));
  assert(slave->out_type != NONE);
  assert(master->in_type != NONE);
  assert(master->fdomain != NULL);
  assert(master->bins > 0);
  // DC and positive frequencies up to nyquist frequency are same for all types
  assert(slave->out_type == SPECTRUM || malloc_usable_size(slave->fdomain) >= slave->bins * sizeof(*slave->fdomain));
  int in;
  if(master->nd < 2){
    // If master was written by this same thread, don't wait; just grab the latest
    slave->next_jobnum = master->next_jobnum - 1;
    in = slave->next_jobnum % master->nd;
  } else {
    // Wait for output data
    in = slave->next_jobnum % master->nd;
    // If this is already the one we're waiting for, don't block. Just keep going
    uint32_t curjob;
#if defined(__linux__) && defined(SYS_futex)
    while(true){
      uint32_t const notification = atomic_load_explicit(&master->completion_counter, memory_order_acquire);
      curjob = atomic_load_explicit(&master->completed_jobs[in], memory_order_acquire);
      if((int)(curjob - slave->next_jobnum) >= 0)
	break; // it's ready, or we've fallen behind
      int const ret = syscall(SYS_futex, &master->completion_counter, FUTEX_PRIVATE_FLAG | FUTEX_WAIT_BITSET, notification, NULL, NULL, slave->futex_mask);
      (void)ret;
      assert(ret == 0 || errno == EAGAIN || errno == EINTR || errno == ETIMEDOUT);
    }
#else
    curjob = atomic_load_explicit(&master->completed_jobs[in], memory_order_acquire);
    if((int)(curjob - slave->next_jobnum) < 0){
      pthread_mutex_lock(&master->filter_mutex);
      while(curjob = atomic_load_explicit(&master->completed_jobs[in], memory_order_acquire),
	    (int)(slave->next_jobnum - curjob) > 0) // re-read completed jobs
	pthread_cond_wait(&master->filter_cond, &master->filter_mutex);
      pthread_mutex_unlock(&master->filter_mutex);
    }
#endif
    // can have values 0, master->nd, 2*master->nd, ...
    int const blocks_behind = (int)(curjob - slave->next_jobnum);
    if(blocks_behind >= (int)(2 * master->nd)){
      // Too far behind, just reset and continue with what's there
      // I suppose I could look for the oldest available block
      slave->block_drops += blocks_behind; // there's a minor race here that might undercount the dropped blocks, but no big deal
      slave->blocks_skipped = blocks_behind; // no output for these; the caller must advance its timestamps by them
      slave->next_jobnum = curjob;
    } else if(blocks_behind >= (int)master->nd){
      // the fft writer has lapped the ring buffer. Return a block of zeros and count a drop
      // Need to limit this in case the thread was suspended for a long time, eg, because the front end was out of range
      slave->block_drops++;
      slave->next_jobnum++;
      if(slave->output_buffer.r != NULL)
	memset(slave->output_buffer.r, 0, slave->points * sizeof *slave->output_buffer.r);
      if(slave->output_buffer.c != NULL)
	memset(slave->output_buffer.c, 0, slave->points * sizeof *slave->output_buffer.c);
      return 0;
    }
  }
  // We don't modify the master's output data, we create our own
  float complex const * restrict const m_fdomain = master->fdomain[in];
  slave->sample_index = master->samples_by_job[in];
  slave->next_jobnum++;
  assert(m_fdomain != NULL); // Should always be master frequency data
  // In spectrum mode we'll read directly from the input queue. Don't forget the 3dB scale when the input is real
  pthread_mutex_lock(&slave->response_mutex); // Don't let it change while we're using it
  float complex * restrict const s_fdomain = slave->fdomain;
  float complex const * restrict const s_response = slave->response;
  int const s_bins = slave->bins;
  int const m_bins = master->bins;
  if(s_fdomain == NULL || s_response == NULL || m_bins == 0 || s_bins == 0){
    pthread_mutex_unlock(&slave->response_mutex);
    return 0;
  }
  /* Multiply the requested frequency segment by the frequency response
     Although frequency domain data is always complex, this is complicated because
     we have to handle the four combinations of the filter input and output time domain data
     being either real or complex.

     In ka9q-radio the input depends on the SDR front end, while the output is complex
     (even for SSB) because of the fine tuning frequency shift after conversion
     back to the time domain. So while real output is supported it is not well tested.
  */
  if(master->in_type == COMPLEX && slave->out_type == COMPLEX){
    // Complex -> complex (e.g., fobos (in VHF/UHF mode), funcube, airspyhf, sdrplay)
    // Preconditions: s_bins > 0, m_bins > 0; dst does not alias either input.
    const int lo = -(m_bins / 2);
    const int hi = lo + m_bins;       // Exclusive upper frequency bound
    int wp = (s_bins + 1) / 2; // Most-negative output bin
    if (wp == s_bins)
      wp = 0;                     // Handles s_bins == 1
    int q = shift - s_bins / 2;
    int remaining = s_bins;
    while (remaining > 0) {
      // Never cross the destination/response array boundary.
      int count = min(s_bins - wp, remaining);
      if (q < lo) {
	// Below the master's frequency range.
	count = min(count, lo-q);
	memset(&s_fdomain[wp], 0, count * sizeof *s_fdomain);
      } else if (q >= hi) {
	// Above the master's frequency range.
	memset(&s_fdomain[wp], 0, count * sizeof *s_fdomain);
      } else {
	// Valid source bins; stop at its array wrap or upper limit.
	const int rp = q < 0 ? q + m_bins : q;
	count = min(count,m_bins - rp);
	count = min(count,hi - q);
	if(slave->beam){
	  // Special bins can occur only at the start of this span.
	  const float complex alpha = slave->alpha;
	  const float complex beta = slave->beta;
	  int i = 0;
	  if(rp == 0 || ((m_bins % 2) == 0 && rp == m_bins / 2)) {
	    s_fdomain[wp] =  ((alpha+beta) * crealf(m_fdomain[rp]) + (alpha-beta) * cimagf(m_fdomain[rp]))  * s_response[wp];
	    i = 1;
	  }
	  for(; i < count; ++i)
	    s_fdomain[wp + i] = (alpha * m_fdomain[rp+i] + beta * conjf(m_fdomain[m_bins - (rp+i)])) * s_response[wp + i];
	} else { // not beam
	  for(int i = 0; i < count; ++i)
	    s_fdomain[wp + i] = m_fdomain[rp + i] * s_response[wp + i];
	}
      }
      q += count;
      remaining -= count;
      wp += count;
      if (wp == s_bins)
	wp = 0;
    }
  } else if(master->in_type == COMPLEX && slave->out_type == REAL){
    const int lo = -(m_bins / 2);
    const int hi = lo + m_bins;
    int si = 0;
    while(si < s_bins){
      int count = s_bins - si;
      const int positive = shift + si;
      const int negative = shift - si;
      // -1 means this source contributes zero throughout the span.
      int rp = -1;
      int rn = -1;
      // Forward source: positive increases with si.
      if(positive < lo){
	count = min(count, lo - positive);
      } else if(positive < hi){
	rp = positive;
	if(rp < 0)
	  rp += m_bins;
	count = min(count, hi - positive);
	count = min(count, m_bins - rp);
      }
      // If positive >= hi, it stays out of range.
      // Mirrored source: negative decreases with si.
      if(negative >= hi){
	count = min(count, negative - hi + 1);
      } else if(negative >= lo){
	rn = negative;
	if(rn < 0)
	  rn += m_bins;
	count = min(count, negative - lo + 1);
	count = min(count, rn + 1);
      }
      // If negative < lo, it stays out of range.
      if(rp >= 0 && rn >= 0){
	for(int i = 0; i < count; ++i)
	  s_fdomain[si + i] = 0.5f * s_response[si + i] * (m_fdomain[rp + i] + conjf(m_fdomain[rn - i]));
      } else if(rp >= 0){
	for(int i = 0; i < count; ++i)
	  s_fdomain[si + i] = 0.5f * s_response[si + i] * m_fdomain[rp + i];
      } else if(rn >= 0){
	for(int i = 0; i < count; ++i)
	  s_fdomain[si + i] = 0.5f * s_response[si + i] * conjf(m_fdomain[rn - i]);
      } else {
	memset(&s_fdomain[si], 0, (size_t)count * sizeof *s_fdomain);
      }
      si += count;
    }
    // Enforce real-valued self-conjugate output bins.
    __imag__ s_fdomain[0] = 0;
    if ((slave->points % 2) == 0)
      __imag__ s_fdomain[s_bins - 1] = 0; // nyquist bin is real when N is even
  } else if(master->in_type == REAL && slave->out_type == REAL){
    // Real -> real (e.g. in wfm stereo decoding)
    // shift is unlikely to be non-zero because of the frequency folding, but handle it anyway
    // Valid output indices satisfy:
    // 0 <= si < s_bins && 0 <= si + shift < m_bins.
    int first = max(0, -shift);
    first = min(first, s_bins);
    int last = max(m_bins - shift, first);  // Exclusive
    last = min(last, s_bins);
    if(first > 0)
      memset(s_fdomain, 0, (size_t)first * sizeof *s_fdomain);
    for(int si = first; si < last; ++si)
      s_fdomain[si] = m_fdomain[si + shift] * s_response[si];
    if(last < s_bins)
      memset(&s_fdomain[last], 0, (size_t)(s_bins - last) * sizeof *s_fdomain);
    __imag__ s_fdomain[0] = 0.0f; // DC is always real
    if((slave->points % 2) == 0)
      __imag__ s_fdomain[s_bins - 1] = 0.0f; // Same for the nyquist bin, if there is one
  } else if(master->in_type == REAL && slave->out_type == COMPLEX){
    /* Real->complex (e.g., rx888, fobos (direct sample mode), airspy R2)
       This can be tricky. We treat the input as complex with Hermitian symmetry (both positive and negative spectra)
       If shift >= 0, the input spectrum is positive and right-side up (e.g., rx888, fobos direct sampling)
       If shift < 0, the input spectrum is negative and inverted (e.g., Airspy R2, Hydra SDR)
       Don't cross input DC as this doesn't seem useful; just blank the output
       For real inputs, set_filter scales +3dB to account for the half energy in the implicit negative spectrum
    */
    const bool inverted = shift < 0;
    const int lo = inverted ? 1 - m_bins : 0;
    const int hi = inverted ? 1 : m_bins;  // Exclusive
    int wp = (s_bins+1) / 2;
    if(wp == s_bins)
      wp = 0;                          // Handles s_bins == 1
    int q = shift - s_bins / 2;
    int remaining = s_bins;
    while(remaining > 0){
      // Stop at the output/response array boundary.
      int count = min(s_bins - wp, remaining);
      if(q < lo){
	// Below the selected input range.
	count = min(lo - q, count);
	memset(&s_fdomain[wp], 0, (size_t)count * sizeof *s_fdomain);
      } else if (q >= hi){
	// Above the selected input range.
	memset(&s_fdomain[wp], 0, (size_t)count * sizeof *s_fdomain);
      } else {
	// Stop before leaving the selected input range.
	count = min(hi - q, count);
	if(inverted){
	  const int rp = -q;
	  for (int i = 0; i < count; ++i)
	    s_fdomain[wp + i] = conjf(m_fdomain[rp - i]) * s_response[wp + i];
	} else {
	  const int rp = q;
	  for (int i = 0; i < count; ++i)
	    s_fdomain[wp + i] = m_fdomain[rp + i] * s_response[wp + i];
	}
      }
      q += count;
      remaining -= count;
      wp += count;
      if (wp == s_bins)
	wp = 0;
    }
  }
  if(slave->isb && slave->out_type == COMPLEX){
    // Unpack LSB and USB to I and Q
    // Needs a notch around DC to avoid ripple - need to add this
    assert(malloc_usable_size(s_fdomain) >= s_bins * sizeof(*s_fdomain));
    for(int p=1,dn=s_bins-1; p < s_bins/2; p++,dn--){
      assert(p >= 0 && p < s_bins);
      assert(dn >= 0 && dn < s_bins);
      float complex const pos = s_fdomain[p];
      float complex const neg = s_fdomain[dn];

      s_fdomain[p]  = pos + conjf(neg);
      s_fdomain[dn] = neg - conjf(pos);
    }
    s_fdomain[0] = 0; // Must be a null at DC
  }
  // Zero out Nyquist bin
  // Only a complex output with an even bin count has one at s_bins/2
  // For a real output that index is mid-band (fs/4); its Nyquist bin is s_bins-1, already forced real above
  if(slave->out_type == COMPLEX && (s_bins % 2) == 0)
    s_fdomain[s_bins/2] = 0; // ?necessary?
  pthread_mutex_unlock(&slave->response_mutex); // release response[]
  // And finally back to the time domain
  fftwf_execute(slave->rev_plan); // Note: c2r version destroys m_fdomain[], but it's not used again anyway
  // Drop the cache in the first M-1 points of the time domain buffer that we'll discard
  if(slave->out_type == REAL)
    drop_cache(slave->output_buffer.r,(slave->points - slave->olen) * sizeof (*slave->output_buffer.r));
  else
    drop_cache(slave->output_buffer.c,(slave->points - slave->olen) * sizeof (*slave->output_buffer.c));
  return 0;
}
int set_filter_weights(struct filter_out *out,float complex i_weight, float complex q_weight){
  if(out == NULL)
    return -1;
  // Check filter is in BEAM output mode?
  out->alpha = 0.5f * (i_weight - I * q_weight);
  out->beta = 0.5f * (i_weight + I * q_weight);
  return 0;
}
int delete_filter_input(struct filter_in * master){
  if(master == NULL)
    return -1;
#if !defined(__linux__) || !defined(SYS_futex)
  ASSERT_UNLOCKED(&master->filter_mutex);
  pthread_mutex_destroy(&master->filter_mutex);
  pthread_cond_destroy(&master->filter_cond);
#endif
  destroy_plan(&master->fwd_plan);
  mirror_free(&master->input_buffer,master->input_buffer_size); // Don't use free() !
  for(int i=0; i < master->nd; i++)
    FREE(master->fdomain[i]);
  memset(master,0,sizeof(*master)); // Wipe it all
  return 0;
}
int delete_filter_output(struct filter_out *slave){
  if(slave == NULL)
    return -1;
  ASSERT_UNLOCKED(&slave->response_mutex);
  if(slave->init)
    pthread_mutex_destroy(&slave->response_mutex);
  destroy_plan(&slave->rev_plan);
  // Only one will be non-null but it doesn't hurt to free both
  FREE(slave->output_buffer.c);
  FREE(slave->output_buffer.r);
  FREE(slave->response);
  FREE(slave->fdomain);
  memset(slave,0,sizeof(*slave)); // Wipe it all
  return 0;
}
/* Set up a filter with a specified complex bandpass response
   Uses a Kaiser-windowed sinc function - new as of March 2025
   This can occasionally be called with slave == NULL at startup, so don't abort
   NB: 'low' and 'high' are *fractional* frequencies relative to the output sample rate, i.e., -0.5 < f < +0.5
   If invoked on a demod that hasn't run yet, slave->master will be NULL so check for that and quit;
   the filter should get set up when it actually starts (thanks N5TNL for bug report)
   If you provide your own filter response, ensure that it drops to nil well below the Nyquist rate
   to prevent aliasing. Remember that decimation reduces the Nyquist rate by the decimation ratio.
    The set_filter() function uses Kaiser windowing for this purpose
*/
int set_filter(struct filter_out * const slave,float low,float high,float const kaiser_beta){
  if(slave == NULL || isnan(low) || isnan(high) || isnan(kaiser_beta) || slave->master == NULL)
    return -1;
  if(slave->out_type == REAL){
    // Filter edges crossing DC not allowed for real output
    low = fabsf(low);
    high = fabsf(high);
  }
  // Swap if necessary
  if(low > high){
    float tmp = low;
    low = high;
    high = tmp;
  }
  // Limit filter range to Nyquist rate
  low = low < -0.5f ? -0.5f : low > +0.5f ? +0.5f : low;
  high = high < -0.5f ? -0.5f : high > +0.5f ? +0.5f : high;
  // Total number of time domain points
  int const N = slave->points;
  int const L = slave->olen;
  int const M = N - L + 1; // Length of impulse response in time domain
  if(M < 2)
    return -1; // bogus
  // Real lowpass filter with cutoff = 1/2 bandwidth
  float const bw2 = (high == low) ? .0001f : fabsf(high - low)/2.0f;
  float const center = (high + low)/2.0f;
#if FILTER_DEBUG
  fprintf(stderr,"filter %p low %lf high %lf, center %lf bw/2 %lf kaiser %lf\n", slave, low, high, center, bw2, kaiser_beta);
#endif
  float *kaiser_window = malloc(M * sizeof *kaiser_window);
  make_kaiserf(kaiser_window, M, kaiser_beta);
  normalize_windowf(kaiser_window, M); // probably unnecessary, is normalized below

  // Form complex impulse response by generating kaiser-windowed sinc pulse and shifting to desired center freq
  float complex * response = lmalloc(N * sizeof *response);
  assert(response != NULL);
  assert(((uintptr_t)response & 63u) == 0);
  if(response == NULL){
    FREE(kaiser_window);
    return -1;
  }
  fftwf_plan fwd_filter_plan = plan_complex(N, response, response, FFTW_FORWARD, true);
  assert(fwd_filter_plan != NULL);
  if(fwd_filter_plan == NULL){
    FREE(kaiser_window);
    FREE(response);
    return -1;
  }
  memset(response, 0, N * sizeof *response);
  float window_gain = 0;
  for(int i = 0; i < M; i++){ // build windowed sinc in first M points of N
    float const n = i - (float)(M-1)/2.0f;
    float const r = kaiser_window[i] * 2.0f * bw2 * sincf(2.0f * bw2 * n);
    window_gain += r;
    response[i] = cispif(2.0f * center * n) * r;
#if FILTER_DEBUG
    float complex const z = response[i];
    fprintf(stderr,"response[%d] = %g %c j%g\n", i, crealf(z), signbit(cimagf(z)) ? '-' : '+', fabsf(cimagf(z)));
#endif
  }
  FREE(kaiser_window);
  // gain corrections:
  // 1. real inputs require +3dB for half the power in the implicit negative spectrum
  // 2. the windowed sinc has some loss
  // 3. The un-normalized forward FFT has an implicit power gain of N
  float const gain = (slave->master->in_type == REAL ? M_SQRT2f : 1.0f)
    / (window_gain *  slave->master->points);
  assert(isfinite(gain) && gain != 0);
  for(int i = 0; i < M; i++)
    response[i] *= gain; // Normalize for the window gain
  assert(((uintptr_t)response & 63u) == 0);
  fftwf_execute(fwd_filter_plan);
  destroy_plan(&fwd_filter_plan);
#if FILTER_DEBUG
  {
    for(int i=0; i < N; i++)
      fprintf(stderr,"response[%d] = %g + j%g\n",i,__real__ response[i],__imag__ response[i]);
  }
#endif
  // Hot swap with existing response, if any, using mutual exclusion
  pthread_mutex_lock(&slave->response_mutex);
  float complex * tmp = slave->response;
  slave->response = response;
  pthread_mutex_unlock(&slave->response_mutex);
  FREE(tmp);
  return 0;
}
// One-time setup of FFT: import wisdom, start worker threads
static void fft_init(void){
  if(atomic_flag_test_and_set_explicit(&FFTW_init, memory_order_relaxed))
    return;

  fprintf(stderr,"FFTW version: %s\n", fftwf_version);
  char fft_file[PATH_MAX];
  snprintf(fft_file,sizeof fft_file,"%s/%s", STATEDIR, FFT_LOG_FILE);
  FFT_log = fopen(fft_file,"a");
  if(FFT_log == NULL)
    fprintf(stderr,"Can't append to %s: %s\n", fft_file, strerror(errno));

  if(N_internal_threads > 0)
    fftwf_init_threads();
  bool const sr = fftwf_import_system_wisdom();
  fprintf(stderr,"fftwf_import_system_wisdom() %s\n",sr ? "succeeded" : "failed");
  if(!sr && access(System_wisdom_file,R_OK) == -1) // Would really like to use AT_EACCESS flag
    fprintf(stderr,"%s not readable: %s\n", System_wisdom_file, strerror(errno));

  if(Wisdom_file == NULL){
    // In case it's not set by the main program (eg, packetd)
    static char default_wisdom_file[PATH_MAX];
    snprintf(default_wisdom_file,sizeof default_wisdom_file, "%s/%s", STATEDIR, "wisdom");
    Wisdom_file = default_wisdom_file;
  }
  bool const lr = fftwf_import_wisdom_from_filename(Wisdom_file);
  fprintf(stderr,"fftwf_import_wisdom_from_filename(%s) %s\n",Wisdom_file, lr ? "succeeded" : "failed");
  if(!lr && access(Wisdom_file,R_OK) == -1)
    fprintf(stderr,"%s not readable: %s\n", Wisdom_file, strerror(errno));

  // Also try to read arch-specific wisdom file
  char arch_wisdom_file[PATH_MAX];
  snprintf(arch_wisdom_file, sizeof arch_wisdom_file, "%s-%s%s", Wisdom_file, fftwf_version, N_internal_threads > 0 ? "-threaded" : "");
  bool const lra = fftwf_import_wisdom_from_filename(arch_wisdom_file);
  fprintf(stderr,"fftwf_import_wisdom_from_filename(%s) %s\n", arch_wisdom_file,lra ? "succeeded" : "failed");
  if(!lra && access(arch_wisdom_file,R_OK) == -1)
    fprintf(stderr,"%s not readable: %s\n", arch_wisdom_file, strerror(errno));

  // Start FFT worker thread(s)
  if(N_worker_threads > NTHREADS_MAX){
    fprintf(stderr,"fft-threads=%d too high, limiting to %d\n", N_worker_threads, NTHREADS_MAX);
    N_worker_threads = NTHREADS_MAX;
  }
  for(int i=0; i < N_worker_threads; i++)
    pthread_create(&FFT.thread[i], NULL, run_fft, NULL);
}
int write_cfilter(struct filter_in *f, float complex const *buffer,int const size){
  assert(f != NULL);
  if(f == NULL)
    return -1;
  if((f->wcnt + size) * sizeof *buffer >= f->input_buffer_size)
    return -1; // Write is so large it wrapped the input buffer. Should handle this more cleanly
  // Even though writes can now wrap past the primary copy of the input buffer, their start should always be in it
  assert((void *)(f->input_write_pointer.c) >= f->input_buffer);
  assert((void *)(f->input_write_pointer.c) < f->input_buffer + f->input_buffer_size);
  if(buffer != NULL)
    memcpy(f->input_write_pointer.c, buffer, size * sizeof *buffer);
  f->input_write_pointer.c += size;
  mirror_wrap((void *)&f->input_write_pointer.c, f->input_buffer, f->input_buffer_size);
  f->wcnt += size;
  late_wrote(f,size);
  bool executed = false;
  while(f->wcnt >= f->ilen){
    f->wcnt -= f->ilen;
    execute_filter_input(f);
    executed = true;
  }
  return executed;
}
int write_rfilter(struct filter_in *f, float const *buffer,int const size){
  assert(f != NULL);
  if(f == NULL)
    return -1;
  if((f->wcnt + size) * sizeof *buffer >= f->input_buffer_size)
    return -1; // Write is so large it wrapped the input buffer. Should handle this more cleanly
  // Even though writes can now wrap past the primary copy of the input buffer, their start should always be in it
  assert((void *)(f->input_write_pointer.r) >= f->input_buffer);
  assert((void *)(f->input_write_pointer.r) < f->input_buffer + f->input_buffer_size);
  if(buffer != NULL)
    memcpy(f->input_write_pointer.r, buffer, size * sizeof *buffer);
  f->input_write_pointer.r += size;
  mirror_wrap((void *)&f->input_write_pointer.r, f->input_buffer, f->input_buffer_size);
  f->wcnt += size;
  late_wrote(f,size);
  bool executed = false;
  while(f->wcnt >= f->ilen){
    f->wcnt -= f->ilen;
    execute_filter_input(f);
    executed = true;
  }
  return executed;
};
// Write complex sample to input side of filter
int put_cfilter(struct filter_in * restrict const f,float complex const s){ // Complex
  assert((void *)(f->input_write_pointer.c) >= f->input_buffer);
  assert((void *)(f->input_write_pointer.c) < f->input_buffer + f->input_buffer_size);
  *f->input_write_pointer.c++ = s;
  mirror_wrap((void *)&f->input_write_pointer.c, f->input_buffer,f->input_buffer_size);
  late_wrote(f,1);
  if(++f->wcnt >= f->ilen){
    f->wcnt -= f->ilen;
    execute_filter_input(f);
    return 1; // may now execute filter output without blocking
  }
  return 0;
}

int put_rfilter(struct filter_in * restrict const f,float const s){
  assert((void *)(f->input_write_pointer.r) >= f->input_buffer);
  assert((void *)(f->input_write_pointer.r) < f->input_buffer + f->input_buffer_size);
  *f->input_write_pointer.r++ = s;
  mirror_wrap((void *)&f->input_write_pointer.r, f->input_buffer,f->input_buffer_size);
  late_wrote(f,1);
  if(++f->wcnt >= f->ilen){
    f->wcnt -= f->ilen;
    execute_filter_input(f);
    return 1; // may now execute filter output without blocking
  }
  return 0;
}

// Suggest running fftwf-wisdom to generate some FFTW3 wisdom
void suggest(int size, int dir, int clex){
  FILE *out = FFT_log ? FFT_log : stderr;
  fprintf(out,"%co%c%d\n",
	  clex == COMPLEX ? 'c' : 'r',
	  dir == FFTW_FORWARD ? 'f' : 'b',
	  size);
  fflush(out);
}
// Custom version of malloc that aligns to a cache line
// This is 64 bytes on most modern machines, including the x86 and the ARM 2711 (Pi 4)
// This is stricter than a float complex or double complex, which is required by fftwf/fftw
static void *lmalloc(size_t size){
  void *ptr = NULL;
  int r;
  if((r = posix_memalign(&ptr,64,size)) == 0){
    assert(ptr != NULL); // should not return NULL if r == 0
    return ptr;
  }
  errno = r;
  fprintf(stderr,"lmalloc(%llu) failed!\n",(unsigned long long)size);
  assert(false);
  return NULL;
}
// Memory support routines for ka9q-radio, particularly the FFT mirror ring buffers
// A mirror buffer is a block of allocated memory that appears twice consecutively in virtual address space
// Very useful for ring buffers to be accessed by a function that can only handle a linear array, like a FFT
// The Linux version tries to use "huge" pages for blocks larger than 2MB (which they usually are for the FFTs)
// Linux and non-Linux are sufficiently different to warrant two separate routines

static size_t round_to_page(size_t size);

#if __linux__
static void *mirror_alloc_huge(size_t *rsize, size_t size);
static void *mirror_alloc_small(size_t *rsize, size_t size);

// Try huge pages if the request is at least 2MB (the size of huge pages on Linux)
void *mirror_alloc(size_t *rsize, size_t size){
  size_t const huge = 2 * 1024 * 1024;
  size_t rounded_size = round_to_page(size);
  void *p = NULL;

  if(rounded_size >= huge){
    p = mirror_alloc_huge(rsize, size);
    if(p != NULL)
      return p;
  }
  return mirror_alloc_small(rsize, size); // not a big enough request, or huge attempt failed
}

// Allocate using huge pages, typically 2MB on Linux
static void *mirror_alloc_huge(size_t *rsize, size_t size){
  int fd = memfd_create("mirror_alloc",MFD_HUGETLB | MFD_CLOEXEC);
  if(fd == -1){
    fprintf(stderr,"memfd_create(MFD_HUGETLB) failed: %s\n",strerror(errno));
    return NULL;
  }
  size_t const huge = 2 * 1024 * 1024;
  imaxdiv_t const r = imaxdiv(size, (intmax_t)huge);
  size_t pages = r.quot;
  if(r.rem != 0)
    pages++;
  size_t const rounded_size = pages * huge;
  if(ftruncate(fd,rounded_size) != 0){
    fprintf(stderr,"mirror_alloc_huge ftruncate(%lu) failed: %s\n",rounded_size, strerror(errno));
    close(fd);
    *rsize = 0;
    return NULL;
  }
  // Reserve virtual space for buffer + mirror
  uint8_t *base = mmap(NULL,rounded_size * 2, PROT_NONE, MAP_HUGETLB | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); // Retry normal
  if(base == MAP_FAILED){
    fprintf(stderr,"mirror_alloc_huge first mmap failed: %s\n", strerror(errno));
    close(fd);
    *rsize = 0;
    return NULL; // failed
  }
  // Create first appearance of buffer
  uint8_t *nbase = mmap(base, rounded_size, PROT_READ|PROT_WRITE, MAP_HUGETLB | MAP_FIXED | MAP_SHARED, fd, 0);
  if(nbase == MAP_FAILED || nbase != base){
    fprintf(stderr,"mirror_alloc_huge second mmap failed(%p): %s\n", nbase, strerror(errno));
    close(fd);
    munmap(base,rounded_size * 2);
    *rsize = 0;
    return NULL;
  }
  // Create mirror immedately after first
  uint8_t *mirror = mmap(base + rounded_size, rounded_size, PROT_READ|PROT_WRITE, MAP_HUGETLB | MAP_FIXED | MAP_SHARED, fd, 0);
  if(mirror != base + rounded_size){
    fprintf(stderr,"mirror_alloc_huge third mmap failed(%p): %s\n", mirror, strerror(errno));
    close(fd);
    munmap(base,rounded_size * 2);
    *rsize = 0;
    return NULL;
  }
  close(fd); // No longer needed after all memory maps are in place
  *rsize = rounded_size;
  return base;
}

// Allocate using ordinary pages, typically 4K on x86 and ARM, or 16K on newer ARMs
static void *mirror_alloc_small(size_t *rsize, size_t size){
  size_t rounded_size = round_to_page(size);
  int fd = memfd_create("mirror_alloc",MFD_CLOEXEC);
  if(fd == -1){
    fprintf(stderr,"memfd_create failed: %s\n",strerror(errno));
    *rsize = 0;
    return NULL;
  }
  if(ftruncate(fd,rounded_size) != 0){
    fprintf(stderr,"mirror_alloc_small ftruncate(%lu) failed: %s\n", rounded_size, strerror(errno));
    close(fd);
    *rsize = 0;
    return NULL;
  }
  // Reserve virtual space for buffer + mirror
  uint8_t *base = mmap(NULL,rounded_size * 2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); // Retry normal
  if(base == MAP_FAILED){
    fprintf(stderr,"mirror_alloc_small first mmap failed: %s\n", strerror(errno));
    close(fd);
    *rsize = 0;
    return NULL; // failed
  }
  // Create first appearance of buffer
  uint8_t *nbase = mmap(base, rounded_size, PROT_READ|PROT_WRITE, MAP_FIXED | MAP_SHARED, fd, 0);
  if(nbase != base){
    fprintf(stderr,"mirror_alloc_small second mmap failed(%p): %s\n",nbase, strerror(errno));
    close(fd);
    munmap(base,rounded_size * 2);
    *rsize = 0;
    return NULL;
  }
  // Create mirror immedately after first
  uint8_t *mirror = mmap(base + rounded_size, rounded_size, PROT_READ|PROT_WRITE, MAP_FIXED | MAP_SHARED, fd, 0);
  if(mirror != base + rounded_size){
    fprintf(stderr,"mirror_alloc_small third mmap failed(%p): %s\n", mirror, strerror(errno));
    close(fd);
    munmap(base,rounded_size * 2);
    *rsize = 0;
    return NULL;
  }
  close(fd); // No longer needed after all memory maps are in place
  *rsize = rounded_size;
  return base;
}

#else // macos, etc

void *mirror_alloc(size_t *tsize, size_t size){
  *tsize = round_to_page(size); // mmap requires even number of pages

  char path[] = "/tmp/cb-XXXXXX";
  int fd = mkstemp(path);
  unlink(path);
  if(fd < 0){
    fprintf(stderr,"mirror_alloc mkstemp failed: %s\n", strerror(errno));
    perror("mirror_alloc mkstemp");
    return NULL;
  }
  if(ftruncate(fd,*tsize) != 0){
    fprintf(stderr,"mirror_alloc ftruncate(%lu) failed: %s\n",*tsize, strerror(errno));
    close(fd);
    return NULL;
  }
  // Reserve virtual space for buffer + mirror
  uint8_t *base = mmap(NULL,*tsize * 2, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0); // Retry normal
  if(base == MAP_FAILED){
    fprintf(stderr,"mirror_alloc first mmap failed: %s\n", strerror(errno));
    close(fd);
    return NULL; // failed
  }
  // Create first appearance of buffer
  uint8_t *nbase = mmap(base, *tsize, PROT_READ|PROT_WRITE, MAP_FIXED|MAP_SHARED, fd, 0);
  if(nbase != base){
    fprintf(stderr,"mirror_alloc second mmap failed: %s\n", strerror(errno));
    close(fd);
    munmap(base,*tsize * 2);
    return NULL;
  }
  // Create mirror immedately after first
  uint8_t *mirror = mmap(base + *tsize, *tsize, PROT_READ|PROT_WRITE, MAP_FIXED|MAP_SHARED, fd, 0);
  if(mirror != base + *tsize){
    fprintf(stderr,"mirror_alloc third mmap failed: %s\n", strerror(errno));
    munmap(base, *tsize * 2);
    close(fd);
    return NULL;
  }
  close(fd); // No longer needed after all memory maps are in place
  return base;
}
#endif

// Round 'size' up to next whole number of system pages
static size_t round_to_page(size_t size){
  size_t pagesize = getpagesize();
  assert(pagesize != 0);
  imaxdiv_t const r = imaxdiv(size,(intmax_t)pagesize);
  size_t pages = r.quot;
  if(r.rem != 0)
    pages++;
  return pages * pagesize;
}

void mirror_free(void **p,size_t size){
  if(p == NULL || *p == NULL)
    return;
  munmap(*p, size * 2);
  *p = NULL; // Nail pointer
}


#if 0
// Miscellaneous, alternate and experimental code, currently unused
// Send terminate job to FFT thread
// We never actually kill a FFT thread (which is why it's turned off) but it's here if we ever do
static void terminate_fft(struct filter_in *f){
  struct fft_job * const job = calloc(1,sizeof(struct fft_job));
  assert(job != NULL);
  job->terminate = true;
  // Append job to queue, wake FFT thread
  struct fft_job *jp_prev = NULL;
  pthread_mutex_lock(&FFT.queue_mutex);
  for(struct fft_job *jp = FFT.job_queue; jp != NULL; jp = jp->next)
    jp_prev = jp;
  if(jp_prev)
    jp_prev->next = job;
  else
    FFT.job_queue = job; // Head of list
  pthread_cond_broadcast(&FFT.queue_cond); // Alert FFT thread
  pthread_mutex_unlock(&FFT.queue_mutex);
}
// currently unused
// Return smallest integer greater than N with no factors > 7
// Useful for determining efficient FFT sizes
uint32_t nextfastfft(uint32_t n){
  // Do all internal arithmetic in 64 bits to avoid wraparound
  uint64_t result = 4288306050; // == 2 * 3^6 * 5^2 * 7^6, largest integer < 2^32 with small factors (biggest possible 32-bit result)
  if(n >= result)
    return 0; // Error
  for(uint64_t f7=1; f7 < result; f7 *= 7){
    for(uint64_t f5=f7; f5 < result; f5 *= 5){
      for(uint64_t f3=f5; f3 < result; f3 *= 3){
	for(uint64_t f2=f3; f2 < result; f2 *= 2){
	  if(f2 > n){
	    result = f2;
	    break;
	  }
	}
      }
    }
  }
  return (uint32_t)result;
}
#endif

#if DROP_ENABLE
static size_t linesize(){
#ifdef _SC_LEVEL1_DCACHE_LINESIZE
    long const sz = sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
    if (sz > 0)
      return (size_t) sz;
#endif
    return 64;  // Default fallback
}

#if __x86_64__
static void drop_cache(void const *mem,size_t bytes){
  uint8_t const *p = (uint8_t *)mem;
  static size_t line = 0;
  if(line == 0)
    line = linesize();
  for(unsigned int i = 0; i < bytes; i += line){
    asm volatile ("clflushopt (%0)" :: "r" (p) : "memory"); // need to check that we have clflushopt
    p += line;
  }
  asm volatile ("sfence" ::: "memory");
}
#elif __aarch64__
static void drop_cache(void const *mem,size_t bytes){
  uint8_t const *p = (uint8_t *)mem;
  static size_t line = 0;
  if(line == 0)
    line = linesize();
  for(unsigned int i = 0; i < bytes; i += line){
    asm volatile ("dc civac, %0" :: "r" (p) : "memory");
    p += line;
  }
  asm volatile ("dsb ish");  // Ensure completion
}
#else
static void drop_cache(void const *mem,size_t bytes){
  (void)mem;
  (void)bytes;
}

#endif

#else
static void drop_cache(void const *mem,size_t bytes){
  (void)mem;
  (void)bytes;
}
#endif // DROP_ENABLE
