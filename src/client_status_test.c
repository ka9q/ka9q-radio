// Unit tests for decode_client_status() (client_status.c): every tag radiod sends, presence, and damaged packets,
// and that it agrees with decode_radio_status() wherever both decode a tag
// make client_status_test && ./client_status_test ; exits 0 when every test passes
// Copyright 2026, Matthew Kaufman, KA6SQG
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include "misc.h"
#include "status.h"
#include "client_status.h"
#include "radio.h" // only for the comparison with decode_radio_status(); a client does not need it

int Verbose;
double Blocktime = 0.02; // radio.c's, read by radio.h's sweep helpers

static struct sockaddr_in Status_sock = { .sin_family = AF_INET, .sin_port = 0x8e13, .sin_addr.s_addr = 0x0101a8ef };
static struct sockaddr_in Source_sock = { .sin_family = AF_INET, .sin_port = 0x1234, .sin_addr.s_addr = 0x0a00000a };
static struct sockaddr_in6 Dest_sock = { .sin6_family = AF_INET6, .sin6_port = 0x8c13 };

// A status with every tag radiod sends, each with a value of its own
// radiod never sends them all at once (they depend on the demodulator), but nothing stops a packet holding them
static int full_packet(uint8_t *packet){
  uint8_t *bp = packet;
  encode_int32(&bp,OUTPUT_SSRC,446000);
  encode_string(&bp,DESCRIPTION,"test front end",14);
  encode_int64(&bp,GPS_TIME,1450000000123456789LL);
  encode_int32(&bp,INPUT_SAMPRATE,64800000);
  encode_bool(&bp,FE_ISREAL,true);
  encode_double(&bp,CALIBRATE,-1.5e-6);
  encode_float(&bp,RF_GAIN,21.5f);
  encode_double(&bp,FIRST_LO_FREQUENCY,455.125e6);
  encode_float(&bp,RF_ATTEN,3.0f);
  encode_float(&bp,RF_LEVEL_CAL,-12.25f);
  encode_bool(&bp,RF_AGC,true);
  encode_int32(&bp,LNA_GAIN,14);
  encode_int32(&bp,MIXER_GAIN,12);
  encode_int32(&bp,IF_GAIN,9);
  encode_float(&bp,IQ_IMBALANCE,0.125f);
  encode_float(&bp,IQ_PHASE,-0.01f);
  encode_float(&bp,FE_LOW_EDGE,-2.4e6f);
  encode_float(&bp,FE_HIGH_EDGE,2.4e6f);
  encode_int32(&bp,AD_BITS_PER_SAMPLE,12);
  encode_int32(&bp,FILTER_BLOCKSIZE,1296000);
  encode_int32(&bp,FILTER_FIR_LENGTH,324001);
  encode_float(&bp,IF_POWER,-31.5f);
  encode_int64(&bp,AD_OVER,77);
  encode_int64(&bp,SAMPLES_SINCE_OVER,5000000000LL);
  encode_socket(&bp,STATUS_DEST_SOCKET,&Status_sock);

  encode_int64(&bp,COMMAND_TAG,0xdeadbeef);
  encode_int64(&bp,CMD_CNT,4242);
  encode_int32(&bp,LIFETIME,250);
  encode_int64(&bp,INPUT_SAMPLES,123456789012LL);
  encode_double(&bp,RADIO_FREQUENCY,460.0125e6);
  encode_double(&bp,SECOND_LO_FREQUENCY,-4.8875e6);
  encode_int32(&bp,FILTER_DROPS,3);
  encode_float(&bp,NOISE_DENSITY,-151.5f);
  encode_byte(&bp,DEMOD_TYPE,FM_DEMOD);
  encode_string(&bp,PRESET,"iq",2);
  encode_float(&bp,KAISER_BETA,11.0f);
  encode_float(&bp,LOW_EDGE,-6250.0f);
  encode_float(&bp,HIGH_EDGE,6250.0f);
  encode_int32(&bp,OUTPUT_SAMPRATE,24000);
  encode_float(&bp,BASEBAND_POWER,-42.5f);
  encode_int32(&bp,OUTPUT_CHANNELS,2);

  encode_bool(&bp,PLL_ENABLE,true);
  encode_float(&bp,FREQ_OFFSET,-37.5f);
  encode_bool(&bp,PLL_LOCK,true);
  encode_bool(&bp,PLL_SQUARE,true);
  encode_float(&bp,PLL_PHASE,1.25f);
  encode_float(&bp,PLL_BW,100.0f);
  encode_int64(&bp,PLL_WRAPS,(uint64_t)-17LL);
  encode_float(&bp,PLL_SNR,18.5f);
  encode_bool(&bp,ENVELOPE,true);
  encode_double(&bp,SHIFT_FREQUENCY,750.0);
  encode_bool(&bp,AGC_ENABLE,true);
  encode_float(&bp,AGC_HANGTIME,1.1f);
  encode_float(&bp,AGC_THRESHOLD,-15.0f);
  encode_float(&bp,AGC_RECOVERY_RATE,20.0f);
  encode_bool(&bp,INDEPENDENT_SIDEBAND,true);
  encode_float(&bp,GAIN,30.0f);

  encode_float(&bp,PL_TONE,123.0f);
  encode_float(&bp,PL_DEVIATION,612.5f);
  encode_int(&bp,DCS_CODE,23);
  encode_bool(&bp,DCS_INVERTED,true);
  encode_bool(&bp,THRESH_EXTEND,true);
  encode_float(&bp,PEAK_DEVIATION,2875.0f);
  encode_float(&bp,DEEMPH_TC,530.5e-6f);
  encode_float(&bp,DEEMPH_GAIN,4.0f);
  encode_float(&bp,FM_SNR,22.5f);

  encode_int(&bp,WINDOW_TYPE,2);
  encode_float(&bp,RESOLUTION_BW,1000.0f);
  encode_int(&bp,BIN_COUNT,640);
  encode_float(&bp,CROSSOVER,200.0f);
  encode_float(&bp,SPECTRUM_SHAPE,7.0f);
  encode_int(&bp,SPECTRUM_FFT_N,16384);
  encode_float(&bp,NOISE_BW,1.75f);
  encode_int(&bp,SPECTRUM_AVG,10);
  encode_float(&bp,SPECTRUM_OVERLAP,0.5f);
  encode_float(&bp,SPECTRUM_BASE,-120.5f);
  encode_float(&bp,SPECTRUM_STEP,0.5f);
  {
    uint8_t bins[300]; // long enough to need the two-byte length form
    for(int i = 0; i < 300; i++)
      bins[i] = (uint8_t)i;
    encode_string(&bp,BIN_BYTE_DATA,bins,sizeof bins);
  }
  encode_bool(&bp,SNR_SQUELCH,true);
  encode_float(&bp,SQUELCH_OPEN,8.0f);
  encode_float(&bp,SQUELCH_CLOSE,7.0f);
  encode_int32(&bp,RTP_TIMESNAP,0xfedcba98);
  encode_int64(&bp,OUTPUT_DATA_PACKETS,987654321);
  encode_int(&bp,FILTER2,4);
  encode_int(&bp,FILTER2_BLOCKSIZE,1920);
  encode_int(&bp,FILTER2_FIR_LENGTH,481);
  encode_float(&bp,FILTER2_KAISER_BETA,9.5f);
  encode_float(&bp,OUTPUT_LEVEL,-18.25f);
  encode_int64(&bp,OUTPUT_SAMPLES,24000000000LL);
  encode_int(&bp,OPUS_BIT_RATE,32000);
  encode_int(&bp,OPUS_BANDWIDTH,1103);
  encode_int(&bp,OPUS_APPLICATION,2049);
  encode_int(&bp,OPUS_FEC,5);
  encode_bool(&bp,OPUS_DTX,true);
  encode_float(&bp,HEADROOM,-15.0f);
  encode_double(&bp,SWEEP_RATE,-25733.913);
  encode_double(&bp,SWEEP_DURATION,0.9);
  encode_double(&bp,SWEEP_PERIOD,1.0);
  encode_double(&bp,SWEEP_START,0.05);
  encode_int64(&bp,SWEEP_EPOCH_SAMPLE,(uint64_t)-162000LL);
  encode_double(&bp,SWEEP_EPOCH_FRAC,0.375);
  encode_socket(&bp,OUTPUT_DATA_SOURCE_SOCKET,&Source_sock);
  encode_socket(&bp,OUTPUT_DATA_DEST_SOCKET,&Dest_sock);
  encode_int32(&bp,OUTPUT_TTL,1);
  encode_byte(&bp,RTP_PT,116);
  encode_int32(&bp,STATUS_INTERVAL,25);
  encode_int(&bp,OUTPUT_ENCODING,F32LE);
  encode_int(&bp,MAXDELAY,2);
  encode_int64(&bp,OUTPUT_METADATA_PACKETS,31337);
  encode_float(&bp,TP1,1.5f);
  encode_float(&bp,TP2,-2.5f);
  encode_int64(&bp,SETOPTS,0x8000000000000001ULL);
  encode_int64(&bp,OUTPUT_ERRORS,6);
  encode_eol(&bp);
  return (int)(bp - packet);
}
// The tags full_packet() holds
static enum status_type const Sent[] = {
  OUTPUT_SSRC,DESCRIPTION,GPS_TIME,INPUT_SAMPRATE,FE_ISREAL,CALIBRATE,RF_GAIN,FIRST_LO_FREQUENCY,RF_ATTEN,
  RF_LEVEL_CAL,RF_AGC,LNA_GAIN,MIXER_GAIN,IF_GAIN,IQ_IMBALANCE,IQ_PHASE,FE_LOW_EDGE,FE_HIGH_EDGE,AD_BITS_PER_SAMPLE,
  FILTER_BLOCKSIZE,FILTER_FIR_LENGTH,IF_POWER,AD_OVER,SAMPLES_SINCE_OVER,STATUS_DEST_SOCKET,COMMAND_TAG,CMD_CNT,
  LIFETIME,INPUT_SAMPLES,RADIO_FREQUENCY,SECOND_LO_FREQUENCY,FILTER_DROPS,NOISE_DENSITY,DEMOD_TYPE,PRESET,KAISER_BETA,
  LOW_EDGE,HIGH_EDGE,OUTPUT_SAMPRATE,BASEBAND_POWER,OUTPUT_CHANNELS,PLL_ENABLE,FREQ_OFFSET,PLL_LOCK,PLL_SQUARE,
  PLL_PHASE,PLL_BW,PLL_WRAPS,PLL_SNR,ENVELOPE,SHIFT_FREQUENCY,AGC_ENABLE,AGC_HANGTIME,AGC_THRESHOLD,AGC_RECOVERY_RATE,
  INDEPENDENT_SIDEBAND,GAIN,PL_TONE,PL_DEVIATION,DCS_CODE,DCS_INVERTED,THRESH_EXTEND,PEAK_DEVIATION,DEEMPH_TC,
  DEEMPH_GAIN,FM_SNR,WINDOW_TYPE,RESOLUTION_BW,BIN_COUNT,CROSSOVER,SPECTRUM_SHAPE,SPECTRUM_FFT_N,NOISE_BW,SPECTRUM_AVG,
  SPECTRUM_OVERLAP,SPECTRUM_BASE,SPECTRUM_STEP,BIN_BYTE_DATA,SNR_SQUELCH,SQUELCH_OPEN,SQUELCH_CLOSE,RTP_TIMESNAP,
  OUTPUT_DATA_PACKETS,FILTER2,FILTER2_BLOCKSIZE,FILTER2_FIR_LENGTH,FILTER2_KAISER_BETA,OUTPUT_LEVEL,OUTPUT_SAMPLES,
  OPUS_BIT_RATE,OPUS_BANDWIDTH,OPUS_APPLICATION,OPUS_FEC,OPUS_DTX,HEADROOM,SWEEP_RATE,SWEEP_DURATION,SWEEP_PERIOD,
  SWEEP_START,SWEEP_EPOCH_SAMPLE,SWEEP_EPOCH_FRAC,OUTPUT_DATA_SOURCE_SOCKET,OUTPUT_DATA_DEST_SOCKET,OUTPUT_TTL,RTP_PT,
  STATUS_INTERVAL,OUTPUT_ENCODING,MAXDELAY,OUTPUT_METADATA_PACKETS,TP1,TP2,SETOPTS,OUTPUT_ERRORS,
};
#define NSENT ((int)(sizeof Sent / sizeof Sent[0]))

static bool sent(int type){
  for(int i = 0; i < NSENT; i++)
    if((int)Sent[i] == type)
      return true;
  return false;
}
static int count_present(struct client_status const *s){
  int n = 0;
  for(int t = 0; t < 256; t++)
    n += client_status_has(s,(enum status_type)t);
  return n;
}

// Every member gets the value sent, and exactly the tags sent are marked
static void decodes_every_tag(void){
  uint8_t packet[4096];
  int const len = full_packet(packet);
  struct client_status s;
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,packet,len) == 0);
  for(int t = 0; t < 256; t++)
    assert(client_status_has(&s,(enum status_type)t) == sent(t));

  assert(strcmp(s.description,"test front end") == 0);
  assert(memcmp(&s.status_dest_socket,&Status_sock,sizeof Status_sock) == 0);
  assert(s.gps_time == 1450000000123456789LL);
  assert(s.input_samprate == 64800000);
  assert(s.fe_isreal);
  assert(s.ad_bits_per_sample == 12);
  assert(s.calibrate == -1.5e-6);
  assert(s.first_lo_frequency == 455.125e6);
  assert(s.fe_low_edge == -2.4e6f && s.fe_high_edge == 2.4e6f);
  assert(s.rf_gain == 21.5f && s.rf_atten == 3.0f && s.rf_level_cal == -12.25f && s.rf_agc);
  assert(s.lna_gain == 14 && s.mixer_gain == 12 && s.if_gain == 9);
  assert(s.iq_imbalance == 0.125f && s.iq_phase == -0.01f);
  assert(s.if_power == -31.5f);
  assert(s.ad_over == 77 && s.samples_since_over == 5000000000ULL);
  assert(s.filter_blocksize == 1296000 && s.filter_fir_length == 324001);

  assert(s.output_ssrc == 446000);
  assert(s.command_tag == 0xdeadbeef);
  assert(s.cmd_cnt == 4242);
  assert(s.lifetime == 250);
  assert(s.input_samples == 123456789012LL);
  assert(s.radio_frequency == 460.0125e6 && s.second_lo_frequency == -4.8875e6 && s.shift_frequency == 750.0);
  assert(s.demod_type == FM_DEMOD);
  assert(strcmp(s.preset,"iq") == 0);
  assert(s.low_edge == -6250.0f && s.high_edge == 6250.0f && s.kaiser_beta == 11.0f);
  assert(s.filter2 == 4 && s.filter2_blocksize == 1920 && s.filter2_fir_length == 481 && s.filter2_kaiser_beta == 9.5f);
  assert(s.filter_drops == 3);
  assert(s.baseband_power == -42.5f && s.noise_density == -151.5f && s.output_level == -18.25f);
  assert(s.freq_offset == -37.5f);

  assert(memcmp(&s.output_data_source_socket,&Source_sock,sizeof Source_sock) == 0);
  assert(memcmp(&s.output_data_dest_socket,&Dest_sock,sizeof Dest_sock) == 0);
  assert(s.output_ttl == 1 && s.output_samprate == 24000 && s.output_channels == 2);
  assert(s.output_encoding == F32LE && s.rtp_pt == 116 && s.rtp_timesnap == 0xfedcba98);
  assert(s.output_data_packets == 987654321 && s.output_metadata_packets == 31337);
  assert(s.output_samples == 24000000000ULL && s.output_errors == 6);
  assert(s.maxdelay == 2 && s.status_interval == 25);
  assert(s.setopts == 0x8000000000000001ULL);
  assert(s.opus_bit_rate == 32000 && s.opus_bandwidth == 1103 && s.opus_application == 2049 && s.opus_fec == 5 && s.opus_dtx);

  assert(s.gain == 30.0f && s.headroom == -15.0f);
  assert(s.agc_enable && s.agc_hangtime == 1.1f && s.agc_threshold == -15.0f && s.agc_recovery_rate == 20.0f);
  assert(s.snr_squelch && s.squelch_open == 8.0f && s.squelch_close == 7.0f);

  assert(s.independent_sideband && s.envelope && s.pll_enable && s.pll_lock && s.pll_square);
  assert(s.pll_phase == 1.25f && s.pll_bw == 100.0f && s.pll_wraps == -17 && s.pll_snr == 18.5f);

  assert(s.fm_snr == 22.5f && s.peak_deviation == 2875.0f && s.thresh_extend);
  assert(s.deemph_tc == 530.5e-6f && s.deemph_gain == 4.0f);
  assert(s.pl_tone == 123.0f && s.pl_deviation == 612.5f && s.dcs_code == 23 && s.dcs_inverted);

  assert(s.sweep_rate == -25733.913 && s.sweep_duration == 0.9 && s.sweep_period == 1.0 && s.sweep_start == 0.05);
  assert(s.sweep_epoch_sample == -162000 && s.sweep_epoch_frac == 0.375);

  assert(s.window_type == 2 && s.resolution_bw == 1000.0f && s.bin_count == 640 && s.crossover == 200.0f);
  assert(s.spectrum_shape == 7.0f && s.spectrum_fft_n == 16384 && s.noise_bw == 1.75f && s.spectrum_avg == 10);
  assert(s.spectrum_overlap == 0.5f && s.spectrum_base == -120.5f && s.spectrum_step == 0.5f);
  assert(s.tp1 == 1.5f && s.tp2 == -2.5f);
}

// The same packet through decode_radio_status(): the two agree on every tag both decode, once the
// units decode_radio_status() converts are converted the same way
static void agrees_with_decode_radio_status(void){
  uint8_t packet[4096];
  int const len = full_packet(packet);
  struct client_status s;
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,packet,len) == 0);
  struct frontend *fe = calloc(1,sizeof *fe);
  chan_t *ch = calloc(1,sizeof *ch);
  assert(fe != NULL && ch != NULL);
  assert(decode_radio_status(fe,ch,packet,len) == 0);

  assert(strcmp(fe->description,s.description) == 0);
  assert(memcmp(&fe->metadata_dest_socket,&s.status_dest_socket,sizeof Status_sock) == 0);
  assert(ch->clocktime == s.gps_time);
  assert(fe->samprate == s.input_samprate);
  assert(fe->isreal == s.fe_isreal);
  assert(fe->bitspersample == s.ad_bits_per_sample);
  assert(fe->calibrate == s.calibrate);
  assert(fe->frequency == s.first_lo_frequency);
  assert(fe->min_IF == s.fe_low_edge && fe->max_IF == s.fe_high_edge);
  assert(fe->rf_gain == s.rf_gain && fe->rf_atten == s.rf_atten && fe->rf_level_cal == s.rf_level_cal);
  assert(fe->rf_agc == s.rf_agc);
  assert(fe->lna_gain == s.lna_gain && fe->mixer_gain == s.mixer_gain && fe->if_gain == s.if_gain);
  assert(fe->gain_error == s.iq_imbalance && fe->phase_error == s.iq_phase);
  assert(fe->if_power == dB2power(s.if_power));
  assert(fe->overranges == s.ad_over && fe->samp_since_over == s.samples_since_over);
  assert(fe->L == s.filter_blocksize && fe->M == s.filter_fir_length);
  assert(fe->samples == (uint64_t)s.input_samples);

  assert(ch->output.rtp.ssrc == s.output_ssrc);
  assert(ch->status.tag == s.command_tag);
  assert(ch->status.packets_in == s.cmd_cnt);
  assert(ch->lifetime == s.lifetime);
  assert(ch->tune.freq == s.radio_frequency && ch->tune.second_LO == s.second_lo_frequency);
  assert(ch->tune.shift == s.shift_frequency);
  assert(ch->demod_type == s.demod_type);
  assert(ch->filter.min_IF == s.low_edge && ch->filter.max_IF == s.high_edge);
  assert(ch->filter.kaiser_beta == s.kaiser_beta);
  assert(ch->filter2.blocking == s.filter2);
  assert(ch->filter2.in.ilen == s.filter2_blocksize && ch->filter2.in.impulse_length == s.filter2_fir_length);
  assert(ch->filter2.kaiser_beta == s.filter2_kaiser_beta);
  assert((int)ch->filter.out.block_drops == s.filter_drops);
  assert(ch->sig.bb_power == dB2power(s.baseband_power));
  assert(ch->sig.n0 == dB2power(s.noise_density));
  assert(ch->output.power == dB2power(s.output_level));
  assert(ch->sig.foffset == s.freq_offset);

  assert(memcmp(&ch->output.source_socket,&s.output_data_source_socket,sizeof Source_sock) == 0);
  assert(memcmp(&ch->output.dest_socket,&s.output_data_dest_socket,sizeof Dest_sock) == 0);
  assert(ch->output.ttl == s.output_ttl);
  assert((int)ch->output.samprate == s.output_samprate);
  assert((int)ch->output.channels == s.output_channels);
  assert((int)ch->output.encoding == s.output_encoding);
  assert(ch->output.rtp.type == s.rtp_pt);
  assert(ch->output.time_snap == s.rtp_timesnap);
  assert(ch->output.rtp.packets == s.output_data_packets);
  assert(ch->status.packets_out == s.output_metadata_packets);
  assert(ch->output.samples == s.output_samples && ch->output.errors == s.output_errors);
  assert(ch->output.maxdelay == s.maxdelay);
  assert(ch->status.output_interval == s.status_interval);
  assert(ch->options == s.setopts);
  assert(ch->opus.bitrate == s.opus_bit_rate && ch->opus.bandwidth == s.opus_bandwidth);
  assert(ch->opus.application == s.opus_application && ch->opus.fec == s.opus_fec && ch->opus.dtx == s.opus_dtx);

  assert(ch->output.gain == dB2voltage(s.gain));
  assert(ch->output.headroom == dB2voltage(s.headroom));
  assert(ch->linear.agc == s.agc_enable);
  assert(ch->linear.hangtime == s.agc_hangtime);
  assert(ch->linear.threshold == dB2voltage(s.agc_threshold));
  assert(ch->linear.recovery_rate == dB2voltage(s.agc_recovery_rate));
  assert(ch->squelch.snr_enable == s.snr_squelch);
  assert(ch->squelch.open == dB2power(s.squelch_open) && ch->squelch.close == dB2power(s.squelch_close));

  assert(ch->filter2.out.isb == s.independent_sideband);
  assert(ch->linear.env == s.envelope);
  assert(ch->pll.enable == s.pll_enable && ch->pll.lock == s.pll_lock && ch->pll.square == s.pll_square);
  assert(ch->pll.cphase == s.pll_phase && ch->pll.loop_bw == s.pll_bw && ch->pll.rotations == s.pll_wraps);
  assert(ch->pll.snr == dB2power(s.pll_snr));

  assert(ch->fm.snr == dB2power(s.fm_snr));
  assert(ch->fm.pdeviation == s.peak_deviation);
  assert(ch->fm.threshold == s.thresh_extend);
  assert(ch->fm.gain == s.deemph_gain);
  assert(ch->fm.rate == 1e6f * s.deemph_tc);
  assert(ch->fm.tone_freq == s.pl_tone && ch->fm.tone_deviation == s.pl_deviation);
  assert(ch->fm.dcs_code == s.dcs_code && ch->fm.dcs_inverted == s.dcs_inverted);

  struct sweep_params const sp = chan_sweep(ch);
  assert(sp.rate == s.sweep_rate && sp.duration == s.sweep_duration && sp.period == s.sweep_period && sp.start == s.sweep_start);
  assert(ch->sweep.on && ch->sweep.epoch_sample == s.sweep_epoch_sample && ch->sweep.epoch_frac == s.sweep_epoch_frac);

  assert((int)ch->spectrum.window_type == s.window_type && ch->spectrum.rbw == s.resolution_bw);
  assert(ch->spectrum.bin_count == s.bin_count && ch->spectrum.crossover == s.crossover);
  assert(ch->spectrum.shape == s.spectrum_shape && ch->spectrum.fft_n == s.spectrum_fft_n);
  assert(ch->spectrum.noise_bw == s.noise_bw && ch->spectrum.fft_avg == s.spectrum_avg);
  assert(ch->spectrum.overlap == s.spectrum_overlap);
  assert(ch->spectrum.base == s.spectrum_base && ch->spectrum.step == s.spectrum_step);
  assert(ch->tp1 == s.tp1 && ch->tp2 == s.tp2);
  free(fe);
  free(ch);
}

// A tag the packet lacks leaves its member alone and unmarked
static void leaves_absent_members_alone(void){
  uint8_t packet[64];
  uint8_t *bp = packet;
  encode_int32(&bp,OUTPUT_SSRC,7);
  encode_eol(&bp);
  struct client_status s;
  memset(&s,0,sizeof s);
  s.radio_frequency = 146.52e6;
  s.output_samprate = 12000;
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(count_present(&s) == 1 && client_status_has(&s,OUTPUT_SSRC));
  assert(s.output_ssrc == 7 && s.radio_frequency == 146.52e6 && s.output_samprate == 12000);
}

// Decoding again into the same structure keeps the latest of each tag
static void keeps_latest_across_packets(void){
  uint8_t packet[64];
  struct client_status s;
  memset(&s,0,sizeof s);
  uint8_t *bp = packet;
  encode_int32(&bp,OUTPUT_SSRC,7);
  encode_double(&bp,RADIO_FREQUENCY,146.52e6);
  encode_int32(&bp,OUTPUT_SAMPRATE,12000);
  encode_eol(&bp);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  bp = packet;
  encode_int32(&bp,OUTPUT_SSRC,7);
  encode_double(&bp,RADIO_FREQUENCY,146.58e6);
  encode_eol(&bp);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(count_present(&s) == 3);
  assert(s.radio_frequency == 146.58e6 && s.output_samprate == 12000);
}

// Zero travels as a value of no length, and is still present
static void zero_is_present(void){
  uint8_t packet[64];
  uint8_t *bp = packet;
  encode_int32(&bp,LIFETIME,0);
  encode_double(&bp,SHIFT_FREQUENCY,0);
  encode_bool(&bp,AGC_ENABLE,false);
  encode_eol(&bp);
  assert(bp - packet == 7); // three tags with no value, and the EOL
  struct client_status s;
  memset(&s,0xff,sizeof s);
  memset(s.present,0,sizeof s.present);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(count_present(&s) == 3);
  assert(s.lifetime == 0 && s.shift_frequency == 0 && !s.agc_enable);
}

// Signed members come back signed
static void negatives(void){
  uint8_t packet[64];
  uint8_t *bp = packet;
  encode_int32(&bp,LNA_GAIN,(uint32_t)-3);
  encode_int64(&bp,GPS_TIME,(uint64_t)-5LL);
  encode_eol(&bp);
  struct client_status s;
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(s.lna_gain == -3 && s.gps_time == -5);
}

// A tag this decoder does not know, and one that is only a command, are skipped: what follows still decodes
static void skips_unknown_tags(void){
  uint8_t packet[64];
  uint8_t *bp = packet;
  encode_int32(&bp,OUTPUT_SSRC,7);
  *bp++ = 250; *bp++ = 3; *bp++ = 1; *bp++ = 2; *bp++ = 3; // no such tag
  encode_int64(&bp,CLEAROPTS,1);
  encode_int32(&bp,OUTPUT_SAMPRATE,12000);
  encode_eol(&bp);
  struct client_status s;
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(count_present(&s) == 2);
  assert(!client_status_has(&s,(enum status_type)250) && !client_status_has(&s,CLEAROPTS));
  assert(s.output_ssrc == 7 && s.output_samprate == 12000);
}

// Nothing after the EOL is read
static void stops_at_eol(void){
  uint8_t packet[64];
  uint8_t *bp = packet;
  encode_int32(&bp,OUTPUT_SSRC,7);
  encode_eol(&bp);
  encode_int32(&bp,OUTPUT_SAMPRATE,12000);
  struct client_status s;
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(count_present(&s) == 1);
}

// A string longer than its member is cut to fit and terminated; a string shorter than the last one leaves no tail
static void cuts_long_strings(void){
  uint8_t packet[512];
  char text[300];
  memset(text,'x',sizeof text);
  uint8_t *bp = packet;
  encode_string(&bp,DESCRIPTION,text,sizeof text);
  encode_string(&bp,PRESET,text,100);
  encode_int32(&bp,OUTPUT_SSRC,7);
  encode_eol(&bp);
  struct client_status s;
  memset(&s,0xff,sizeof s);
  memset(s.present,0,sizeof s.present);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(strlen(s.description) == sizeof s.description - 1);
  assert(strlen(s.preset) == sizeof s.preset - 1);
  assert(s.output_ssrc == 7);
  bp = packet;
  encode_string(&bp,DESCRIPTION,"short",5);
  encode_eol(&bp);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(strcmp(s.description,"short") == 0);
}

// A socket of a length that is neither IPv4 nor IPv6 is not marked
static void rejects_odd_socket(void){
  uint8_t packet[64];
  uint8_t *bp = packet;
  *bp++ = OUTPUT_DATA_DEST_SOCKET; *bp++ = 5; memset(bp,1,5); bp += 5;
  encode_int32(&bp,OUTPUT_SSRC,7);
  encode_eol(&bp);
  struct client_status s;
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(count_present(&s) == 1 && client_status_has(&s,OUTPUT_SSRC));
  assert(s.output_data_dest_socket.ss_family == 0);
}

// The epoch pair is marked only while a sweep is in force: a later packet with the rate and no epoch clears it
static void sweep_rate_clears_epoch(void){
  uint8_t packet[128];
  uint8_t *bp = packet;
  encode_double(&bp,SWEEP_RATE,1000.0);
  encode_int64(&bp,SWEEP_EPOCH_SAMPLE,48000);
  encode_double(&bp,SWEEP_EPOCH_FRAC,0.5);
  encode_eol(&bp);
  struct client_status s;
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(client_status_has(&s,SWEEP_EPOCH_SAMPLE) && client_status_has(&s,SWEEP_EPOCH_FRAC));
  bp = packet;
  encode_double(&bp,SWEEP_RATE,0);
  encode_eol(&bp);
  assert(decode_client_status(&s,packet,(int)(bp - packet)) == 0);
  assert(client_status_has(&s,SWEEP_RATE) && s.sweep_rate == 0);
  assert(!client_status_has(&s,SWEEP_EPOCH_SAMPLE) && !client_status_has(&s,SWEEP_EPOCH_FRAC));
}

// A packet cut short anywhere is decoded up to the last whole tag and never read past its end
// Each prefix is copied to a block of exactly its size, so an address sanitizer build sees any overrun
static void survives_truncation(void){
  uint8_t packet[4096];
  int const len = full_packet(packet);
  struct client_status whole;
  memset(&whole,0,sizeof whole);
  assert(decode_client_status(&whole,packet,len) == 0);
  int most = 0;
  for(int n = 1; n <= len; n++){
    uint8_t * const cut = malloc((size_t)n);
    assert(cut != NULL);
    memcpy(cut,packet,(size_t)n);
    struct client_status s;
    memset(&s,0,sizeof s);
    assert(decode_client_status(&s,cut,n) == 0);
    free(cut);
    int const got = count_present(&s);
    assert(got >= most && got <= NSENT); // never fewer tags from a longer prefix
    most = got;
    for(int t = 0; t < 256; t++) // and never one the whole packet lacks
      assert(!client_status_has(&s,(enum status_type)t) || client_status_has(&whole,(enum status_type)t));
  }
  assert(most == NSENT);
}

// Lengths that cannot be right stop the decoding
static void stops_at_bad_length(void){
  struct client_status s;
  uint8_t const five_length_bytes[] = { OUTPUT_SSRC,1,7, DESCRIPTION,0x85,0,0,0,0,1,'x', OUTPUT_SAMPRATE,1,9, EOL };
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,five_length_bytes,sizeof five_length_bytes) == 0);
  assert(count_present(&s) == 1 && s.output_ssrc == 7);

  uint8_t const past_the_end[] = { OUTPUT_SSRC,1,7, DESCRIPTION,0x84,0xff,0xff,0xff,0xff,'x', EOL };
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,past_the_end,sizeof past_the_end) == 0);
  assert(count_present(&s) == 1 && s.output_ssrc == 7);

  uint8_t const length_cut_off[] = { OUTPUT_SSRC,1,7, DESCRIPTION,0x82,0 };
  memset(&s,0,sizeof s);
  assert(decode_client_status(&s,length_cut_off,sizeof length_cut_off) == 0);
  assert(count_present(&s) == 1);
}

static void bad_arguments(void){
  struct client_status s;
  memset(&s,0,sizeof s);
  uint8_t const packet[] = { OUTPUT_SSRC,1,7, EOL };
  assert(decode_client_status(NULL,packet,sizeof packet) == -1);
  assert(decode_client_status(&s,NULL,4) == -1);
  assert(decode_client_status(&s,packet,0) == 0 && count_present(&s) == 0);
  assert(decode_client_status(&s,packet,-1) == 0 && count_present(&s) == 0);
  assert(!client_status_has(&s,(enum status_type)-1) && !client_status_has(&s,(enum status_type)256));
}

int main(void){
  memset(&Dest_sock.sin6_addr,0,sizeof Dest_sock.sin6_addr);
  Dest_sock.sin6_addr.s6_addr[0] = 0xff;
  Dest_sock.sin6_addr.s6_addr[1] = 0x05;
  Dest_sock.sin6_addr.s6_addr[15] = 0x42;
#ifdef SIN6_LEN // BSD-derived systems; decode_socket() sets the length there
  Status_sock.sin_len = sizeof Status_sock;
  Source_sock.sin_len = sizeof Source_sock;
  Dest_sock.sin6_len = sizeof Dest_sock;
#endif
  decodes_every_tag();
  agrees_with_decode_radio_status();
  leaves_absent_members_alone();
  keeps_latest_across_packets();
  zero_is_present();
  negatives();
  skips_unknown_tags();
  stops_at_eol();
  cuts_long_strings();
  rejects_odd_socket();
  sweep_rate_clears_epoch();
  survives_truncation();
  stops_at_bad_length();
  bad_arguments();
  printf("client_status_test: %d tags, all tests pass\n",NSENT);
  return 0;
}
