// decode_client_status: decode a status packet from radiod into a plain structure, for client programs
// Unlike decode_radio_status() (decode_status.c) it shares no structure with radiod and converts no units
// Copyright 2026, Matthew Kaufman, KA6SQG

#include <stddef.h>
#include <string.h>
#include "status.h"
#include "client_status.h"

static inline void mark(struct client_status *s,unsigned type){
  s->present[type / 64] |= (uint64_t)1 << (type % 64);
}
static inline void unmark(struct client_status *s,unsigned type){
  s->present[type / 64] &= ~((uint64_t)1 << (type % 64));
}
// A string as radiod sends it: no terminating null, any length. Cut to fit
static void copy_string(char *dst,size_t size,uint8_t const *cp,size_t len){
  if(len > size - 1)
    len = size - 1;
  memcpy(dst,cp,len);
  dst[len] = '\0';
}

int decode_client_status(struct client_status *s,uint8_t const *buffer,int length){
  if(s == NULL || buffer == NULL)
    return -1;
  if(length <= 0)
    return 0;
  uint8_t const *cp = buffer;
  uint8_t const * const end = buffer + length;

  while(end - cp >= 2){ // type and length
    unsigned const type = *cp++;
    if(type == EOL)
      break;
    size_t optlen = *cp++;
    if(optlen & 0x80){
      // 128 bytes or more: the low 7 bits give the number of bytes that hold the length
      size_t length_of_length = optlen & 0x7f;
      if(length_of_length > sizeof(uint32_t) || length_of_length > (size_t)(end - cp))
	break;
      optlen = 0;
      while(length_of_length-- > 0)
	optlen = (optlen << 8) | *cp++;
    }
    if(optlen > (size_t)(end - cp))
      break; // value would run past the end of the packet
    int const len = (int)optlen;
    bool known = true;

    switch(type){
      // Front end
    case DESCRIPTION:
      copy_string(s->description,sizeof s->description,cp,optlen);
      break;
    case STATUS_DEST_SOCKET:
      known = decode_socket(&s->status_dest_socket,cp,len) != NULL;
      break;
    case GPS_TIME:
      s->gps_time = (int64_t)decode_int64(cp,len);
      break;
    case INPUT_SAMPRATE:
      s->input_samprate = decode_int(cp,len);
      break;
    case FE_ISREAL:
      s->fe_isreal = decode_bool(cp,len);
      break;
    case AD_BITS_PER_SAMPLE:
      s->ad_bits_per_sample = decode_int(cp,len);
      break;
    case CALIBRATE:
      s->calibrate = decode_double(cp,len);
      break;
    case FIRST_LO_FREQUENCY:
      s->first_lo_frequency = decode_double(cp,len);
      break;
    case FE_LOW_EDGE:
      s->fe_low_edge = decode_float(cp,len);
      break;
    case FE_HIGH_EDGE:
      s->fe_high_edge = decode_float(cp,len);
      break;
    case RF_GAIN:
      s->rf_gain = decode_float(cp,len);
      break;
    case RF_ATTEN:
      s->rf_atten = decode_float(cp,len);
      break;
    case RF_LEVEL_CAL:
      s->rf_level_cal = decode_float(cp,len);
      break;
    case RF_AGC:
      s->rf_agc = decode_bool(cp,len);
      break;
    case LNA_GAIN:
      s->lna_gain = decode_int(cp,len);
      break;
    case MIXER_GAIN:
      s->mixer_gain = decode_int(cp,len);
      break;
    case IF_GAIN:
      s->if_gain = decode_int(cp,len);
      break;
    case IQ_IMBALANCE:
      s->iq_imbalance = decode_float(cp,len);
      break;
    case IQ_PHASE:
      s->iq_phase = decode_float(cp,len);
      break;
    case IF_POWER:
      s->if_power = decode_float(cp,len);
      break;
    case AD_OVER:
      s->ad_over = decode_int64(cp,len);
      break;
    case SAMPLES_SINCE_OVER:
      s->samples_since_over = decode_int64(cp,len);
      break;
    case FILTER_BLOCKSIZE:
      s->filter_blocksize = decode_int(cp,len);
      break;
    case FILTER_FIR_LENGTH:
      s->filter_fir_length = decode_int(cp,len);
      break;

      // Channel
    case OUTPUT_SSRC:
      s->output_ssrc = decode_int32(cp,len);
      break;
    case COMMAND_TAG:
      s->command_tag = decode_int32(cp,len);
      break;
    case CMD_CNT:
      s->cmd_cnt = decode_int64(cp,len);
      break;
    case LIFETIME:
      s->lifetime = decode_int(cp,len);
      break;
    case INPUT_SAMPLES:
      s->input_samples = (int64_t)decode_int64(cp,len);
      break;
    case RADIO_FREQUENCY:
      s->radio_frequency = decode_double(cp,len);
      break;
    case SECOND_LO_FREQUENCY:
      s->second_lo_frequency = decode_double(cp,len);
      break;
    case SHIFT_FREQUENCY:
      s->shift_frequency = decode_double(cp,len);
      break;
    case DEMOD_TYPE:
      s->demod_type = (enum demod_type)decode_int(cp,len);
      break;
    case PRESET:
      copy_string(s->preset,sizeof s->preset,cp,optlen);
      break;
    case LOW_EDGE:
      s->low_edge = decode_float(cp,len);
      break;
    case HIGH_EDGE:
      s->high_edge = decode_float(cp,len);
      break;
    case KAISER_BETA:
      s->kaiser_beta = decode_float(cp,len);
      break;
    case FILTER2:
      s->filter2 = decode_int(cp,len);
      break;
    case FILTER2_BLOCKSIZE:
      s->filter2_blocksize = decode_int(cp,len);
      break;
    case FILTER2_FIR_LENGTH:
      s->filter2_fir_length = decode_int(cp,len);
      break;
    case FILTER2_KAISER_BETA:
      s->filter2_kaiser_beta = decode_float(cp,len);
      break;
    case FILTER_DROPS:
      s->filter_drops = decode_int(cp,len);
      break;
    case BASEBAND_POWER:
      s->baseband_power = decode_float(cp,len);
      break;
    case NOISE_DENSITY:
      s->noise_density = decode_float(cp,len);
      break;
    case OUTPUT_LEVEL:
      s->output_level = decode_float(cp,len);
      break;
    case FREQ_OFFSET:
      s->freq_offset = decode_float(cp,len);
      break;

      // Output stream
    case OUTPUT_DATA_SOURCE_SOCKET:
      known = decode_socket(&s->output_data_source_socket,cp,len) != NULL;
      break;
    case OUTPUT_DATA_DEST_SOCKET:
      known = decode_socket(&s->output_data_dest_socket,cp,len) != NULL;
      break;
    case OUTPUT_TTL:
      s->output_ttl = decode_int(cp,len);
      break;
    case OUTPUT_SAMPRATE:
      s->output_samprate = decode_int(cp,len);
      break;
    case OUTPUT_CHANNELS:
      s->output_channels = decode_int(cp,len);
      break;
    case OUTPUT_ENCODING:
      s->output_encoding = decode_int(cp,len);
      break;
    case RTP_PT:
      s->rtp_pt = decode_int(cp,len);
      break;
    case RTP_TIMESNAP:
      s->rtp_timesnap = decode_int32(cp,len);
      break;
    case OUTPUT_DATA_PACKETS:
      s->output_data_packets = decode_int64(cp,len);
      break;
    case OUTPUT_METADATA_PACKETS:
      s->output_metadata_packets = decode_int64(cp,len);
      break;
    case OUTPUT_SAMPLES:
      s->output_samples = decode_int64(cp,len);
      break;
    case OUTPUT_ERRORS:
      s->output_errors = decode_int64(cp,len);
      break;
    case MAXDELAY:
      s->maxdelay = decode_int(cp,len);
      break;
    case STATUS_INTERVAL:
      s->status_interval = decode_int(cp,len);
      break;
    case SETOPTS:
      s->setopts = decode_int64(cp,len);
      break;
    case OPUS_BIT_RATE:
      s->opus_bit_rate = decode_int(cp,len);
      break;
    case OPUS_BANDWIDTH:
      s->opus_bandwidth = decode_int(cp,len);
      break;
    case OPUS_APPLICATION:
      s->opus_application = decode_int(cp,len);
      break;
    case OPUS_FEC:
      s->opus_fec = decode_int(cp,len);
      break;
    case OPUS_DTX:
      s->opus_dtx = decode_bool(cp,len);
      break;

      // Gain and squelch
    case GAIN:
      s->gain = decode_float(cp,len);
      break;
    case HEADROOM:
      s->headroom = decode_float(cp,len);
      break;
    case AGC_ENABLE:
      s->agc_enable = decode_bool(cp,len);
      break;
    case AGC_HANGTIME:
      s->agc_hangtime = decode_float(cp,len);
      break;
    case AGC_THRESHOLD:
      s->agc_threshold = decode_float(cp,len);
      break;
    case AGC_RECOVERY_RATE:
      s->agc_recovery_rate = decode_float(cp,len);
      break;
    case SNR_SQUELCH:
      s->snr_squelch = decode_bool(cp,len);
      break;
    case SQUELCH_OPEN:
      s->squelch_open = decode_float(cp,len);
      break;
    case SQUELCH_CLOSE:
      s->squelch_close = decode_float(cp,len);
      break;

      // Linear demodulator
    case INDEPENDENT_SIDEBAND:
      s->independent_sideband = decode_bool(cp,len);
      break;
    case ENVELOPE:
      s->envelope = decode_bool(cp,len);
      break;
    case PLL_ENABLE:
      s->pll_enable = decode_bool(cp,len);
      break;
    case PLL_LOCK:
      s->pll_lock = decode_bool(cp,len);
      break;
    case PLL_SQUARE:
      s->pll_square = decode_bool(cp,len);
      break;
    case PLL_PHASE:
      s->pll_phase = decode_float(cp,len);
      break;
    case PLL_BW:
      s->pll_bw = decode_float(cp,len);
      break;
    case PLL_WRAPS:
      s->pll_wraps = (int64_t)decode_int64(cp,len);
      break;
    case PLL_SNR:
      s->pll_snr = decode_float(cp,len);
      break;

      // FM demodulators
    case FM_SNR:
      s->fm_snr = decode_float(cp,len);
      break;
    case PEAK_DEVIATION:
      s->peak_deviation = decode_float(cp,len);
      break;
    case THRESH_EXTEND:
      s->thresh_extend = decode_bool(cp,len);
      break;
    case DEEMPH_TC:
      s->deemph_tc = decode_float(cp,len);
      break;
    case DEEMPH_GAIN:
      s->deemph_gain = decode_float(cp,len);
      break;
    case PL_TONE:
      s->pl_tone = decode_float(cp,len);
      break;
    case PL_DEVIATION:
      s->pl_deviation = decode_float(cp,len);
      break;
    case DCS_CODE:
      s->dcs_code = decode_int(cp,len);
      break;
    case DCS_INVERTED:
      s->dcs_inverted = decode_bool(cp,len);
      break;

      // Sweep
    case SWEEP_RATE:
      s->sweep_rate = decode_double(cp,len);
      // radiod sends this first, and the epoch pair after it only while a sweep is in force (sweep_status.c)
      unmark(s,SWEEP_EPOCH_SAMPLE);
      unmark(s,SWEEP_EPOCH_FRAC);
      break;
    case SWEEP_DURATION:
      s->sweep_duration = decode_double(cp,len);
      break;
    case SWEEP_PERIOD:
      s->sweep_period = decode_double(cp,len);
      break;
    case SWEEP_START:
      s->sweep_start = decode_double(cp,len);
      break;
    case SWEEP_EPOCH_SAMPLE:
      s->sweep_epoch_sample = (int64_t)decode_int64(cp,len);
      break;
    case SWEEP_EPOCH_FRAC:
      s->sweep_epoch_frac = decode_double(cp,len);
      break;

      // Spectrum analysis
    case WINDOW_TYPE:
      s->window_type = decode_int(cp,len);
      break;
    case RESOLUTION_BW:
      s->resolution_bw = decode_float(cp,len);
      break;
    case BIN_COUNT:
      s->bin_count = decode_int(cp,len);
      break;
    case CROSSOVER:
      s->crossover = decode_float(cp,len);
      break;
    case SPECTRUM_SHAPE:
      s->spectrum_shape = decode_float(cp,len);
      break;
    case SPECTRUM_FFT_N:
      s->spectrum_fft_n = decode_int(cp,len);
      break;
    case NOISE_BW:
      s->noise_bw = decode_float(cp,len);
      break;
    case SPECTRUM_AVG:
      s->spectrum_avg = decode_int(cp,len);
      break;
    case SPECTRUM_OVERLAP:
      s->spectrum_overlap = decode_float(cp,len);
      break;
    case SPECTRUM_BASE:
      s->spectrum_base = decode_float(cp,len);
      break;
    case SPECTRUM_STEP:
      s->spectrum_step = decode_float(cp,len);
      break;
    case BIN_DATA:
    case BIN_BYTE_DATA:
      break; // not copied, only marked present

    case TP1:
      s->tp1 = decode_float(cp,len);
      break;
    case TP2:
      s->tp2 = decode_float(cp,len);
      break;
    default: // a tag from a newer radiod, or one that is only a command
      known = false;
      break;
    }
    if(known)
      mark(s,type);
    cp += optlen;
  }
  return 0;
}
