// Core of KA9Q radiod
// downconvert, filter, demodulate, multicast output
// Copyright 2017-2025, Phil Karn, KA9Q, karn@ka9q.net
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <stdbool.h>
#include <locale.h>
#include <signal.h>
#include <getopt.h>
#include <sysexits.h>
#include <strings.h>
#include <fenv.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#include "misc.h"
#include "radio.h"

// Command line and environ params
char const *Config_file;
const char *App_path;
int Verbose;
static char const *Locale = "en_US.UTF-8";
char const *Name; // List of valid config keys in [global] section, for error checking
// Passed by udev when it finds a USB device
int USB_busnum = -1;
int USB_devnum = -1;
char const *Serial;


static void closedown(int);
static void verbosity(int);

#if !defined(NDEBUG) && defined(__linux__)
static void fpe_handler(int sig){
  (void)sig;
  fprintf(stderr,"SIGFPE: floating point exception\n");
  abort();
}
#endif
void enable_ftz_daz(void);
void disable_ftz_daz(void);


// The main program sets up the demodulator parameter defaults,
// overwrites them with command-line arguments and/or state file settings,
// initializes the various local oscillators, pthread mutexes and conditions
// sets up multicast I/Q input and PCM audio output
// Sets up the input half of the pre-detection filter
// starts the RTP input and downconverter/filter threads
// sets the initial demodulation mode, which starts the demodulator thread
// catches signals and eventually becomes the user interface/display loop
int main(int argc,char *argv[]){
  App_path = argv[0];

  VERSION();
#if !defined(NDEBUG)
  fprintf(stderr,"Assertion checking enabled, execution will be slower\n");
#if defined(__linux__)
  fprintf(stderr,"Floating point exception traps enabled\n");
  feclearexcept(FE_ALL_EXCEPT);
  feenableexcept(FE_INVALID|FE_DIVBYZERO);
  signal(SIGFPE,fpe_handler);
#endif
#endif
  enable_ftz_daz(); // avoid denormal floats, they can slow down DSP
#if defined(NATIVE)
  fprintf(stderr,"binary compiled with -march=native, may not be portable to other systems\n");
#endif
  kernel_init();

  setlinebuf(stderr);
#if defined(__linux__)
  // Lock radiod's memory so the kernel never migrates it.  Memory compaction
  // (kcompactd, and the passes kswapd starts after high-order allocation
  // failures) moves ordinary anonymous pages; when it moves the buffer usbfs is
  // copying a finished transfer into, the reader thread waits in
  // migration_entry_wait for the move and the FFT input stalls (20-125 ms, about
  // hourly on a busy host).  MCL_ONFAULT locks pages only as they are touched:
  // radiod reserves gigabytes of address space (thread stacks, malloc arenas) it
  // never uses, and locking all of it up front would pin them.  Locked pages can
  // still be migrated unless vm.compact_unevictable_allowed=0.
  // Needs LimitMEMLOCK=infinity (or CAP_IPC_LOCK); on failure, warn and run on.
#ifndef MCL_ONFAULT
#define MCL_ONFAULT 4
#endif
  if(mlockall(MCL_CURRENT|MCL_FUTURE|MCL_ONFAULT) == 0)
    fprintf(stderr,"memory locked (mlockall current|future|onfault)\n");
  else
    fprintf(stderr,"mlockall failed: %s; memory not locked, it may be migrated (raise LimitMEMLOCK)\n",strerror(errno));
#endif
  struct timespec start_realtime;
  clock_gettime(CLOCK_MONOTONIC,&start_realtime);
  // Set up program defaults
  // Some can be overridden by command line args
  {
    // The display thread assumes en_US.UTF-8, or anything with a thousands grouping character
    // Otherwise the cursor movements will be wrong
    char const * const cp = getenv("LANG");
    if(cp != NULL)
      Locale = cp;
  }
  setlocale(LC_ALL,Locale); // Set either the hardwired default or the value of $LANG if it exists

  // -b, -d, -s might be passed null arguments by systemd, so use optional argument version
  // If used there's **no space** between -b/-d/-s and its argument, that's what getopt wants
  // Don't put these at the end of the option list without a '--' so the config file won't
  // be mistaken as an argument to one of them
  int c;
  while((c = getopt(argc,argv,"N:vVb::d::s::")) != -1){
    switch(c){
    case 's':
      if(optarg != NULL)
	Serial = optarg;
      break;
    case 'b':
      if(optarg != NULL)
	USB_busnum = strtol(optarg,NULL,0);
      break;
    case 'd':
      if(optarg != NULL)
	USB_devnum = strtol(optarg,NULL,0);
      break;
    case 'V': // Already shown above
      exit(EX_OK);
    case 'v':
      Verbose++;
      break;
    case 'N':
      Name = optarg;
      break;
    default: // including 'h'
      fprintf(stderr,"Unknown command line option %c\n",c);
      exit(EX_CONFIG);
    }
  }
  // Graceful signal catch
  signal(SIGINT,closedown);
  signal(SIGQUIT,closedown);
  signal(SIGTERM,closedown);
  signal(SIGPIPE,SIG_IGN);
  signal(SIGUSR1,verbosity);
  signal(SIGUSR2,verbosity);

  if(argc <= optind){
    fprintf(stderr,"Configtable file missing\n");
    exit(EX_CONFIG);
  }
  Config_file = argv[optind];
  if(Name == NULL){
    // Extract name from config file pathname
    Name = argv[optind]; // Ah, just use whole thing
  }
  int const n = loadconfig(Config_file); // All the magic happens here
  if(n < 0){
    fprintf(stderr,"Can't load config file %s\n",Config_file);
    exit(EX_CONFIG);
  }
  fprintf(stderr,"%d static demodulators started\n",n);
  // Measure CPU usage
  int sleep_period = 10;
  struct timespec last_realtime = start_realtime;
  struct timespec last_cputime = {0};
  while(true){
    sleep(sleep_period);
    if(Verbose){
      extern int64_t Min_fft_time;
      extern int64_t Max_fft_time;
      extern int64_t Avg_fft_time;
      extern int64_t Mean_dev;
      fprintf(stderr,"FFT times: min %'lld ns, avg %'lld ns, max %'lld ns, mdev %'lld ns\n",
	      (long long)Min_fft_time,
	      (long long)Avg_fft_time,
	      (long long)Max_fft_time,
	      (long long)Mean_dev);
    }
    if(Verbose){
      struct timespec new_realtime;
      clock_gettime(CLOCK_MONOTONIC,&new_realtime);
      double total_real = new_realtime.tv_sec - start_realtime.tv_sec
	+ 1e-9 * (new_realtime.tv_nsec - start_realtime.tv_nsec);

      struct timespec new_cputime;
      clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&new_cputime);
      double total_cpu = new_cputime.tv_sec + 1e-9 * (new_cputime.tv_nsec);

      double total_percent = 100. * total_cpu / total_real;

      double period_real = new_realtime.tv_sec - last_realtime.tv_sec
	+ 1e-9 * (new_realtime.tv_nsec - last_realtime.tv_nsec);

      double period_cpu =  new_cputime.tv_sec - last_cputime.tv_sec
	+ 1e-9 * (new_cputime.tv_nsec - last_cputime.tv_nsec);

      double period_percent = 100. * period_cpu / period_real;

      last_realtime = new_realtime;
      last_cputime = new_cputime;
      fprintf(stderr,"CPU usage: %.1lf%% since start, %.1lf%% in last %.1lf sec\n",
	      total_percent, period_percent,period_real);
    }
  }
  exit(EX_OK); // Can't happen
}
static void closedown(int a){
  char message[] = "Received signal, shutting down\n";

  ssize_t r = write(2,message,strlen(message));
  (void)r; // shut up compiler
  extern struct frontend Frontend;
  if(Frontend.shutdown)
    (*Frontend.shutdown)(&Frontend);
  sleep(1); // pause for threads to see it
  _exit(a == SIGTERM ? EX_OK : EX_SOFTWARE); // Success when terminated by systemd
}

// Increase or decrease logging level (thanks AI6VN for idea)
static void verbosity(int a){
  if(a == SIGUSR1){
    Verbose++;
    fprintf(stderr,"Verbosity increased to %d\n",Verbose);
  } else if(a == SIGUSR2 && Verbose > 0){
    Verbose--;
    fprintf(stderr,"Verbosity decreased to %d\n",Verbose);
  }
}



#if (defined(__i386__) || defined(__x86_64__)) && (defined(__SSE__) || defined(__AVX__))
#include <xmmintrin.h>
#endif

void enable_ftz_daz(void){
#if (defined(__i386__) || defined(__x86_64__)) && (defined(__SSE__) || defined(__AVX__))
  unsigned int csr = _mm_getcsr();
  csr |= (1u << 15);   // FTZ
  csr |= (1u << 6);    // DAZ
  _mm_setcsr(csr);
#elif defined(__aarch64__)
  unsigned long fpcr;
  __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
  fpcr |= (1ul << 24);          // FZ bit
  __asm__ volatile("msr fpcr, %0" :: "r"(fpcr));
#endif
}

void disable_ftz_daz(void){
#if (defined(__i386__) || defined(__x86_64__)) && (defined(__SSE__) || defined(__AVX__))
  unsigned int csr = _mm_getcsr();
  csr &= ~(1u << 15);
  csr &= ~(1u << 6);
  _mm_setcsr(csr);
#elif defined(__aarch64__)
  unsigned long fpcr;
  __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
  fpcr &= ~(1ul << 24);          // FZ bit
  __asm__ volatile("msr fpcr, %0" :: "r"(fpcr));
#endif
}

#if defined(__i386__) || defined(__x86_64__)
#include <xmmintrin.h>

enum { MXCSR_EX_FLAGS = 0x3Fu, MXCSR_DE = 1u<<1, MXCSR_UE = 1u<<4 };

uint32_t mxcsr_get_and_clear_flags(void){
    uint32_t const x = _mm_getcsr();
    uint32_t const flags = x & MXCSR_EX_FLAGS;
    _mm_setcsr(x & ~MXCSR_EX_FLAGS);
    return flags;
}
#endif
