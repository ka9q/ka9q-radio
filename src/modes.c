// Load and search ka9q-radio preset definition table in presets.conf
// Copyright 2018-2023, Phil Karn, KA9Q

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <arpa/inet.h>
#include <string.h>
#include <ctype.h>
#include <iniparser/iniparser.h>
#include <pthread.h>

#include "misc.h"
#include "radio.h"
#include "config.h"
#include "window.h"
#include "sched.h"
#include "defaults.h"
#include "sweep.h"

// Template containing compiled-in defaults and global parameters
// Only the parameters known at compile time are specified here.
// Some must be computed at run time, and are filled in by set_defaults()
chan_t Template = {
  .name = "new chan", // should not appear, should be overwritten when a channel starts
  .frontend = &Frontend, // Also set in initialization
  .advertise = true,
  .demod_type = DEFAULT_DEMOD,
  .prio = DEFAULT_PRIO,
  .status.output_interval = DEFAULT_UPDATE,
  .output.ttl = DEFAULT_TTL,
  .output.pacing = false,
  .output.maxdelay = 0,
  .output.queue = NULL,
  .output.queue_length = 0,
  .output.silent = true,
  .output.samprate = DEFAULT_LINEAR_SAMPRATE,
  .output.encoding = S16BE,
  .output.channels = 1,
  .linear.env = false,
  .linear.agc = true,
  .linear.hangtime = DEFAULT_HANGTIME,
  .opus.signal = DEFAULT_OPUS_SIGNAL,
  .opus.application = DEFAULT_OPUS_APPLICATION,
  .opus.bandwidth = DEFAULT_OPUS_BANDWIDTH,
  .opus.bitrate = DEFAULT_OPUS_BITRATE,
  .opus.dtx = DEFAULT_OPUS_DTX,
  .opus.fec = DEFAULT_OPUS_FEC,
  .tune.freq = 0.0,
  .tune.shift = 0.0,
  .tune.second_LO = 0.0,
  .tune.sweep_rate = 0,
  .tune.sweep_duration = 0,
  .tune.sweep_period = 0,
  // Primary channel filter
  .filter.kaiser_beta = DEFAULT_KAISER_BETA,
  .filter.min_IF = DEFAULT_LOW,
  .filter.max_IF = DEFAULT_HIGH,
  .filter.bin_shift = -1000999, // Force initialization here too
  // Post-detection audio filter
  .filter2.blocking = 0,        // Off by default
  .filter2.low = DEFAULT_LOW,
  .filter2.high = DEFAULT_HIGH,
  .filter2.kaiser_beta = DEFAULT_KAISER_BETA,
  .filter2.out.isb = false,
  .pll.enable = false,
  .pll.square = false,
  .pll.loop_bw = DEFAULT_PLL_BW,
  .fm.rate = 1,  // de-emphasis disabled (flat FM)
  .spectrum.overlap = DEFAULT_FFT_OVERLAP,
  .spectrum.fft_avg = DEFAULT_FFT_AVG,
  .spectrum.window_type = DEFAULT_WINDOW_TYPE,
  .spectrum.crossover = DEFAULT_CROSSOVER,
  .spectrum.shape = DEFAULT_SPECTRUM_KAISER_BETA,
  .spectrum.window = NULL,
  .spectrum.plan = NULL,
  .spectrum.bin_data = NULL,
  .spectrum.base = -150, // dB == value 0
  .spectrum.step = 0.5,  // dB/step
  .tp1 = NAN, // test points
  .tp2 = NAN
};
extern int Overlap;    // Overlap factor in fast convolution, typically 5

// Valid keys in presets file, [global] section, and any channel section
char const *Channel_keys[] = {
  "a-amp",
  "a-phase",
  "advertise",
  "agc",
  "b-amp",
  "b-phase",
  "beam",
  "bitrate",
  "buffer",
  "channels",
  "conj",
  "ctcss",
  "ctcss-notch",
  "dcs",
  "dcs0",
  "dcs1",
  "dcs2",
  "dcs3",
  "dcs4",
  "dcs5",
  "dcs6",
  "dcs7",
  "dcs8",
  "dcs9",
  "data",
  "dc-cut",
  "deemph-gain",
  "deemph-tc",
  "demod",
  "disable",
  "dns",
  "encoding",
  "envelope",
  "except",
  "except0",
  "except1",
  "except2",
  "except3",
  "except4",
  "except5",
  "except6",
  "except7",
  "except8",
  "except9",
  "extend",
  "filter2",
  "freq",
  "freq0",
  "freq1",
  "freq2",
  "freq3",
  "freq4",
  "freq5",
  "freq6",
  "freq7",
  "freq8",
  "freq9",
  "gain",
  "hang-time",
  "headroom",
  "high",
  "kaiser-beta",
  "low",
  "mode",
  "mono",
  "opus-application",
  "opus-bitrate",
  "opus-dtx",
  "opus-fec",
  "opus-signal",
  "pacing",
  "pl", // do these too (sigh)
  "pll-bw",
  "pll",
  "preset",
  "raster",
  "raster0",
  "raster1",
  "raster2",
  "raster3",
  "raster4",
  "raster5",
  "raster6",
  "raster7",
  "raster8",
  "raster9",
  "recovery-rate",
  "samprate",
  "shift",
  "snr-squelch",
  "square",
  "squelch-close",
  "squelch-open",
  "squelch-tail",
  "squelchtail",
  "stereo",
  "sweep-duration",
  "sweep-period",
  "sweep-rate",
  "sweep-start",
  "threshold-extend",
  "threshold",
  "tone",
  "tone0",
  "tone1",
  "tone2",
  "tone3",
  "tone4",
  "tone5",
  "tone6",
  "tone7",
  "tone8",
  "tone9",
  "ttl",
  "update",
  NULL
};

// Set reasonable defaults in Template before reading preset or config tables
// Most of the parameters are known at compile or link time, so they're set with static initializers
// This routine only sets those that need to be computed at run time
void set_defaults(chan_t *chan){
  chan->lifestart = chan->lifetime = llrint(DEFAULT_LIFETIME / Blocktime);
  chan->output.gain = dB2voltage(DEFAULT_GAIN);
  chan->output.headroom = dB2voltage(DEFAULT_HEADROOM);
  chan->output.rtp.type = pt_from_info(chan->output.samprate,chan->output.channels,chan->output.encoding); // what if this fails?
  chan->linear.recovery_rate = dB2voltage(DEFAULT_RECOVERY_RATE);
  chan->linear.threshold = dB2voltage(DEFAULT_THRESHOLD);
  chan->linear.dc_alpha = DEFAULT_DC_CUT == 0 ? 0.0f : -expm1f(-2.0f * M_PIf * DEFAULT_DC_CUT/chan->output.samprate);
  assert(isfinite(chan->linear.dc_alpha) && chan->linear.dc_alpha >= 0.f && chan->linear.dc_alpha <= 1.f);
  chan->squelch.open = dB2power(DEFAULT_SQUELCH_OPEN);
  chan->squelch.close = dB2power(DEFAULT_SQUELCH_CLOSE);
  // elements depend on FM type
  switch(chan->demod_type){
  case FM_DEMOD:
    chan->fm.rate = -expm1f(-1.0f / (DEFAULT_NBFM_TC * DEFAULT_NBFM_SAMPRATE));
    assert(isfinite(chan->fm.rate) && chan->fm.rate > 0.f && chan->fm.rate < 1.f);
    chan->fm.gain = DEFAULT_NBFM_DEEMPH_GAIN;
    break;
  case WFM_DEMOD:
    chan->fm.rate = -expm1f(-1.0f / (DEFAULT_WFM_TC * DEFAULT_WFM_SAMPRATE));
    assert(isfinite(chan->fm.rate) && chan->fm.rate > 0.f && chan->fm.rate < 1.f);
    chan->fm.gain = DEFAULT_WFM_DEEMPH_GAIN;
    break;
  default:
    break;
  }
}
// Validate a channel's sweep once its parameters are final: after the last loadpreset(), and after
// each command packet that touched the sweep, the preset, the demod type or the output sample rate
// A refused sweep gets one log line and leaves the channel unswept (sweep_admit)
// The frequency span is not known here (freq is read in radio.c); radio.c checks it where the sweep runs
void check_sweep(chan_t *chan){
  char const *why = admit_chan_sweep(chan);
  if(why != NULL)
    fprintf(stderr,"%s: %s; channel left unswept\n",chan->name,why);
}

// Set selected section of specified config file into current chan structure
// Caller must (re) initialize pre-demod filter and (re)start demodulator thread
int loadpreset(chan_t *chan,dictionary const *table,char const *sname){
  assert(chan != NULL && table != NULL && sname != NULL && strlen(sname) > 0);
  if(chan == NULL || table == NULL || sname == NULL || strlen(sname) == 0)
    return -1;

  char const * demod_name = config_getstring(table,sname,"demod",NULL);
  if(demod_name){
    int const x = demod_type_from_name(demod_name);
    if(x >= 0)
      chan->demod_type = x;
    else
      fprintf(stderr,"[%s] demod = %s unknown, ignored\n",sname,demod_name);
    snprintf(chan->name, sizeof chan->name, "%s %u", demod_name, chan->output.rtp.ssrc);
  }
  chan->use_dns = config_getboolean(table, sname, "dns", chan->use_dns);
  chan->advertise = config_getboolean(table,sname,"advertise",chan->advertise);
  double lifetime = config_getdouble(table,sname,"lifetime",chan->lifetime * Blocktime);
  chan->lifestart = chan->lifetime = lifetime / Blocktime;
  {
    char const *p = config_getstring(table,sname,"samprate",NULL);
    if(p != NULL){
      long s = labs(lrint(parse_frequency(p,false)));
      if(s > 0 && s <= Frontend.samprate)
	chan->output.samprate = round_samprate((int)s);
    }
  }
  assert(chan->output.samprate > 0); // should have been set at least by default
  {
    int const channels = config_getint(table,sname,"channels",chan->output.channels);
    if(channels == 1 || channels == 2)
      chan->output.channels = channels;
    else if(channels != chan->output.channels)
      fprintf(stderr,"[%s] channels = %d ignored, must be 1 or 2\n",sname,channels);
  }
  if(config_getboolean(table,sname,"mono",false))
    chan->output.channels = 1;
  if(config_getboolean(table,sname,"stereo",false))
    chan->output.channels = 2;
  {
    char const *cp = config_getstring(table,sname,"encoding",NULL);
    if(cp){
      int e = parse_encoding(cp);
      if(e != NO_ENCODING && e != VOCODER_FRAMES){ // radiod doesn't make vocoder frames
	if(sendable_encoding(e) != (enum encoding)e)
	  fprintf(stderr,"%s: radiod built without 16-bit float: sending %s instead of %s\n",
		  chan->name,encoding_string(sendable_encoding(e)),cp);
	chan->output.encoding = sendable_encoding(e);
      }
      else
	fprintf(stderr,"%s: invalid encoding %s\n",chan->name,cp);
    }
  }
  {
    // We have what we need to assign a RTP payload type
    int pt = pt_from_info(chan->output.samprate,chan->output.channels,chan->output.encoding);
    if(pt == -1)
      fprintf(stderr,"loadpreset(%s): can't allocate payload type for samprate %'d, channels %d, encoding %d\n",
	      sname,chan->output.samprate,chan->output.channels,chan->output.encoding);
    chan->output.rtp.type = pt;
  }
  chan->filter.kaiser_beta = config_getfloat(table,sname,"kaiser-beta",chan->filter.kaiser_beta);
  // Pre-detection filter limits
  {
    char const *low = config_getstring(table,sname,"low",NULL);
    if(low != NULL)
      chan->filter.min_IF = (float)parse_frequency(low,false);

    char const *high = config_getstring(table,sname,"high",NULL);
    if(high != NULL)
      chan->filter.max_IF = (float)parse_frequency(high,false);
  }
  if(chan->filter.min_IF > chan->filter.max_IF){
    // Ensure max >= min
    float t = chan->filter.min_IF;
    chan->filter.min_IF = chan->filter.max_IF;
    chan->filter.max_IF = t;
  }
  {
    char const *cp = config_getstring(table,sname,"squelch-open",NULL);
    if(cp)
      chan->squelch.open = dB2power(strtof(cp,NULL));
  }
  {
    char const *cp = config_getstring(table,sname,"squelch-close",NULL);
    if(cp)
      chan->squelch.close = dB2power(strtof(cp,NULL));
  }
  if(chan->squelch.close > chan->squelch.open)
    chan->squelch.close = 0.8 * chan->squelch.open; // 1 dB lower

  chan->squelch.tail = config_getint(table,sname,"squelchtail",chan->squelch.tail); // historical
  chan->squelch.tail = config_getint(table,sname,"squelch-tail",chan->squelch.tail);
  {
    char const *cp = config_getstring(table,sname,"headroom",NULL);
    if(cp)
      chan->output.headroom = dB2voltage(-fabsf(strtof(cp,NULL))); // always treat as <= 0 dB
  }
  {
    char const *p = config_getstring(table,sname,"shift",NULL);
    if(p != NULL)
      chan->tune.shift = parse_frequency(p,false);
  }
  {
    // Chirp (sweep) channel. "freq" is the sweep's START frequency, not its centre;
    // the LO runs from freq to freq + sweep-rate * sweep-duration, then repeats every sweep-period.
    // sweep-duration unset (0) means the whole period; see sweep_duration().
    // sweep-rate is Hz/s, positive = up. Rate 0 (the default) means no sweep.
    chan->tune.sweep_rate = config_getdouble(table,sname,"sweep-rate",chan->tune.sweep_rate);
    chan->tune.sweep_period = config_getdouble(table,sname,"sweep-period",chan->tune.sweep_period);
    chan->tune.sweep_start = config_getdouble(table,sname,"sweep-start",chan->tune.sweep_start);
    chan->tune.sweep_duration = config_getdouble(table,sname,"sweep-duration",chan->tune.sweep_duration);
    // No default and no validation here: loadpreset runs for the preset and again for the section,
    // so the parameters may be split across them. check_sweep() runs after the last load.
  }
  {
    char const *cp = config_getstring(table,sname,"recovery-rate",NULL);
    if(cp){
      // dB/sec -> voltage ratio/block
      float x = strtof(cp,NULL);
      chan->linear.recovery_rate = dB2voltage(fabsf(x));
    }
  }
  {
    // time in seconds -> time in blocks
    char const *cp = config_getstring(table,sname,"hang-time",NULL);
    if(cp){
      float x = strtof(cp,NULL);
      chan->linear.hangtime = fabsf(x);
    }
  }
  {
    char const *cp = config_getstring(table,sname,"threshold",NULL);
    if(cp){
      float x = strtof(cp,NULL);
      chan->linear.threshold = dB2voltage(-fabsf(x)); // Always <= unity
    }
  }
  {
    char const *cp = config_getstring(table,sname,"gain",NULL);
    if(cp){
      float x = strtof(cp,NULL);
      chan->output.gain = dB2voltage(x); // Can be more or less than unity
    }
  }
  chan->linear.env = config_getboolean(table,sname,"envelope",chan->linear.env);
  chan->pll.enable = config_getboolean(table,sname,"pll",chan->pll.enable);
  chan->pll.square = config_getboolean(table,sname,"square",chan->pll.square);  // On implies PLL on
  if(chan->pll.square)
    chan->pll.enable = true; // Square implies PLL

  chan->filter2.out.isb = config_getboolean(table,sname,"conj",chan->filter2.out.isb);
  chan->pll.loop_bw = config_getfloat(table,sname,"pll-bw",chan->pll.loop_bw);
  chan->linear.agc = config_getboolean(table,sname,"agc",chan->linear.agc);
  chan->fm.threshold = config_getboolean(table,sname,"extend",chan->fm.threshold); // FM threshold extension
  chan->fm.threshold = config_getboolean(table,sname,"threshold-extend",chan->fm.threshold); // FM threshold extension
  chan->squelch.snr_enable = config_getboolean(table,sname,"snr-squelch",chan->squelch.snr_enable);
  float cutoff = config_getfloat(table,sname,"dc-cut",-987);
  if(cutoff != -987)
    chan->linear.dc_alpha = -expm1f(-2.0f * M_PIf * cutoff/chan->output.samprate);
  assert(isfinite(chan->linear.dc_alpha) && chan->linear.dc_alpha >= 0 && chan->linear.dc_alpha <= 1);
  {
    char const *cp = config_getstring(table,sname,"deemph-tc",NULL);
    if(cp){
      float const tc = fabsf(strtof(cp,NULL) * 1e-6f);
      if(tc == 0)
	chan->fm.rate = 1;
      else {
	float const samprate = (chan->demod_type == WFM_DEMOD) ? FULL_SAMPRATE : chan->output.samprate;
	chan->fm.rate = -expm1f(-1.0f / (tc * samprate));
	assert(isfinite(chan->fm.rate) && chan->fm.rate >= 0 && chan->fm.rate <= 1);
      }
    }
  }
  {
    char const *cp = config_getstring(table,sname,"deemph-gain",NULL);
    if(cp){
      float const g = strtof(cp,NULL);
      chan->fm.gain = dB2voltage(g);
    }
  }
  // "tone", "pl" and "ctcss" are synonyms
  {
    float tone = config_getfloat(table,sname,"tone",chan->fm.tone_freq);
    tone = config_getfloat(table,sname,"pl",tone);
    tone = fabsf(config_getfloat(table,sname,"ctcss",tone));
    if(tone > 3000)
      fprintf(stderr,"%s: Tone %.1f out of range\n",chan->name,tone);
    else
      chan->fm.tone_freq = tone;
  }
  {
    float const notch = config_getfloat(table,sname,"ctcss-notch",chan->fm.notch_freq);
    if(isfinite(notch) && (notch == 0 || (notch >= 60 && notch <= 260)))
      chan->fm.notch_freq = notch;
    else
      fprintf(stderr,"[%s] ctcss-notch must be 0 (off) or a tone frequency from 60 to 260 Hz; ignored\n",sname);
  }
  {
    char const *cp = config_getstring(table,sname,"dcs",NULL);
    if(cp != NULL){
      int code;
      bool inverted;
      if(parse_dcs_code(cp,&code,&inverted)){
        chan->fm.dcs_code = code;
        chan->fm.dcs_inverted = inverted;
      } else {
        fprintf(stderr,"%s: Invalid DCS code '%s'; expected a standard code such as 023 or I023\n",
                chan->name,cp);
      }
    }
  }
  chan->output.pacing = config_getboolean(table,sname,"pacing",chan->output.pacing);
  {
    int bitrate = abs(config_getint(table,sname,"bitrate",chan->opus.bitrate));
    bitrate = abs(config_getint(table,sname,"opus-bitrate",bitrate));
    if(bitrate > 510000)
      fprintf(stderr,"%s: opus bitrate %d out of range\n",chan->name,bitrate);
    else
      chan->opus.bitrate = bitrate;
  }
  chan->opus.dtx = config_getboolean(table,sname,"opus-dtx",chan->opus.dtx);
  {
    int const fec = abs(config_getint(table,sname,"opus-fec",chan->opus.fec));
    if(fec > 100)
      fprintf(stderr,"%s: opus FEC %dxx out of range\n",chan->name,fec);
    else
      chan->opus.fec = fec;
  }
  {
    char const *cp = config_getstring(table,sname,"opus-application",NULL);
    if(cp && strlen(cp) > 0){
      for(int i=0; ; i++){
	if(Opus_application[i].str == NULL){
	  fprintf(stderr,"%s: opus application '%s' unknown\n",chan->name,cp);
	  break;
	}
	if(strncmp(cp,Opus_application[i].str,strlen(cp)) == 0){
	  chan->opus.application = Opus_application[i].value;
	  break;
	}
      }
    }
  }
  {
    char const *cp = config_getstring(table,sname,"opus-signal",NULL);
    if(cp && strlen(cp) > 0){
      for(int i=0; ; i++){
	if(Opus_signal[i].str == NULL){
	  fprintf(stderr,"%s: opus signal type '%s' unknown\n",chan->name,cp);
	  break;
	}
	if(strncmp(cp,Opus_signal[i].str,strlen(cp)) == 0){
	  chan->opus.signal = Opus_signal[i].value;
	  break;
	}
      }
    }
  }
  chan->status.output_interval = abs(config_getint(table,sname,"update",chan->status.output_interval));
  {
    int maxdelay = abs(config_getint(table,sname,"buffer",chan->output.maxdelay));
    if(maxdelay > 4)
      fprintf(stderr,"%s: buffer %u out of range, using 0\n",chan->name,maxdelay);
    else
      chan->output.maxdelay = maxdelay;
  }
  {
    int blocking = abs(config_getint(table,sname,"filter2",chan->filter2.blocking));
    if(blocking > 10)
      fprintf(stderr,"%s: filter2 blocking %u out of range\n",chan->name,blocking);
    else
      chan->filter2.blocking = blocking;
  }
  chan->prio = abs(config_getint(table,sname,"prio",chan->prio));
  if(chan->prio >  DEFAULT_PRIO){
    fprintf(stderr,"%s: prio %d too high; max %d\n",chan->name,chan->prio,DEFAULT_PRIO);
    chan->prio = DEFAULT_PRIO;
  }
  chan->output.ttl = abs(config_getint(table,sname,"ttl",chan->output.ttl));

  chan->filter.beam = config_getboolean(table,sname,"beam",false);
  if(chan->filter.beam){
    float a_amp = config_getfloat(table,sname,"a-amp",1.0f);
    float a_phase = config_getfloat(table,sname,"a-phase",0.0f);
    float b_amp = config_getfloat(table,sname,"b-amp",0.0f);
    float b_phase = config_getfloat(table,sname,"b-phase",0.0f);
    chan->filter.a_weight = a_amp * csincospif(a_phase / 180.f);
    chan->filter.b_weight = b_amp * csincospif(b_phase / 180.f);
  }
  char const *data = config_getstring(table,sname,"data",NULL);
  if(data == NULL)
    return 0; // Not set, use whatever was there before
  struct in_addr v4;
  struct in6_addr v6;
  if(inet_pton(AF_INET, data, &v4) == 1){
    // dotted decimal ipv4, eg, 192.168.1.1
    struct sockaddr_in *sin = (struct sockaddr_in *)&chan->output.dest_socket;
    sin->sin_family = AF_INET;
    sin->sin_addr = v4;
    sin->sin_port = htons(DEFAULT_RTP_PORT);
  } else if(inet_pton(AF_INET6, data, &v6) == 1){
    // literal ipv6, eg, 2600:1:2::4
    struct sockaddr_in6 *sin = (struct sockaddr_in6 *)&chan->output.dest_socket;
    sin->sin6_family = AF_INET6;
    sin->sin6_addr = v6;
    sin->sin6_port = htons(DEFAULT_RTP_PORT);
  } else if(!chan->use_dns || resolve_mcast(data, &chan->output.dest_socket,DEFAULT_RTP_PORT,NULL,0,2) != 0){
    // Not using DNS, or DNS resolution failed: create a IPv4 multicast address from a hash of the name
    struct sockaddr_in *sin = (struct sockaddr_in *)&chan->output.dest_socket;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(make_maddr(data));
    sin->sin_port = htons(DEFAULT_RTP_PORT);
  } // else resolve_mcast() succeeded and filled in dest_socket
  strlcpy(chan->output.dest_string, data, sizeof chan->output.dest_string);
  // --> Should ensure the channel data stream is distinct from the radiod status port !!
  // Status sent to same data stream group, different port
  chan->status.dest_socket = chan->output.dest_socket;
  switch(chan->status.dest_socket.ss_family){
  case AF_INET:
    {
      struct sockaddr_in *sin = (struct sockaddr_in *)&chan->status.dest_socket;
      sin->sin_port = htons(DEFAULT_STAT_PORT);
    }
    break;
  case AF_INET6:
    {
      struct sockaddr_in6 *sin = (struct sockaddr_in6 *)&chan->status.dest_socket;
      sin->sin6_port = htons(DEFAULT_STAT_PORT);
      // should support avahi advertising of IPv6
    }
    break;
  default:
    break;
  }
  return 0;
}
// The output sample rate must at least be a multiple of the FFT block rate (usually 50 Hz)
// because there must be an integral number of samples in each frame.

// Moreover since only 4/5 of the samples are output (for an overlap of 1/5), the output sample rate must be
// a multiple of 4 samples per frame, or 200 Hz for a 50 Hz (20 ms) frame rate. Equivalently it must also
// be a multiple of the FFT bin spacing (40 Hz).

// But odd multiples of 200 Hz give odd IFFT sizes, which are hairy - no Nyquist bin, unequal numbers
// of positive and negative frequencies, etc. So we restrict the output sample rate to even multiples of 400 Hz.

// Should we limit the sample rate? In principle it could be greater than the input sample rate,
// and the filter should just interpolate. But there should be practical limits

// Should sample rates be integers when the block rate could in principle not be?
// Usually Blocktime = 20.0000 ms (50.00000 Hz), which avoids the problem
unsigned int round_samprate(unsigned int x){
  double const baserate = (2.0 / Blocktime) * (Overlap - 1);
  return lrint(baserate * round((double)x / baserate)); // Nearest multiple of (2*) block rate * (Overlap - 1)
}
