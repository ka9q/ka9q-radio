// Generate UDP status messages from radiod, accept incoming commands to radiod in same format
// Copyright 2023-2025 Phil Karn, KA9Q
#include <assert.h>
#include <stdint.h>
#include <unistd.h>
#include <limits.h>
#include <pthread.h>
#include <string.h>
#include <pthread.h>
#include <stdlib.h>
#include <math.h>
#include <complex.h>
#undef I
#include <sys/time.h>
#include <ctype.h>
#include <sys/socket.h>
#include <netdb.h>
#include <errno.h>

#include "misc.h"
#include "radio.h"
#include "filter.h"
#include "multicast.h"
#include "status.h"
#include "timing.h"
#include "defaults.h"

static unsigned long encode_radio_status(struct frontend const *frontend,chan_t const *chan,uint8_t *packet, unsigned long len);

// Radio status reception and transmission thread
void *radio_status(void *arg){
  pthread_setname("radio stat");
  (void)arg; // unused

  while(true){
    // Command from user
    uint8_t buffer[PKTSIZE];
    ssize_t const length = recv(Ctl_fd,buffer,sizeof buffer,0);
    if(length < 0){
      fprintf(stderr,"recv status: %s\n",strerror(errno));
      continue; // Should we exit?
    }
    if(length < 3 || (enum pkt_type)buffer[0] != CMD)
      continue; // short packet, or a response; ignore

    // for a specific ssrc?
    uint32_t const ssrc = get_ssrc(buffer+1,length-1);
    switch(ssrc){
    case 0:
      // Front end status only
      send_radio_status((struct sockaddr *)&Frontend.metadata_dest_socket, &Frontend, NULL);
      break;
    case 0xffffffffu:
      // Ask all threads to dump their status in a staggered manner
      pthread_mutex_lock(&Channel_list_mutex); // protect status entries
      for(int i=0; i < Nchannels; i++){
	chan_t * const chan = &Channel_list[i];
	if(chan->state == CHANNEL_RUNNING){
	  pthread_mutex_lock(&chan->status.lock);   // nested locks -- any chance of a deadlock or priority inversion here?
	  if(chan->output.rtp.ssrc != 0xffffffffu && chan->output.rtp.ssrc != 0)
	    chan->status.global_timer = (i >> 2) + 1; // four at a time
	  pthread_mutex_unlock(&chan->status.lock);
	}
      }
      pthread_mutex_unlock(&Channel_list_mutex);
      break;
    default:
      {
	// find or create specific chan instance
	chan_t * const chan = lookup_or_create_chan(ssrc,&Template);
	if(chan == NULL){
	  // Only happens when we can't create
	  fprintf(stderr,"Dynamic create of ssrc %'u failed; is 'data =' set in [global]?\n",ssrc);
	  break;
	}
	// We have the lock on chan->status.lock
	switch(chan->state){
	default:
	  pthread_mutex_unlock(&chan->status.lock); // can't happen
	  break;
	case CHANNEL_STARTING:
	  // A command-created channel whose template sets no lifetime gets [global] dynamic-lifetime
	  // (default 20 s) so a poll for an unused SSRC cannot leave a channel behind forever.
	  // A client may still send LIFETIME 0 for a permanent channel; dynamic-lifetime = 0 restores the old behavior.
	  if(chan->lifestart <= 0 && Dynamic_lifetime > 0)
	    chan->lifestart = chan->lifetime = llrint(Dynamic_lifetime / Blocktime);
	  pthread_mutex_lock(&Channel_list_mutex);
	  chan->state = CHANNEL_RUNNING;
	  pthread_mutex_unlock(&Channel_list_mutex);
	  start_demod(chan);
	  if(Verbose)
	    fprintf(stderr,"%s dynamically started\n",chan->name);
	  [[fallthrough]];
	case CHANNEL_RUNNING: /* fall through */
	  // queue the command for it to execute
	  for(int i=0; i < CQLEN; i++){
	    if(chan->commands[i].buffer == NULL){
	      uint8_t *cmd = malloc(length-1);
	      assert(cmd != NULL);
	      memcpy(cmd,buffer+1,length-1);
	      chan->commands[i].buffer = cmd;
	      chan->commands[i].length = length - 1;
	      cmd = NULL;
	      break;
	    }
	  }
	  pthread_mutex_unlock(&chan->status.lock); // release lock set by lookup_chan(), let demod run
	  break;
	} // send switch(chan->state)
      }
    } // end of switch(ssrc)
  } // end of while(true)
  return NULL;
}

int send_radio_status(struct sockaddr const * const sock, struct frontend const * const frontend,chan_t * const chan){
  int out_fd = -1;
  if(chan != NULL){
    chan->status.packets_out++; // include in this update
    // I had been forcing metadata to the ttl != 0 socket even when ttl = 0, but this creates a potential problem when
    // 1. Multiple radiod are running on the same system;
    // 2. The same SSRC is in use by more than one radiod;
    // 3. A consumer (monitor, pcmrecord) uses the source port as part of the session identifier (monitor currently does not, pcmrecord does)
    // 4. TTL is 0, so metadata is forced over the ttl != 0 socket
    //    and stream data is sent over the ttl==0 socket
    //    Then the status/data source ports may not match and the consume may think they're separate streams
    out_fd = (chan->output.ttl > 0) ? Output_fd : Output_fd0;
  } else {
    out_fd = Output_fd;
  }
  socklen_t const slen = sock->sa_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
  uint8_t packet[PKTSIZE];
  unsigned long const len = encode_radio_status(frontend, chan, packet, sizeof packet);
  if(sendto(out_fd,packet,len,0,sock, slen) < 0 && chan != NULL){
    if(Verbose)
      fprintf(stderr,"%s: error sending status: %s\n",chan->name,strerror(errno));
    chan->output.errors++;
  }
  return 0;
}

// Return TRUE if a restart is needed, false otherwise
bool decode_radio_commands(chan_t * const chan,uint8_t const * const buffer,int const length){
  if(length < 2)
    return false;

  chan_t const old = *chan; // Copy old channel status to detect changes at end of parsing
  chan->lifetime = chan->lifestart; // restart self-destruct timer
  chan->status.packets_in++;
  bool sweep_touched = false; // a sweep tag or a preset in this packet: check the sweep once at the end

  // First pass to execute any PRESET command first
  uint8_t const *cp = buffer;
  while(cp < buffer + length - 1){ // need at least a type and a length byte
    enum status_type const type = *cp++; // increment cp to length field
    if(type == EOL)
      break; // end of list, no length
    unsigned int optlen = *cp++;
    if(optlen & 0x80){
      // length is >= 128 bytes; fetch actual length from next N bytes, where N is low 7 bits of optlen
      int length_of_length = optlen & 0x7f;
      if(length_of_length > (int)sizeof(optlen) || cp + length_of_length > buffer + length)
	break; // length field runs off the end of the packet; don't read past it
      optlen = 0;
      while(length_of_length > 0){
	optlen <<= 8;
	optlen |= *cp++;
	length_of_length--;
      }
    }
    if(cp + optlen >= buffer + length)
      break; // invalid length; we can't continue to scan
    assert(type != EOL); // Should be caught above
    switch(type){
    case PRESET: // This should be processed before any other options, regardless of order in packet
      {
	char *p = decode_string(cp,optlen);
	if(p!= NULL)
	  strlcpy(chan->preset, p, sizeof chan->preset); // deprecated, will go away
	int const r = loadpreset(chan,Preset_table,p);
	sweep_touched = true; // a preset may set sweep keys or change the demod
	if(Verbose > 1){
	  if(r == 0)
	    fprintf(stderr,"%s loadpreset(%s)\n",chan->name,p);
	  else
	    fprintf(stderr,"%s loadpreset(%s) failed!\n",chan->name,p);
	}
	FREE(p); // decode_string now allocs memory
      }
      break;
    default:
      break; // Skip other commands until second pass
    }
    cp += optlen;
  }
  // Second pass
  cp = buffer;
  while(cp < buffer + length - 1){ // need at least a type and a length byte
    enum status_type const type = *cp++; // increment cp to length field

    if(type == EOL)
      break; // end of list, no length

    unsigned int optlen = *cp++;
    if(optlen & 0x80){
      // length is >= 128 bytes; fetch actual length from next N bytes, where N is low 7 bits of optlen
      int length_of_length = optlen & 0x7f;
      if(length_of_length > (int)sizeof(optlen) || cp + length_of_length > buffer + length)
	break; // length field runs off the end of the packet; don't read past it
      optlen = 0;
      while(length_of_length > 0){
	optlen <<= 8;
	optlen |= *cp++;
	length_of_length--;
      }
    }
    if(cp + optlen >= buffer + length)
      break; // invalid length or truncated buffer; we can't continue to scan
    assert(type != EOL);
    switch(type){
    case COMMAND_TAG:
      chan->status.tag = decode_int64(cp,optlen);
      break;
    case OUTPUT_SAMPRATE:
      // Restart the demodulator to recalculate filters, etc
      {
	if(chan->demod_type == SPECT_DEMOD || chan->demod_type == SPECT2_DEMOD)
	  break; // Output samprate is automatically calculated, if used at all
	int const new_sample_rate = round_samprate(abs(decode_int(cp,optlen))); // non-negative
	// Also refuse rates above the front end's own sample rate, which can't carry any more signal.
	// The filter sizes grow with the rate, and set_filter() puts an M-float Kaiser window on the
	// demod thread's stack: 2 GHz (M ~ 10 million) ran far off the stack and crashed radiod
	if(new_sample_rate == 0 || new_sample_rate > chan->frontend->samprate)
	  break; // invalid; anything over INT_MAX comes out negative
	if(Verbose)
	  fprintf(stderr,"%s change samprate %'u -> %'u\n",chan->name,chan->output.samprate,new_sample_rate);
	chan->output.samprate = new_sample_rate;
      }
      break;
    case RADIO_FREQUENCY: // Hz
      {
	double const f = fabs(decode_double(cp,optlen));
	if(isnan(f) || !isfinite(f))
	  break;

	if(Verbose > 1 && f != chan->tune.freq)
	  fprintf(stderr,"%s change freq = %'.3lf Hz\n",chan->name,f);

	set_freq(chan,f); // still call even if freq hasn't changed, to possibly reassert front end tuner control
      }
      break;
    case FIRST_LO_FREQUENCY:
      {
	double const f = decode_double(cp,optlen);
	if(isnan(f) || !isfinite(f))
	  break;
	set_first_LO(chan,fabs(f)); // Will ignore it if there's no change
      }
      break;
    case SHIFT_FREQUENCY: // Hz
      {
	double const f = decode_double(cp,optlen);
	if(isnan(f) || !isfinite(f))
	  break;
	chan->tune.shift = f;
	if(old.tune.shift != chan->tune.shift)
	  set_freq(chan,chan->tune.freq + chan->tune.shift - old.tune.shift);
      }
      break;
    case SWEEP_RATE: // Hz/s
    case SWEEP_DURATION: // sec
    case SWEEP_PERIOD: // sec
    case SWEEP_START: // sec
      {
	// Stored as commanded; downconvert() picks them up at the next block start (this is the channel's thread)
	struct sweep_params sp = chan_sweep(chan);
	if(decode_sweep_command(&sp,type,cp,optlen)){
	  set_chan_sweep(chan,&sp);
	  sweep_touched = true;
	}
      }
      break;
      //
    case LOW_EDGE: // Hz
      {
	// Don't compare with max_IF since they can be set in arbitrary order; enforce max_IF > min_IF later
	float const f = decode_float(cp,optlen);
	if(isnan(f) || !isfinite(f))
	  break;
	chan->filter.min_IF = max(f,-(float)chan->output.samprate/2);
      }
      break;
    case HIGH_EDGE: // Hz
      {
	// Don't compare with min_IF since they can be set in arbitrary order; enforce max_IF > min_IF later
	float const f = decode_float(cp,optlen);
	if(isnan(f) || !isfinite(f))
	  break;
	chan->filter.max_IF = min(f,(float)chan->output.samprate/2);
      }
      break;
    case KAISER_BETA: // dimensionless
      {
	float const f = fabsf(decode_float(cp,optlen)); // non-negative
	if(isnan(f) || !isfinite(f))
	  break;
	chan->filter.kaiser_beta = f;
      }
      break;
    case FILTER2_KAISER_BETA: // dimensionless
      {
	float const f = fabsf(decode_float(cp,optlen)); // non-negative
	if(isnan(f) || !isfinite(f))
	  break;
	chan->filter2.kaiser_beta = f;
      }
      break;
    case DEMOD_TYPE:
      {
	enum demod_type const i = decode_int(cp,optlen);
	if(i < 0 || i >= N_DEMOD)
	  break;
	if(chan->demod_type != i){
	  if(Verbose > 1)
	    fprintf(stderr,"%s demod change %s (%u) -> %s (%u)\n",chan->name,
		    demod_name_from_type(chan->demod_type),chan->demod_type,demod_name_from_type(i),i);
	  chan->demod_type = i;
	}
      }
      break;
    case INDEPENDENT_SIDEBAND:
      chan->filter2.out.isb = decode_bool(cp,optlen);
      break;
    case THRESH_EXTEND:
      chan->fm.threshold = decode_bool(cp,optlen);
      break;
    case HEADROOM: // dB -> voltage, never positive
      {
	float const f = -fabsf(decode_float(cp,optlen)); // non-positive
	if(isnan(f) || !isfinite(f))
	  break;
	chan->output.headroom = dB2voltage(f);
      }
      break;
    case AGC_ENABLE:
      chan->linear.agc = decode_bool(cp,optlen);
      break;
    case GAIN:
      {
	float const f = decode_float(cp,optlen); // can be -, 0, +
	if(isnan(f) || !isfinite(f))
	  break;
	chan->output.gain = dB2voltage(f); // -Inf = 0 gain is OK
	chan->linear.agc = false; // Doesn't make sense to change gain and then have the AGC change it again
      }
      break;
    case AGC_HANGTIME: // seconds
      {
	float const f = fabsf(decode_float(cp,optlen)); // non-negative
	if(isnan(f) || !isfinite(f))
	  break;
	chan->linear.hangtime = f;
      }
      break;
    case AGC_RECOVERY_RATE: // dB/sec -> amplitude / block times, always positive
      {
	float const f = decode_float(cp,optlen);
	if(isnan(f) || !isfinite(f))
	  break;
	chan->linear.recovery_rate = dB2voltage(fabsf(f));
      }
      break;
    case AGC_THRESHOLD: // dB -> amplitude
      {
	float const f = decode_float(cp,optlen);
	if(isnan(f) || !isfinite(f))
	  break;
	chan->linear.threshold = dB2voltage(-fabsf(f));
      }
      break;
    case PLL_ENABLE:
      chan->pll.enable = decode_bool(cp,optlen);
      break;
    case PLL_BW:
      {
	float const f = fabsf(decode_float(cp,optlen)); // positive
	if(isnan(f) || !isfinite(f) || f == 0)
	  break;
	chan->pll.loop_bw = fabsf(f);
      }
      break;
    case PLL_SQUARE:
      chan->pll.square = decode_bool(cp,optlen);
      break;
    case ENVELOPE:
      chan->linear.env = decode_bool(cp,optlen);
      break;
    case SNR_SQUELCH:
      chan->squelch.snr_enable = decode_bool(cp,optlen);
      break;
    case OUTPUT_CHANNELS: // int
      {
	int const i = abs(decode_int(cp,optlen)); // non-negative
	if((i == 1 || i == 2) && i != chan->output.channels){
	  send_output(chan, NULL, 0, false); // flush
	  chan->output.channels = i;
	  if(chan->demod_type == WFM_DEMOD){
	    // Requesting 2 channels enables FM stereo; requesting 1 disables FM stereo
	    // (should probably be a separate setting)
	    chan->fm.stereo_enable = (i == 2); // note boolean assignment
	  }
	}
      }
      break;
    case SQUELCH_OPEN:
      {
	float const x = decode_float(cp,optlen);
	if(isnan(x) || !isfinite(x))
	  break;
	chan->squelch.open = dB2power(x);
      }
      break;
    case SQUELCH_CLOSE:
      {
        float const x = decode_float(cp,optlen);
	if(isnan(x) || !isfinite(x))
	  break;
	chan->squelch.close = dB2power(x);
      }
      break;
    case RESOLUTION_BW:
      {
	float const x = fabsf(decode_float(cp,optlen)); // positive
	if(isnan(x) || !isfinite(x) || x == chan->spectrum.rbw || x == 0)
	  break;
	if(Verbose > 1)
	  fprintf(stderr,"%s bin bw %'.1lf -> %'.1lf Hz\n",chan->name,chan->spectrum.rbw,x);
	chan->spectrum.rbw = x;
      }
      break;
    case BIN_COUNT:
      {
	int const x = abs(decode_int(cp,optlen)); // non-negative
	if(x == 0 || x == chan->spectrum.bin_count)
	  break;
	if(Verbose > 1)
	  fprintf(stderr,"%s bin count %d -> %d\n",chan->name,chan->spectrum.bin_count,x);
	chan->spectrum.bin_count = x;
      }
      break;
    case CROSSOVER:
      {
	float const x = fabsf(decode_float(cp,optlen)); // non-negative
	if(isnan(x) || !isfinite(x))
	  break;
	chan->spectrum.crossover = x;
      }
      break;
    case WINDOW_TYPE:
      {
	enum window_type const i = abs(decode_int(cp,optlen)); // non-negative
	if(i >=  N_WINDOW)
	  break;
	chan->spectrum.window_type = i;
      }
      break;
    case SPECTRUM_SHAPE: // Kaiser or gaussian
      {
	float const x = fabsf(decode_float(cp,optlen)); // non-negative
	if(isnan(x) || !isfinite(x))
	  break;
	chan->spectrum.shape = x;
      }
      break;
    case SPECTRUM_AVG:
      {
	int x = abs(decode_int(cp,optlen)); // non-negative
	if(x == 0)
	  x = 1; // Minimum 1
	if(chan->spectrum.rbw > chan->spectrum.crossover && chan->spectrum.fft_n > 0){
	  // Clip to amount available in the A/D ring buffer
	  // Also limited in spectrum.c - belt and suspenders for now
	  int const limit = (int)floor(1 + ((chan->frontend->in.input_buffer_size / (sizeof (float) * chan->spectrum.fft_n)) - 1) / (1-chan->spectrum.overlap));
	  if(x > limit)
	    x = limit;
	}
	chan->spectrum.fft_avg = x;
      }
      break;
    case SPECTRUM_BASE: // dB, can be negative
      {
	float x = decode_float(cp,optlen);
	if(!isnan(x) && isfinite(x))
	  chan->spectrum.base = x;
      }
      break;
    case SPECTRUM_STEP: // non-negative
      {
	float x = fabsf(decode_float(cp,optlen));
	if(!isnan(x) && isfinite(x))
	  chan->spectrum.step = x;
      }
      break;
    case SPECTRUM_OVERLAP: // non-negative
      {
	float const x = fabsf(decode_float(cp, optlen));
        if (isnan(x) || !isfinite(x) || x >= 1)
          break;
	chan->spectrum.overlap = x;
      }
      break;
    case STATUS_INTERVAL:
      chan->status.output_interval = abs(decode_int(cp,optlen));
      break;
    case OUTPUT_TTL:
      // Zero or nonzero is all that matters; the output functions use it to pick Output_fd0 (loopback only) or Output_fd
      chan->output.ttl = decode_int(cp,optlen) != 0;
      break;
    case OUTPUT_ENCODING:
      {
	enum encoding const encoding = decode_int(cp,optlen);
#if !defined(HAS_FLOAT16)
	// Ignore requests for 16-bit floating point when not supported
	if(encoding == F16LE || encoding == F16BE)
	  break;
#endif
	if(encoding < 0 || encoding >= UNUSED_ENCODING || encoding == AX25 || encoding == VOCODER_FRAMES)
	  break;

	// Opus can handle only a certain set of sample rates, and it operates at 48K internally
	if(encoding == OPUS && !legal_opus_samprate(chan->output.samprate))
	  chan->output.samprate = OPUS_SAMPRATE; // force sample rate to 48K for Opus
	chan->output.encoding = encoding;
      }
      break;
    case OPUS_BIT_RATE:
      chan->opus.bitrate = abs(decode_int(cp,optlen));
      break;
    case OPUS_DTX:
      chan->opus.dtx = decode_bool(cp,optlen);
      break;
    case OPUS_APPLICATION:
      {
	int const x = decode_int(cp,optlen);
	if(x == chan->opus.application)
	  break; // no change, don't destroy and re-create the encoder

	for(int i=0; Opus_application[i].value != -1; i++){
	  if(Opus_application[i].value == x){
	    // Apparently this requires an encoder restart; the opus_encoder_ctl() seems to fail
	    chan->opus.application = x;
	    opus_encoder_destroy(chan->opus.encoder);
	    chan->opus.encoder = NULL;
	    break;
	  }
	}
      }
      break;
    case SETOPTS:
      chan->options |= (uint64_t) decode_int64(cp,optlen);
      break;
    case CLEAROPTS:
      chan->options &= ~ (uint64_t)decode_int64(cp,optlen);
      break;
    case RF_ATTEN:
      {
	float const x = fabsf(decode_float(cp,optlen));
	if(isnan(x) || !isfinite(x) || chan->frontend->atten == NULL)
	  break;
	(*chan->frontend->atten)(chan->frontend,x);
      }
      break;
    case RF_GAIN:
      {
	float const x = decode_float(cp,optlen);
	if(isnan(x) || !isfinite(x) || chan->frontend->gain == NULL)
	  break;
	(*chan->frontend->gain)(chan->frontend,x);
      }
      break;
    case MAXDELAY:
      {
	int const i = abs(decode_int(cp,optlen));
	if(i > 12)
	  break;
	chan->output.maxdelay = i;
      }
      break;
    case FILTER2:
      {
	int const i = abs(decode_int(cp,optlen));
	if(i > 10)
	  break;
	chan->filter2.blocking = i;
      }
      break;
    case OUTPUT_DATA_DEST_SOCKET:
      {
	// Actually sets both data and status, overriding port numbers
	decode_socket(&chan->output.dest_socket,cp,optlen);
	setport(&chan->output.dest_socket,DEFAULT_RTP_PORT);
	chan->status.dest_socket = chan->output.dest_socket;
	setport(&chan->status.dest_socket,DEFAULT_STAT_PORT);
      }
      break;
    case LIFETIME:
      chan->lifestart = chan->lifetime = abs(decode_int(cp,optlen));
      break;
    default:
      break;
    }
    cp += optlen;
  }
  // Ensure max_IF > min_IF since they can be set in any order
  if(chan->filter.min_IF > chan->filter.max_IF){
    float const tmp = chan->filter.min_IF;
    chan->filter.min_IF = chan->filter.max_IF;
    chan->filter.max_IF = tmp;
  }
  // Run-time channells get the same sweep check as configured ones, once per packet, before any restart:
  // it refuses a sweep on a non-linear demod (fm, wfm and spectrum also call downconvert()) and a steep ramp
  if(sweep_touched || chan->demod_type != old.demod_type || chan->output.samprate != old.output.samprate)
    check_sweep(chan);
  // Look for sample rate or demod type changes that require a channel restart
  bool restart_needed = false;
  if(chan->output.samprate != old.output.samprate){
    if(Verbose > 1)
      fprintf(stderr,"%s samp rate change %'u -> %'u\n",chan->name,old.output.samprate,chan->output.samprate);
    restart_needed = true;
  }
  if(chan->demod_type != old.demod_type){
    if(Verbose > 1)
      fprintf(stderr,"%s demod change %s (%u) -> %s (%u)\n",chan->name,
	      demod_name_from_type(old.demod_type),old.demod_type,demod_name_from_type(chan->demod_type),chan->demod_type);
    restart_needed = true;
  }
  if(restart_needed){
    chan->sweep.ran = false; // the restarted demod has run no block yet: report the commanded sweep
    chan->sweep.mixed = false; // and has no mixed block for a wrap correction to follow
    if(Verbose > 1)
      fprintf(stderr,"%s restart needed\n",chan->name);
  }
  // Look for filter changes that require resetting them
  bool new_filters_needed = false;
  if(chan->filter.min_IF != old.filter.min_IF || chan->filter.max_IF != old.filter.max_IF || chan->filter.kaiser_beta != old.filter.kaiser_beta)
    new_filters_needed = true;
  if(chan->filter2.out.isb && !old.filter2.out.isb){
    // ISB being turned on
    if(old.output.channels != 2){
      // Force to stereo output
      chan->output.channels = 2;
    }
    if(chan->filter2.blocking == 0)
      // Force filter 2 on if it was off
      chan->filter2.blocking = 1; // will leave it on if isb is turned off, oh well
  }
  if(chan->filter2.blocking != old.filter2.blocking)
    new_filters_needed = true;
  if(chan->filter.min_IF != old.filter.min_IF || chan->filter.max_IF != old.filter.max_IF || chan->filter.kaiser_beta != old.filter.kaiser_beta
     || chan->filter2.kaiser_beta != old.filter2.kaiser_beta)
    new_filters_needed = true;

  if(new_filters_needed && !restart_needed){ // On a restart the demod will set up the new filter
    set_channel_filter(chan);
    // Retune if necessary to accommodate edge of passband
    // but only if a change was commanded, to prevent a tuning war
    set_freq(chan,chan->tune.freq);
  }
  if(chan->demod_type == FM_DEMOD)
    chan->output.channels = 1; // demod_fm() is mono only; it sends one sample per frame whatever this says

  // changes in samprae, channel count or encoding require a new RTP payload type
  bool new_pt_needed = false;
  if(chan->output.samprate != old.output.samprate || chan->output.channels != old.output.channels || chan->output.encoding != old.output.encoding)
    new_pt_needed = true;

  if(new_pt_needed){
    int const pt = pt_from_info(chan->output.samprate,chan->output.channels, chan->output.encoding);
    if(pt == -1){
      fprintf(stderr,"%s can't allocate payload type for samprate %'u, channels %u, encoding %u\n",
	      chan->name,chan->output.samprate,chan->output.channels,chan->output.encoding);
      // Keep old settings?
      chan->output.samprate = old.output.samprate;
      chan->output.channels = old.output.channels;
      chan->output.encoding = old.output.encoding;
    } else
      chan->output.rtp.type = pt;
  }
  return restart_needed;
}
// Return TRUE if command is invalid or a simple poll not requiring a dedicated response
bool is_poll(uint8_t const * const buffer,int const length){
  if(buffer == NULL || length < 2)
    return true;

  // First pass to execute any PRESET command first
  uint8_t const *cp = buffer;
  while(cp < buffer + length - 1){ // need at least a type and a length byte
    enum status_type const type = *cp++; // increment cp to length field
    if(type == EOL)
      break; // end of list, no length
    unsigned int optlen = *cp++;
    if(optlen & 0x80){
      // length is >= 128 bytes; fetch actual length from next N bytes, where N is low 7 bits of optlen
      int length_of_length = optlen & 0x7f;
      if(length_of_length > (int)sizeof(optlen) || cp + length_of_length > buffer + length)
	break; // length field runs off the end of the packet; don't read past it
      optlen = 0;
      while(length_of_length > 0){
	optlen <<= 8;
	optlen |= *cp++;
	length_of_length--;
      }
    }
    if(cp + optlen >= buffer + length)
      break; // invalid length; we can't continue to scan
    assert(type != EOL); // Should be caught above
    switch(type){
    case OUTPUT_SSRC:
    case COMMAND_TAG:
      break; // OK in a poll
    default:
      return false; // any other type is a command
    }
    cp += optlen;
  }
  return true;
}
// Encode contents of frontend and chan structures as command or status packet
// packet argument must be long enough!!
// Convert values from internal to engineering units
static unsigned long encode_radio_status(struct frontend const * const frontend,chan_t const * const chan,uint8_t * const packet, unsigned long const len){
  uint8_t *bp = packet;
  *bp++ = STATUS; // 0 = status, 1 = command
  // Now used as channel ID, so present in all modes
  encode_int32(&bp, OUTPUT_SSRC, chan ? chan->output.rtp.ssrc : 0);
  if(strlen(frontend->description) > 0)
    encode_string(&bp,DESCRIPTION,frontend->description,strlen(frontend->description));

  int64_t now = gps_time_ns();
  encode_int64(&bp,GPS_TIME,now);
  encode_int32(&bp,INPUT_SAMPRATE,(uint32_t)llrint(frontend->samprate)); // Already defined on the wire as integer Hz, shouldn't change now
  encode_bool(&bp,FE_ISREAL,frontend->isreal);
  encode_double(&bp,CALIBRATE,frontend->calibrate);
  if(!isnan(frontend->rf_gain) && isfinite(frontend->rf_gain))
    encode_float(&bp,RF_GAIN,frontend->rf_gain);
  encode_double(&bp,FIRST_LO_FREQUENCY,frontend->frequency); // Hz
  if(!isnan(frontend->rf_atten) && isfinite(frontend->rf_atten))
    encode_float(&bp,RF_ATTEN,frontend->rf_atten);
  if(!isnan(frontend->rf_level_cal) && isfinite(frontend->rf_level_cal))
    encode_float(&bp,RF_LEVEL_CAL,frontend->rf_level_cal); // not sent unless set
  encode_bool(&bp,RF_AGC,frontend->rf_agc);
  if(frontend->lna_gain != 0 || frontend->mixer_gain != 0 || frontend->if_gain != 0){
    // This should be specifically enabled only for front ends that have them
    encode_int32(&bp,LNA_GAIN,frontend->lna_gain);
    encode_int32(&bp,MIXER_GAIN,frontend->mixer_gain);
    encode_int32(&bp,IF_GAIN,frontend->if_gain);
  }
  if(!isnan(frontend->gain_error))
    encode_float(&bp,IQ_IMBALANCE, power2dB(frontend->gain_error));
  if(!isnan(frontend->phase_error))
    encode_float(&bp,IQ_PHASE, frontend->phase_error);
  encode_float(&bp,FE_LOW_EDGE,frontend->min_IF);
  encode_float(&bp,FE_HIGH_EDGE,frontend->max_IF);
  encode_int32(&bp,AD_BITS_PER_SAMPLE,frontend->bitspersample);
  encode_int32(&bp,FILTER_BLOCKSIZE,frontend->in.ilen);
  encode_int32(&bp,FILTER_FIR_LENGTH,frontend->in.impulse_length);
  // Level is absolute relative to A/D saturation, so +3dB for real vs complex
  encode_float(&bp,IF_POWER,power2dB(frontend->if_power * scale_ADpower2FS(frontend)));
  encode_int64(&bp,AD_OVER,frontend->overranges);
  if(frontend->overranges != 0)
    encode_int64(&bp,SAMPLES_SINCE_OVER,frontend->samp_since_over);
  encode_socket(&bp,STATUS_DEST_SOCKET,&frontend->metadata_dest_socket);
  // End of front end params

  // Channel-specific params
  if(chan == NULL)
    goto done;
  encode_int64(&bp,COMMAND_TAG,chan->status.tag); // at top to make it easier to spot in dumps
  encode_int64(&bp,CMD_CNT,chan->status.packets_in); // integer
  encode_int32(&bp,LIFETIME,chan->lifetime);
  encode_int64(&bp,INPUT_SAMPLES,chan->filter.out.sample_index);
  // Tuning
  encode_double(&bp,RADIO_FREQUENCY,chan->tune.freq); // Hz
  encode_double(&bp,SECOND_LO_FREQUENCY,chan->tune.second_LO); // Hz
  encode_int32(&bp,FILTER_DROPS,chan->filter.out.block_drops);  // count

  // Adjust for A/D width
  if(!isnan(chan->sig.n0) && isfinite(chan->sig.n0) && chan->sig.n0 > 0)
    encode_float(&bp,NOISE_DENSITY,power2dB(chan->sig.n0));
  // Modulation mode
  encode_byte(&bp,DEMOD_TYPE,(uint8_t)chan->demod_type); // must not exceed 255 entries (unlikely)
  {
    size_t len = strlen(chan->preset);
    if(len > 0 && len < sizeof chan->preset)
      encode_string(&bp, PRESET, chan->preset, len);
  }
  encode_float(&bp,KAISER_BETA,chan->filter.kaiser_beta); // Dimensionless
  encode_float(&bp,LOW_EDGE,chan->filter.min_IF); // Hz
  encode_float(&bp,HIGH_EDGE,chan->filter.max_IF); // Hz
  encode_int32(&bp,OUTPUT_SAMPRATE,chan->output.samprate); // Hz
  encode_float(&bp,BASEBAND_POWER,power2dB(chan->sig.bb_power));
  encode_int32(&bp,OUTPUT_CHANNELS,chan->output.channels);

  // Mode-specific params
  switch(chan->demod_type){
  case LINEAR_DEMOD:
    encode_bool(&bp,PLL_ENABLE,chan->pll.enable); // bool
    if(chan->pll.enable){
      encode_float(&bp,FREQ_OFFSET,chan->sig.foffset);     // Hz; used differently in linear and fm
      encode_bool(&bp,PLL_LOCK,chan->pll.lock);
      encode_bool(&bp,PLL_SQUARE,chan->pll.square);
      encode_float(&bp,PLL_PHASE,chan->pll.cphase); // radians
      encode_float(&bp,PLL_BW,chan->pll.loop_bw);   // hz
      encode_int64(&bp,PLL_WRAPS,chan->pll.rotations); // count of complete 360-deg rotations of PLL phase - SIGNED
      encode_float(&bp,PLL_SNR,power2dB(chan->pll.snr)); // abs ratio -> dB
    }
    encode_bool(&bp,ENVELOPE,chan->linear.env);
    encode_double(&bp,SHIFT_FREQUENCY,chan->tune.shift); // Hz
    encode_bool(&bp,AGC_ENABLE,chan->linear.agc);
    if(chan->linear.agc){
      encode_float(&bp,AGC_HANGTIME,chan->linear.hangtime); // sec
      encode_float(&bp,AGC_THRESHOLD,voltage2dB(chan->linear.threshold)); // amplitude -> dB
      encode_float(&bp,AGC_RECOVERY_RATE,voltage2dB(chan->linear.recovery_rate)); // amplitude/ -> dB/sec
    }
    encode_bool(&bp,INDEPENDENT_SIDEBAND,chan->filter2.out.isb);
    encode_float(&bp,GAIN,voltage2dB(chan->output.gain));
    break;
  case FM_DEMOD:
    if(chan->fm.tone_freq != 0){
      encode_float(&bp,PL_TONE,chan->fm.tone_freq);
      encode_float(&bp,PL_DEVIATION,chan->fm.tone_deviation);
    }
    if(chan->fm.dcs_code != 0){
      encode_int(&bp,DCS_CODE,chan->fm.dcs_code);
      encode_bool(&bp,DCS_INVERTED,chan->fm.dcs_inverted);
    }
    encode_float(&bp,FREQ_OFFSET,chan->sig.foffset);     // Hz; used differently in linear and fm
    encode_bool(&bp,THRESH_EXTEND,chan->fm.threshold);
    encode_float(&bp,PEAK_DEVIATION,chan->fm.pdeviation); // Hz
    if(chan->fm.rate < 1)
      encode_float(&bp,DEEMPH_TC,-1.0f/(log1pf(-chan->fm.rate) * chan->output.samprate)); // ad-hoc
    else
      encode_float(&bp,DEEMPH_TC,0);
    encode_float(&bp,DEEMPH_GAIN,voltage2dB(chan->fm.gain));
    encode_float(&bp,FM_SNR,power2dB(chan->fm.snr));
    encode_bool(&bp,PLL_ENABLE,chan->pll.enable); // bool
    break;
  case WFM_DEMOD:
    // Relevant only when squelches are active
    encode_float(&bp,FREQ_OFFSET,chan->sig.foffset);     // Hz; used differently in linear and fm
    encode_bool(&bp,THRESH_EXTEND,chan->fm.threshold);
    encode_float(&bp,PEAK_DEVIATION,chan->fm.pdeviation); // Hz
    if(chan->fm.rate < 1)
      encode_float(&bp,DEEMPH_TC,-1.0f/(log1pf(-chan->fm.rate) * FULL_SAMPRATE)); // ad-hoc
    else
      encode_float(&bp,DEEMPH_TC,0);
    encode_float(&bp,DEEMPH_GAIN,voltage2dB(chan->fm.gain));
    encode_float(&bp,FM_SNR,power2dB(chan->fm.snr));
    break;
  case SPECT_DEMOD:
  case SPECT2_DEMOD:
    encode_int(&bp,WINDOW_TYPE,chan->spectrum.window_type);
    encode_float(&bp,RESOLUTION_BW,chan->spectrum.rbw); // Hz
    encode_int(&bp,BIN_COUNT,chan->spectrum.bin_count);
    encode_float(&bp,CROSSOVER,chan->spectrum.crossover);
    if(chan->spectrum.window_type == GAUSSIAN_WINDOW || chan->spectrum.window_type == KAISER_WINDOW)
      encode_float(&bp,SPECTRUM_SHAPE,chan->spectrum.shape);
    encode_int(&bp,SPECTRUM_FFT_N,chan->spectrum.fft_n);
    encode_float(&bp,NOISE_BW,chan->spectrum.noise_bw);
    encode_int(&bp,SPECTRUM_AVG,chan->spectrum.fft_avg);
    encode_float(&bp, SPECTRUM_OVERLAP, chan->spectrum.overlap);
    // encode bin data here? maybe change this, it can be a lot
    // Also need to unwrap this, frequency data is dc....max positive max negative...least negative
    // bin_count is the latest request; bin_data may not have been resized to it yet
    if(chan->spectrum.bin_data == NULL || chan->spectrum.bin_count > chan->spectrum.bin_data_size)
      break;
    // BIN_COUNT comes straight from the network and isn't limited, but the packet buffer
    // (PKTSIZE on the caller's stack) is. 17,000 float bins wrote past the end of it and
    // crashed radiod. Leave the bin data out of a status that can't hold it, keeping room
    // for the bin data header, base/step and the few fields that follow (at most ~70 bytes)
    if((unsigned long)(bp - packet) + 100 + chan->spectrum.bin_count * (chan->demod_type == SPECT_DEMOD ? sizeof(float) : 1) > len){
      if(Verbose > 1)
	fprintf(stderr,"%s: %d bins won't fit in a status packet\n",chan->name,chan->spectrum.bin_count);
      break;
    }
    if(chan->demod_type == SPECT_DEMOD)
      encode_vector(&bp,BIN_DATA,chan->spectrum.bin_data,chan->spectrum.bin_count);
    else {
      uint8_t *bins = malloc(chan->spectrum.bin_count);
      if(bins == NULL){
	fprintf(stderr,"malloc of spectrum data failed\n");
      } else if(!isnan(chan->spectrum.base) && isfinite(chan->spectrum.base)
		&& !isnan(chan->spectrum.step) && isfinite(chan->spectrum.step)){
	encode_float(&bp,SPECTRUM_BASE, chan->spectrum.base);
	encode_float(&bp,SPECTRUM_STEP, chan->spectrum.step);
	encode_byte_data(chan,bins);
	encode_string(&bp,BIN_BYTE_DATA,bins,chan->spectrum.bin_count);
      }
      FREE(bins); // here, not just above, or it leaked whenever base or step wasn't finite
    }
    break;
  default:
    break;
  }
  // Stuff not relevant in spectrum analysis mode
  if(chan->demod_type != SPECT_DEMOD && chan->demod_type != SPECT2_DEMOD){
    encode_bool(&bp,SNR_SQUELCH,chan->squelch.snr_enable);
    encode_float(&bp,SQUELCH_OPEN,power2dB(chan->squelch.open));
    encode_float(&bp,SQUELCH_CLOSE,power2dB(chan->squelch.close));
    encode_int32(&bp,RTP_TIMESNAP,chan->output.rtp.timestamp);
    encode_int64(&bp,OUTPUT_DATA_PACKETS,chan->output.rtp.packets);
    encode_int(&bp,FILTER2,chan->filter2.blocking);
    if(chan->filter2.blocking != 0){
      encode_int(&bp,FILTER2_BLOCKSIZE,chan->filter2.in.ilen);
      encode_int(&bp,FILTER2_FIR_LENGTH,chan->filter2.in.impulse_length);
      encode_float(&bp,FILTER2_KAISER_BETA,chan->filter2.kaiser_beta);
    }
    // Output levels are already normalized since they scaled by a fixed 32767 for conversion to int16_t
    encode_float(&bp,OUTPUT_LEVEL,power2dB(chan->output.power)); // power ratio -> dB
    encode_int64(&bp,OUTPUT_SAMPLES,chan->output.samples);
    if(chan->output.encoding == OPUS || chan->output.encoding == OPUS_VOIP){
      encode_int(&bp,OPUS_BIT_RATE,chan->opus.bitrate);
      encode_int(&bp,OPUS_BANDWIDTH,chan->opus.bandwidth);
      encode_int(&bp,OPUS_APPLICATION,chan->opus.application);
      encode_int(&bp,OPUS_FEC,chan->opus.fec);
      encode_bool(&bp,OPUS_DTX,chan->opus.dtx);
    }
    encode_float(&bp,HEADROOM,voltage2dB(chan->output.headroom)); // amplitude -> dB
    // Sweep: all four on a linear channel (zeros included) and the epoch of the latest block's sweep while one
    // is in force; elsewhere only nonzero values, as before. The four are the values in force for that block
    // (chan->sweep.now), so a packet never pairs a commanded value with an in-force epoch.
    // Loop-order invariant: this runs on the channel's own thread, in response(), which handle_commands()
    // calls at the top of each demod loop pass, i.e. after downconvert() ran the block that took any
    // command decoded on the previous pass. That thread is the only writer of tune.sweep_* and chan->sweep
    {
      struct sweep_params const sp = chan_sweep(chan);
      encode_sweep_status(&bp,&sp,&chan->sweep,chan->demod_type == LINEAR_DEMOD);
    }

    // Source address we're using to send data
    // Get the local socket for the output stream
    // Going connectionless with Output_fd broke this. The source port is filled in, but the source address is all zeroes because
    // it depends on the specific output address, which is only known from a routing table lookup. Oh well.
    // Also this doesn't return anything until the socket is first transmitted on
    {
      socklen_t len = sizeof(chan->output.source_socket);
      int const outsock = chan->output.ttl != 0 ? Output_fd : Output_fd0;
      getsockname(outsock,(struct sockaddr *)&chan->output.source_socket,&len);
    }
    encode_socket(&bp,OUTPUT_DATA_SOURCE_SOCKET,&chan->output.source_socket);
    // Where we're sending PCM output
    encode_socket(&bp,OUTPUT_DATA_DEST_SOCKET,&chan->output.dest_socket);
    encode_int32(&bp,OUTPUT_TTL,chan->output.ttl);
    encode_byte(&bp,RTP_PT,chan->output.rtp.type);
    encode_int32(&bp,STATUS_INTERVAL,chan->status.output_interval);
    encode_int(&bp,OUTPUT_ENCODING,chan->output.encoding);
    encode_int(&bp,MAXDELAY,chan->output.maxdelay);
  }
  encode_int64(&bp,OUTPUT_METADATA_PACKETS,chan->status.packets_out);
  // Don't send test points unless they're in use
  if(!isnan(chan->tp1))
    encode_float(&bp,TP1,chan->tp1);
  if(!isnan(chan->tp2))
    encode_float(&bp,TP2,chan->tp2);
  encode_int64(&bp,SETOPTS,chan->options);
  encode_int64(&bp,OUTPUT_ERRORS,chan->output.errors);
 done:;
  encode_eol(&bp);
  if(bp < packet + len)
    memset(bp, 0, packet + len - bp); // Wipe remainder of buffer
  return bp - packet;
}
