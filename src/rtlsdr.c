/**
 * @file
 * @author Phil Karn, KA9Q
 * @brief device driver for RTL-SDR
 * @copyright 2023
 * @verbatim
 * Built-in driver for RTL-SDR in radiod
 * Adapted from old rtlsdrd.c
 * @endverbatim
**/

#include <assert.h>
#include <pthread.h>
#include <rtl-sdr.h>
#include <errno.h>
#include <iniparser/iniparser.h>
#include <sysexits.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <unistd.h>

#include "misc.h"
#include "radio.h"
#include "config.h"
#include "sched.h"
#include "defaults.h"

// Define USE_NEW_LIBRTLSDR to use my version of librtlsdr with rtlsdr_get_freq()
// that corrects for synthesizer fractional-N residuals. If not defined, we do the correction
// here assuming an R820 tuner (the most common)
#undef USE_NEW_LIBRTLSDR

//#define REMOVE_DC 1

// Internal clock is 28.8 MHz, and 1.8 MHz * 16 = 28.8 MHz
#define DEFAULT_SAMPRATE (1800000)

// Time in 100 ms update intervals to wait between gain steps
static int const HOLDOFF_TIME = 2;

#if 0 // Reimplement this someday
// Configurable parameters
// decibel limits for power
static float const DC_alpha = 1.0e-6;  // high pass filter coefficient for DC offset estimates, per sample
static float const AGC_upper = -20;
static float const AGC_lower = -40;
#endif

static float Power_smooth = 0.05; // Calculate this properly someday

// Global variables set by command line options
extern char const *App_path;
extern int Verbose;
extern char const *Description;

enum state {
  STOPPED,
  STARTING,
  STOPPING,
  RUNNING
};
struct sdr {
  struct frontend *frontend;
  struct rtlsdr_dev *device;    // Opaque pointer

  int dev;
  char serial[256];

  bool bias; // Bias tee on/off
  int direct_sampling; // 0 - disable, 1 - I input, 2 - Q input

  // AGC
  bool agc;
  int holdoff_counter; // Time delay when we adjust gains
  int gain;      // Gain passed to manual gain setting
  float scale;         // Scale samples for #bits and front end gain

  // Sample statistics
  //  int clips;  // Sample clips since last reset
  //  float DC;      // DC offset for real samples

  pthread_t read_thread;
  _Atomic enum state state;
};

static char const *Rtlsdr_keys[] = {
  "agc",
  "bias",
  "calibrate",
  "description",
  "device",
  "direct_sampling",
  "frequency",
  "gain",
  "hardware",
  "library",
  "samprate",
  "serial",
  NULL
};


static double set_correct_freq(struct sdr *sdr,double freq);
//static void do_rtlsdr_agc(struct sdr *);
static void rx_callback(uint8_t *buf,uint32_t len, void *ctx);
static double true_freq(uint64_t freq);


int rtlsdr_setup(struct frontend *frontend,dictionary const * const dictionary,char const *section){
  assert(dictionary != NULL);

  struct sdr * const sdr = (struct sdr *)calloc(1,sizeof(struct sdr));
  assert(sdr != NULL);
  // Cross-link generic and hardware-specific control structures
  sdr->frontend = frontend;
  frontend->context = sdr;

  {
    char const *device = config_getstring(dictionary,section,"device",section);
    if(strcasecmp(device,"rtlsdr") != 0)
      return -1; // Not for us
  }
  config_validate_section(stderr,dictionary,section,Rtlsdr_keys,NULL);
  sdr->dev = -1;
  {
    char const *p = config_getstring(dictionary,section,"description",Description ? Description : "rtl-sdr");
    if(p != NULL){
      strlcpy(frontend->description,p,sizeof(frontend->description));
      Description = p;
    }
  }
  {
    unsigned const device_count = rtlsdr_get_device_count();
    if(device_count < 1){
      fprintf(stderr,"No RTL-SDR devices\n");
      return -1;
    }
    struct {
      char manufacturer[256];
      char product[256];
      char serial[256];
    } devices[device_count];

    // List all devices
    fprintf(stderr,"Found %d RTL-SDR device%s:\n",device_count,device_count > 1 ? "s":"");
    for(unsigned int i=0; i < device_count; i++){
      rtlsdr_get_device_usb_strings(i,devices[i].manufacturer,devices[i].product,devices[i].serial);
      fprintf(stderr,"#%d (%s): %s %s %s\n",i,rtlsdr_get_device_name(i),
	      devices[i].manufacturer,devices[i].product,devices[i].serial);
    }
    char const * const p = config_getstring(dictionary,section,"serial",NULL);
    if(p == NULL){
      // Use first one, if any
      sdr->dev = 0;
    } else {
      for(unsigned int i=0; i < device_count; i++){
	if(strcasecmp(p,devices[i].serial) == 0){
	  sdr->dev = i;
	  break;
	}
      }
    }
    if(sdr->dev < 0){
      fprintf(stderr,"RTL-SDR serial %s not found\n",p);
      return -1;
    }
    strlcpy(sdr->serial,devices[sdr->dev].serial,sizeof(sdr->serial));
    fprintf(stderr,"Using RTL-SDR #%d, serial %s\n",sdr->dev,sdr->serial);
  }
  {
    int const ret = rtlsdr_open(&sdr->device,sdr->dev);
    if(ret != 0){
      fprintf(stderr,"rtlsdr_open(%d) failed: %d\n",sdr->dev,ret);
      return -1;
    }
  }
  {
    int ngains = rtlsdr_get_tuner_gains(sdr->device,NULL);
    int gains[ngains];
    rtlsdr_get_tuner_gains(sdr->device,gains);

    uint32_t rtl_freq = 0,tuner_freq = 0;
    int const ret = rtlsdr_get_xtal_freq(sdr->device,&rtl_freq,&tuner_freq);
    if(ret != 0)
      fprintf(stderr,"rtlsdr_get_xtal_freq failed\n");
    fprintf(stderr,"RTL freq %'u, tuner freq %'u, tuner type %'d, tuner gains",(unsigned)rtl_freq,(unsigned)tuner_freq,
	    rtlsdr_get_tuner_type(sdr->device));
    for(int i=0; i < ngains; i++)
      fprintf(stderr," %'d",gains[i]);
    fprintf(stderr,"\n");
  }

  sdr->direct_sampling = config_getint(dictionary, section, "direct_sampling", 0);
  rtlsdr_set_direct_sampling(sdr->device, sdr->direct_sampling);
  rtlsdr_set_offset_tuning(sdr->device,0); // Leave the DC spike for now
  rtlsdr_set_freq_correction(sdr->device,0); // don't use theirs, only good to integer ppm
  rtlsdr_set_tuner_bandwidth(sdr->device, 0); // Auto bandwidth
  rtlsdr_set_agc_mode(sdr->device,0);

  sdr->agc = config_getboolean(dictionary,section,"agc",false);

  if(sdr->agc){
    rtlsdr_set_tuner_gain_mode(sdr->device,0);  // auto gain mode (i.e., the firmware does it)
    sdr->gain = 0;
    frontend->rf_gain = 0; // needs conversion to dB
    sdr->holdoff_counter = HOLDOFF_TIME;
  } else {
    rtlsdr_set_tuner_gain_mode(sdr->device,1); // manual gain mode (i.e., we do it)
    sdr->gain = (int)(config_getfloat(dictionary,section,"gain",0) * 10.0f);
    rtlsdr_set_tuner_gain(sdr->device,sdr->gain);
    frontend->rf_gain = sdr->gain / 10.0f;
  }
  sdr->scale = scale_AD(frontend);
  sdr->bias = config_getboolean(dictionary,section,"bias",false);
  {
    int ret = rtlsdr_set_bias_tee(sdr->device,sdr->bias);
    if(ret != 0){
      fprintf(stderr,"rtlsdr_set_bias_tee(%d) failed\n",sdr->bias);
    }
  }
  frontend->samprate = config_getint(dictionary,section,"samprate",DEFAULT_SAMPRATE);
  if(frontend->samprate <= 0){
    fprintf(stderr,"Invalid sample rate, reverting to default\n");
    frontend->samprate = DEFAULT_SAMPRATE;
  }
  {
    int ret = rtlsdr_set_sample_rate(sdr->device,(uint32_t)frontend->samprate);
    if(ret != 0){
      fprintf(stderr,"rtlsdr_set_sample_rate(%lf) failed\n",frontend->samprate);
    }
  }
  double init_frequency = 0;
  {
    char const *p = config_getstring(dictionary,section,"frequency",NULL);
    if(p != NULL)
      init_frequency = parse_frequency(p,false);
  }
  frontend->calibrate = config_getdouble(dictionary,section,"calibrate",0);
  frontend->rf_level_cal = NAN; // uncalibrated, probably varies wildly with frequency
  if(init_frequency != 0){
    set_correct_freq(sdr,init_frequency);
    frontend->lock = true;
  }
  fprintf(stderr,"%s, samprate %'lf Hz, agc %d, gain %d, bias %d, direct sampling %d, init freq %'.3lf Hz, calibrate %.3lg\n",
	  frontend->description,frontend->samprate,sdr->agc,sdr->gain,sdr->bias,sdr->direct_sampling,
	  init_frequency, frontend->calibrate);

 // Just estimates - get the real number somewhere
  frontend->min_IF = -0.47f * frontend->samprate;
  frontend->max_IF = 0.47f * frontend->samprate;
  frontend->isreal = false; // Make sure the right kind of filter gets created!
  frontend->bitspersample = 8;
  return 0;
}


static void *rtlsdr_read_thread(void *arg){
  struct sdr * const sdr = arg;
  struct frontend * const frontend = sdr->frontend;

  stick_core();
  rtlsdr_reset_buffer(sdr->device);
  int r = rtlsdr_read_async(sdr->device,rx_callback,frontend,0,16*16384); // blocks
  if(r == 0)
    return NULL;

  exit(EX_NOINPUT); // non-neg return is a hardware failure?
  return NULL;
}


int rtlsdr_startup(struct frontend * const frontend){
  struct sdr * const sdr = frontend->context;
  while(true){
    enum state s = STOPPED;
    if(atomic_compare_exchange_strong(&sdr->state,&s,STARTING))
      break;
    if(s == RUNNING)
      return 0; // Already running
    usleep(10000); // 10 ms
  }
  sdr->scale = scale_AD(frontend); // set scaling now that we know the forward FFT size
  pthread_create(&sdr->read_thread,NULL,rtlsdr_read_thread,sdr);
  atomic_store(&sdr->state,RUNNING);
  fprintf(stderr,"rtlsdr running\n");
  return 0;
}

#if 1
// Not sure how to do this because I don't have an explicit monitor or callback context thread with a loop
// that can be conditioned on sdr->state
int rtlsdr_shutdown(struct frontend * const frontend){
  struct sdr * const sdr = (struct sdr *)frontend->context;
  while(true){
    enum state s = RUNNING;
    if(atomic_compare_exchange_strong(&sdr->state,&s,STOPPING))
      break;
    if(s == STOPPED)
      return 0;
    usleep(10000);
  }
  rtlsdr_cancel_async(sdr->device);
  pthread_join(sdr->read_thread,NULL);
  atomic_store(&sdr->state,STOPPED);
  fprintf(stderr,"rtlsdr stopped\n");
  return 0;
}
#endif

// Callback called with incoming receiver data from A/D
static void rx_callback(uint8_t * const buf, uint32_t len, void * const ctx){
  int sampcount = len/2;
  float energy = 0;
  struct frontend *frontend = ctx;
  struct sdr *sdr = (struct sdr *)frontend->context;
  float complex *wptr = frontend->in.input_write_pointer.c;
  // A transfer can be longer than the filter input ring, so hand over each block as it fills
  int room = frontend->in.ilen - frontend->in.wcnt; // Samples left in the current block
  int n = 0;

  for(int i=0; i < sampcount; i++){
    if(buf[2*i] == 0 || buf[2*i] == 255){
      frontend->overranges++;
      frontend->samp_since_over = 0;
    } else
      frontend->samp_since_over++;

    if(buf[2*i+1] == 0 || buf[2*i+1] == 255){
      frontend->overranges++;
      frontend->samp_since_over = 0;
    } else
      frontend->samp_since_over++;
    // Excess-128
    float complex samp = CMPLXF((int)buf[2*i] - 128.f, (int)buf[2*i+1] - 128.f);
    energy += cnrmf(samp);
    wptr[n++] = sdr->scale * samp;
    if(n == room){
      write_cfilter(&frontend->in,NULL,n); // Block complete: update write pointer, invoke FFT
      wptr = frontend->in.input_write_pointer.c;
      room = frontend->in.ilen;
      n = 0;
    }
  }
  write_cfilter(&frontend->in,NULL,n); // Update write pointer for the rest
  if(sampcount != 0 && isfinite(energy))
    frontend->if_power += Power_smooth * (energy / sampcount - frontend->if_power);
  frontend->samples += sampcount;
}
#if 0 // use this later
static void do_rtlsdr_agc(struct sdr * const sdr){
  assert(sdr != NULL);
  if(!sdr->agc)
    return; // Execute only in software AGC mode

  if(--sdr->holdoff_counter == 0){
    sdr->holdoff_counter = HOLDOFF_TIME;
    float powerdB = power2dB(frontend->output_level);
    if(powerdB > AGC_upper && sdr->gain > 0){
      sdr->gain -= 20;    // Reduce gain one step
    } else if(powerdB < AGC_lower){
      sdr->gain += 20;    // Increase one step
    } else
      return;
    // librtlsdr inverts its gain tables for some reason
    if(Verbose)
      fprintf(stderr,"new tuner gain %.0f dB\n",(float)sdr->gain/10.);
    int r = rtlsdr_set_tuner_gain(sdr->device,sdr->gain);
    if(r != 0)
      fprintf(stderr,"rtlsdr_set_tuner_gain returns %d\n",r);
    frontend->rf_gain = sdr->gain; // Convert to dB?
    sdr->scale = scale_AD(frontend);
  }
}
#endif

#if ORIGINAL_TRUE_FREQ
static double true_freq(uint64_t freq){
  // Code extracted from tuner_r82xx.c
  int rc, i;
  unsigned sleep_time = 10000;
  uint64_t vco_freq;
  uint32_t vco_fra;	/* VCO contribution by SDM (kHz) */
  uint32_t vco_min = 1770000;
  uint32_t vco_max = vco_min * 2;
  uint32_t freq_khz, pll_ref, pll_ref_khz;
  uint16_t n_sdm = 2;
  uint16_t sdm = 0;
  uint8_t mix_div = 2;
  uint8_t div_buf = 0;
  uint8_t div_num = 0;
  uint8_t vco_power_ref = 2;
  uint8_t refdiv2 = 0;
  uint8_t ni, si, nint, vco_fine_tune, val;
  uint8_t data[5];

  /* Frequency in kHz */
  freq_khz = (freq + 500) / 1000;
  //  pll_ref = priv->cfg->xtal;
  pll_ref = 28800000;
  pll_ref_khz = (pll_ref + 500) / 1000;

  /* Calculate divider */
  while (mix_div <= 64) {
    if (((freq_khz * mix_div) >= vco_min) &&
	((freq_khz * mix_div) < vco_max)) {
      div_buf = mix_div;
      while (div_buf > 2) {
	div_buf = div_buf >> 1;
	div_num++;
      }
      break;
    }
    mix_div = mix_div << 1;
  }

  vco_freq = (uint64_t)freq * (uint64_t)mix_div;
  nint = vco_freq / (2 * pll_ref);
  vco_fra = (vco_freq - 2 * pll_ref * nint) / 1000;

  ni = (nint - 13) / 4;
  si = nint - 4 * ni - 13;

  /* sdm calculator */
  while (vco_fra > 1) {
    if (vco_fra > (2 * pll_ref_khz / n_sdm)) {
      sdm = sdm + 32768 / (n_sdm / 2);
      vco_fra = vco_fra - 2 * pll_ref_khz / n_sdm;
      if (n_sdm >= 0x8000)
	break;
    }
    n_sdm <<= 1;
  }

  double f;
  {
    int ntot = (nint << 16) + sdm;

    double vco = pll_ref * 2 * (nint + sdm / 65536.);
    f = vco / mix_div;
    return f;
  }

}
#else // Cleaned up version
// For a requested frequency, give the actual tuning frequency
// similar to the code in airspy.c since both use the R820T tuner
static double true_freq(uint64_t freq_hz){
  const uint32_t VCO_MIN=1770000000u; // 1.77 GHz
  const uint32_t VCO_MAX=(VCO_MIN << 1); // 3.54 GHz
  const int MAX_DIV = 5;

  // Clock divider set to 2 for the best resolution
  const uint32_t pll_ref = 28800000u / 2; // 14.4 MHz

  // Find divider to put VCO = f*2^(d+1) in range VCO_MIN to VCO_MAX (for ref freq 26 MHz)
  //          MHz             step, Hz
  // 0: 885.0     1770.0      190.735
  // 1: 442.50     885.00      95.367
  // 2: 221.25     442.50      47.684
  // 3: 110.625    221.25      23.842
  // 4:  55.3125   110.625     11.921
  // 5:  27.65625   55.312      5.960
  int8_t div_num;
  for (div_num = 0; div_num <= MAX_DIV; div_num++){
    uint64_t vco = freq_hz << (div_num + 1);
    if (VCO_MIN <= vco && vco <= VCO_MAX)
      break;
  }
  if(div_num > MAX_DIV)
    return freq_hz; // Not modeled by this PLL (direct sampling, V4 upconverter, etc); pass through uncorrected

  // PLL programming bits: Nint in upper 16 bits, Nfract in lower 16 bits
  // Freq steps are pll_ref / 2^(16 + div_num) Hz
  // Note the '+ (pll_ref >> 1)' term simply rounds the division to the nearest integer
  uint64_t r = (((uint64_t) freq_hz << (div_num + 16)) + (pll_ref >> 1)) / pll_ref;
  // Compute true frequency; the 1/4 step bias is a puzzle
  return ((double)(r + 0.25) * pll_ref) / (double)(1 << (div_num + 16));
}
#endif

// set the rtlsdr tuner to the requested frequency applying calibration offset,
// true frequency correction model for 820T synthesizer
// the calibration offset is a holdover from the Funcube dongle and doesn't
// really fit the Rtlsdr with its internal factory calibration
// All this really works correctly only with a gpsdo
// Remember, rtlsdr firmware always adds Fs/4 MHz to frequency we give it.

static double set_correct_freq(struct sdr * const sdr,double freq){
  struct frontend * const frontend = sdr->frontend;
  int32_t intfreq = llrint(freq / (1 + frontend->calibrate));
  rtlsdr_set_center_freq(sdr->device,intfreq);
#ifdef USE_NEW_LIBRTLSDR
  double tf = rtlsdr_get_freq(sdr->device);
#else
  double tf = true_freq(rtlsdr_get_center_freq(sdr->device)); // We correct the original imprecise version
#endif

  frontend->frequency = tf * (1 + frontend->calibrate);
  return frontend->frequency;
}

double rtlsdr_tune(struct frontend * const frontend,double freq){
  struct sdr * const sdr = (struct sdr *)frontend->context;
  assert(sdr != NULL);
  if(frontend->lock)
    return frontend->frequency; // Don't change frequency

  return set_correct_freq(sdr,freq);
}
