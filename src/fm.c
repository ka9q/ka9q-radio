// FM demodulation and squelch for ka9q-radio
// Copyright 2018-2025, Phil Karn, KA9Q
#include <assert.h>
#include <pthread.h>
#include <string.h>
#include <math.h>
#include <complex.h>
#include <fftw3.h>

#include "misc.h"
#include "iir.h"
#include "filter.h"
#include "radio.h"
#include "sched.h"

float fm_snr(float r);

// FM demodulator thread
int demod_fm(void *arg){
  chan_t * const chan = arg;
  assert(chan != NULL);
  if(chan == NULL)
    return -1;

  int const samprate = chan->output.samprate; // Doesn't change, keep local copy
  {
    int const blocksize = (int)lrint(samprate * Blocktime);
    if(create_filter_output(&chan->filter.out,&chan->frontend->in,blocksize,COMPLEX) != 0){
      chan->demod_type = INVALID_DEMOD;
      return -1;
    }
  }
  // Set main filter
  set_channel_filter(chan);
  float complex phase_memory = 0;
  chan->output.channels = 1; // Only mono for now
  if(!isfinite(chan->squelch.open) || chan->squelch.open < 0)
    chan->squelch.open = 6.3f;  // open above ~ +8 dB
  if(!isfinite(chan->squelch.close) || chan->squelch.close < 0)
    chan->squelch.close = 4.0f; // close below ~ +6 dB

  chan->fm.devmax = 5000.f; // nominal peak deviation Hz
  chan->fm.modbw = 3000.f;   // maximum modulating frequency Hz

  struct goertzel tone_detect; // PL tone detector state
  float lpf_energy = 0;
  struct iir lpf = {0};
  setIIRlp(&lpf,300.f / samprate);
  if(chan->fm.tone_freq != 0){
    // Set up PL tone squelch
    init_goertzel(&tone_detect,chan->fm.tone_freq/samprate);
  }
  // Always initialised: a PRESET command can set a DCS code without
  // restarting this demodulator
  struct dcs_decoder dcs;
  init_dcs_decoder(&dcs,(float)samprate);
  float const alpha = -(float)expm1(-Blocktime / 1.0); // Smoothing for estimated frequency offset
  assert(isfinite(alpha) && alpha > 0.0f && alpha <= 1.0f);
  struct audio_notch notch = {0};
  float deemph_state = 0;
  int squelch_state = 0; // Number of blocks for which squelch remains open
  int const pl_integrate_samples = (int)lrint(samprate * 0.24f); // 240 milliseconds (spec is < 250 ms). 12 blocks @ 24 kHz
  int pl_sample_count = 0;
  float old_pl_phase = 0;
  bool tone_mute = true; // When tone squelch enabled, mute until the tone is detected
  chan->output.gain = (2.0f * chan->output.headroom *  samprate) / fabsf(chan->filter.min_IF - chan->filter.max_IF);
  bool restart_needed = false;
  realtime(chan->prio);
  while(!restart_needed){
    restart_needed = handle_commands(chan);
    int r;
    if(restart_needed || (r = downconvert(chan)) == -1)
      break; // restart or terminate
    else if(r == 1)
      continue; // channel inactive; poll for commands

    // r == 0 is normal return
    float complex const * restrict const buffer = chan->baseband; // For convenience
    int const N = chan->sampcount;
    assert(N >= 2);

    /* there are two SNR estimators:
       1. fast and general using the existing signal power and noise density estimates
       2. a FM-specific estimator that computes the variance of amplitude to its mean
          since FM is constant envelope, any variance is noise

       The simple estimator is used first. If it's below threshold and the squelch is closed, don't bother with the variance estimator.
       Above threshold, or if the squelch is still open, run the variance estimator and use it
       unfortunately the fancy variance-based estimation is biased high by correlated noise samples by IF filter
    */
    float const noise = chan->sig.n0 * fabsf(chan->filter.max_IF - chan->filter.min_IF); // noise power estimate
    float const beta = 0.5f; // threshold extension factor
    // Simple SNR estimate: Power/(N0 * Bandwidth) - 1
    float const snr = noise == 0 ? INFINITY : (chan->sig.bb_power / noise) - 1.0f;
    if(chan->squelch.snr_enable || (squelch_state <= 0 && snr < chan->squelch.close)){ // Save the trouble if the signal just isn't there
      chan->fm.snr = max(0.0f, snr); // Just make sure it isn't negative. Log() doesn't like that.
    } else {
      // variance estimation. first get average amplitude (lots of square roots)
      float avg_amp = 0;
      float amplitudes[N];
      for(int n = 0; n < N; n++)
	avg_amp += amplitudes[n] = sqrtf(cnrmf(buffer[n]));    // avoid cabsf() to encourage vectorization
      avg_amp /= N;

      // Compute variance in second pass.
      // Two passes are supposed to be more numerically stable, but is it really necessary?
      float fm_variance = 0;
      for(int n=0; n < N; n++)
	fm_variance += (amplitudes[n] - avg_amp) * (amplitudes[n] - avg_amp);

      // The result is biased up at low SNR:
      // complex gaussian RVs have Rayleigh/Ricean amplitudes and exponentially distributed powers
      // Run through a correction function
      // The bias is small at high SNR, but we most need accuracy near threshold
      float const snr = fm_snr(avg_amp*avg_amp * (N-1) / fm_variance); // power ratio
      chan->fm.snr = max(0.0f, snr); // Just make sure it isn't negative. Log() doesn't like that.
    }
    /* Hysteresis squelch using selected SNR (basic signal SNR or FM ampitude variance/average
       'squelch_state' is a block countdown timer that sequences squelch closing
       A. 'squelch_state' is restarted at squelch_state_max (>= 4 frames) whenever the SNR is above the open threshold
       B. Else if the squelch is open but the SNR falls below the close threshold, decrement the squelch_state
       C. Else leave squelch_state alone. (ie, SNR is in the hysteresis region)
       if squelch_state == 1, 2 or 3 send a silent (zeroes) frame and wait for next frame.
       I.e, send 3 frames of silence after the squelch closes
       When squelch_state reaches 0, stop decrementing and stop sending, but maintain rtp timestamps.
       squelch_state == 0 : fully closed, no RTP stream
                     == 1, 2, 3 : send a silent RTP frame
                            >=4 : squelch is fully open

       The user parameter chan->squelch.tail thus controls how many blocks the squelch will remain open
       after the SNR falls below the close threshold. This is always followed by several blocks of silence, then the stream stops.
       If at any time the SNR >= open threshold, the sequence is aborted, the timer is restarted and normal operation continues
    */
    int const squelch_state_max = chan->squelch.tail + 5;
    if(chan->fm.snr >= chan->squelch.open){
      squelch_state = squelch_state_max; // hold open
    } else if(squelch_state > 0 && (chan->fm.snr < chan->squelch.close || squelch_state < squelch_state_max)){
      squelch_state--; // initiate or continue closing
    }
    // mini sequencer for multi-frame squelch closing sequence
    // squelch_state decrements 3..2..1..0
    switch(squelch_state){
    default: // squelch is fully open
      break;
    case 4: // squelch starting to close
      chan->response_needed = true; // force update to indicate squelch is closing
      reset_goertzel(&tone_detect);
      if(chan->fm.dcs_code != 0)
	reset_dcs_decoder(&dcs);
      /* fallthrough */
    case 3:
    case 2:
    case 1:
      phase_memory = 0;
      pl_sample_count = 0;
      chan->output.power = 0;  // don't keep resending previous value
      /* fallthrough */
    case 0: // squelch completely closed
      notch = (struct audio_notch){0}; // the next transmission doesn't hear this one's tone
      send_output(chan,NULL,N,squelch_state == 0);
      continue;
    }
    float baseband[N];    // Demodulated FM baseband
    if(chan->pll.enable){
      float pdev = chan->fm.devmax / samprate;
      if(!chan->pll.was_on){
	chan->pll.was_on = true;
	init_pll(&chan->pll.pll);
	float bw = 500.0f / samprate; // empirical, play with this
	set_pll_params(&chan->pll.pll, bw, M_SQRT1_2f);
	set_pll_limits(&chan->pll.pll, -pdev, +pdev); // clip to +/-deviation
      }
      for(int n=0; n < N; n++){
	float complex const s = buffer[n] * conjf(nco(chan->pll.pll.vco_phase)); // mix vco with input, -0.5 to +0.5 cycle/sample
	float phase = cargpif(s); // Scale to -1 to +1 peak

	if(chan->fm.threshold){
	  // Clamp to peak deviation
	  if(fabsf(phase) > chan->fm.devmax/samprate)
	    phase = copysignf(chan->fm.devmax/samprate, phase);

	  // Weight by IF amplitude
	  float p = cnrmf(buffer[n]);
	  if(p > 0){
	    p /= (p + beta * noise);
	    phase *= p;
	  } else
	    phase = 0;
	}
	baseband[n] = 2 * run_pll(&chan->pll.pll,phase);
	phase_memory = buffer[n];
      }
    } else {
      // Straight carg/atan demodulation
      float p0 = cnrmf(phase_memory);
      if(p0 > 0)
	p0 /= (p0 + beta * noise);
      chan->pll.was_on = false;
      for(int n=0; n < N; n++){
	float complex s = buffer[n] * conjf(phase_memory);
	float phase = cargpif(s); // Scale to -1 to +1 peak

	if(chan->fm.threshold){
	  // Clamp to peak deviation
	  if(fabsf(phase) > chan->fm.devmax/samprate)
	    phase = copysignf(chan->fm.devmax/samprate, phase);

	  // Weight by IF amplitude
	  float p1 = cnrmf(buffer[n]);
	  if(p1 > 0)
	    p1 /= (p1 + beta * noise);
	  phase *= p0 * p1;
	  //	  chan->tp1 = p0 * p1;
	  p0 = p1;
	}
	baseband[n] = phase;
	phase_memory = buffer[n];
      }
    }
    if(squelch_state == squelch_state_max){
      // Squelch fully open; look at deviation peaks
      // clamp these values when squelch is closing
      float peak_positive_deviation = 0;
      float peak_negative_deviation = 0;   // peak neg deviation
      float frequency_offset = 0;      // Average frequency

      for(int n=0; n < N; n++){
	frequency_offset += baseband[n];
	if(baseband[n] > peak_positive_deviation)
	  peak_positive_deviation = baseband[n];
	else if(baseband[n] < peak_negative_deviation)
	  peak_negative_deviation = baseband[n];
      }
      frequency_offset *= samprate * 0.5f / N;  // scale to Hz
      // Update smoothed frequency offset and peak deviation
      chan->sig.foffset += alpha * (frequency_offset - chan->sig.foffset);

      // Remove frequency offset from deviation peaks and scale to full cycles
      peak_positive_deviation *= samprate * 0.5f;
      peak_negative_deviation *= samprate * 0.5f;
      peak_positive_deviation -= chan->sig.foffset;
      peak_negative_deviation -= chan->sig.foffset;
      chan->fm.pdeviation = max(peak_positive_deviation,-peak_negative_deviation);
    }
    // in PM (not flat FM) remove DC before tone squelch; energy measurement responds to DC
    if(chan->fm.rate != 1){
      float const dc = 2.0f * chan->sig.foffset / samprate;
      for(int n=0; n < N; n++){
	baseband[n] -= dc;
      }
    }
    if(chan->fm.dcs_code != 0){
      for(int n = 0; n < N; n++)
	process_dcs_sample(&dcs,baseband[n]);
    }
    if(chan->fm.tone_freq != 0){
      // PL/CTCSS tone squelch
      // use samples after DC removal but before de-emphasis and gain scaling
      for(int n=0; n < N; n++){
	update_goertzel(&tone_detect,baseband[n]); // input is -1 to +1
	float const y = applyIIR(&lpf,baseband[n]); // should be unity gain in passband
	lpf_energy += y*y;
	if(chan->options & (1LL<<0)){
	  // Test option: let's hear the LPF output
	  baseband[n] = y;
	}
	pl_sample_count++;
	if(pl_sample_count >= pl_integrate_samples){
	  // Peak deviation of PL tone in Hz
	  float complex const c = output_goertzel(&tone_detect); // gain of N/2 scales half cycles per sample to full cycles per interval
	  float const g = sqrtf(cnrmf(c)) / pl_sample_count; // peak PL tone deviation in Hz per sample
	  chan->fm.tone_deviation = samprate * g; // peak PL tone deviation in Hz
	  // Compute phase jump between integration periods as a fine frequency error indication
	  float const p = cargpif(c) / 2.0f; // +/- 0.5 rev
	  float iptr = 0;
	  // Update previous phase by the number of intervening PL tone cycles
	  old_pl_phase += chan->fm.tone_freq * pl_sample_count / samprate;
	  float np = 2.0f * modff(p - old_pl_phase,&iptr); // see how much it's jumped, scale to +/-1 *half* rev
	  old_pl_phase = p;
	  np = np < -1.0f ? np + 2.0f : np > 1.0f ? np - 2.0f : np; // and bring to principal range, -1 to +1 half cycle per interval: 0.5 Hz / .24 sec = 2 Hz
	  assert(np >= -1.0f && np <= 1.0f);

	  lpf_energy /= pl_sample_count; // filter output average energy per sample, range 0 to +1 half-rev^2 per sample
	  if(chan->options & (1LL<<1)){
	    // Experimental, needs a new 300 Hz audio LPF before it is ready. Otherwise lots of low frequency voice can falsely gate it off
	    // Scale g*g to half revs per sample^2, same as lpf_energy
	    tone_mute = (2.0f * g * g / lpf_energy) < 0.25f; // boolean result: if tone -6 dB to LPF total, mute.
	  } else {
	    // Use old tone mute threshold
	    tone_mute = chan->fm.tone_deviation < 250.0f || fabsf(np) > .10f; // note boolean result. ~0.2 Hz offset
	  }
	  reset_goertzel(&tone_detect);
	  lpf_energy = 0;
	  pl_sample_count = 0;
	}
      }
      if(tone_mute){
	chan->output.power = 0;
	notch = (struct audio_notch){0};
	send_output(chan,NULL,N,true); // Keep track of timestamps and mute state
	continue;
      }
    }
    if(chan->fm.dcs_code != 0 &&
       !dcs_decoder_matches(&dcs,chan->fm.dcs_code,chan->fm.dcs_inverted)){
      chan->output.power = 0;
      notch = (struct audio_notch){0};
      send_output(chan,NULL,N,true);
      continue;
    }
    if(chan->fm.rate != 1){
      // Apply de-emphasis if configured
      float const rate = chan->fm.rate;
      float const gain = chan->fm.gain;
      for(int n=0; n < N; n++){
	deemph_state += rate * (gain * baseband[n] - deemph_state);
	baseband[n] = deemph_state;
      }
    }
    // Remove a configured CTCSS tone from the output audio only: tone and DCS squelch above
    // see the unfiltered discriminator output
    if(chan->fm.notch_freq != 0){
      for(int n = 0; n < N; n++)
        baseband[n] = apply_audio_notch(&notch,baseband[n],chan->fm.notch_freq,samprate);
    } else
      notch = (struct audio_notch){0}; // turned off: turned on again, it starts afresh
    // Compute audio output level
    // Constant gain used by FM only; automatically adjusted by AGC in linear modes
    // We do this in the loop because BW can change
    // Force reasonable parameters if they get messed up or aren't initialized
    float const gain = (2.0f * chan->output.headroom *  samprate) / fabsf(chan->filter.min_IF - chan->filter.max_IF);
    chan->output.gain = gain;
    float output_energy = 0;
    for(int n=0; n < N; n++){
      float const s = gain * baseband[n];
      output_energy += s * s;
      baseband[n] = s;
      assert(fabsf(s) < 100.0f); // sanity
    }
    chan->output.power = output_energy / N;
    if(send_output(chan,baseband,N,false) < 0)
      break; // no valid output stream; terminate!
  }
  response(chan); // in case one is pending as we're restarting
  return chan->demod_type == INVALID_DEMOD ? -1 : 0;
}
// The amplitude of a noisy FM signal has a Rice distribution
// Given the ratio 'r' of the mean and standard deviation measurements, find the
// ratio 'theta' of the Ricean parameters 'nu' and 'sigma', the true
// signal and noise amplitudes
// Pure noise is Rayleigh, which has mean/stddev = sqrt(pi/(4-pi)) or meansq/variance = pi/(4-pi) = 5.63 dB
// See Wikipedia article on "Rice Distribution"
static float xi(float thetasq){
  float t = (2.0f + thetasq) * i0f(0.25f * thetasq) + thetasq * i1f(0.25f * thetasq);
  t *= t;
  return 2.0f + thetasq - (0.125f * M_PIf) * expf(-0.5f * thetasq) * t;
}

float fm_snr(float const r){
  if(r <= M_PIf / (4.0f - M_PIf)) // shouldn't be this low even on pure noise
    return 0.0f;

  if(r > 100.0f) // 20 dB
    return r; // Formula blows up for large SNR, and correction is tiny anyway

  float thetasq = r;
  for(int i=0;i < 10; i++){
    float othetasq = thetasq;
    thetasq = xi(thetasq) * (1.0f + r) - 2.0f;
    if(fabsf(thetasq - othetasq) <= 0.01f)
      break; // converged
  }
  return thetasq;
}
