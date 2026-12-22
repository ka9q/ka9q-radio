// What a client program of radiod needs to read a status packet: the packet decoded into a plain structure
// Nothing here is shared with radiod's own state (struct channel and struct frontend in radio.h), so those
// can change freely. The contract is the TLV protocol in status.h: tag numbers are not reused, and a tag this
// decoder does not know is skipped. A client needs this header and status.h, not radio.h
// Copyright 2026, Matthew Kaufman, KA6SQG

#ifndef _CLIENT_STATUS_H
#define _CLIENT_STATUS_H 1
#include <stdint.h>
#include <stdbool.h>
#include <sys/socket.h>

#include "status.h"

// Raised when a member of struct client_status is renamed or removed, or changes type or units
// Adding a member does not raise it
#define KA9Q_RADIO_CLIENT_VERSION 1

// One member per status tag radiod sends, named after the tag, in the units of the wire: Hz, dB, seconds
// (not the amplitude and power ratios radiod keeps internally, which decode_radio_status() converts back to)
// A packet rarely carries every tag: which ones it does depends on the demodulator and its options, and on
// radiod's version. client_status_has() says whether a member was set
struct client_status {
  uint64_t present[4];         // one bit per tag, indexed by enum status_type; use client_status_has()

  // The front end, the same in every channel's status
  char description[128];       // DESCRIPTION: free-form text, unique per radiod instance
  struct sockaddr_storage status_dest_socket; // STATUS_DEST_SOCKET: where radiod sends status and takes commands
  int64_t gps_time;            // GPS_TIME: radiod's clock when the packet was made, ns since the GPS epoch
  int input_samprate;          // INPUT_SAMPRATE: A/D sample rate, Hz
  bool fe_isreal;              // FE_ISREAL: real sampling (otherwise complex)
  int ad_bits_per_sample;      // AD_BITS_PER_SAMPLE
  double calibrate;            // CALIBRATE: clock frequency error ratio, +1e-6 = 1 ppm high
  double first_lo_frequency;   // FIRST_LO_FREQUENCY: front end tuning, Hz
  float fe_low_edge;           // FE_LOW_EDGE: usable IF, Hz. The front end covers first_lo_frequency + these
  float fe_high_edge;          // FE_HIGH_EDGE
  float rf_gain;               // RF_GAIN: dB
  float rf_atten;              // RF_ATTEN: dB
  float rf_level_cal;          // RF_LEVEL_CAL: dB, relates dBm to dBFS
  bool rf_agc;                 // RF_AGC
  int lna_gain;                // LNA_GAIN: dB, tuners that have them
  int mixer_gain;              // MIXER_GAIN
  int if_gain;                 // IF_GAIN
  float iq_imbalance;          // IQ_IMBALANCE: dB
  float iq_phase;              // IQ_PHASE
  float if_power;              // IF_POWER: dBFS
  uint64_t ad_over;            // AD_OVER: full-scale A/D samples so far
  uint64_t samples_since_over; // SAMPLES_SINCE_OVER
  int filter_blocksize;        // FILTER_BLOCKSIZE: input samples per block (L); L / input_samprate is the block time
  int filter_fir_length;       // FILTER_FIR_LENGTH: impulse response length (M), input samples

  // The channel
  uint32_t output_ssrc;        // OUTPUT_SSRC: the channel's identifier, and the SSRC of its RTP stream
  uint32_t command_tag;        // COMMAND_TAG: tag of the last command the channel took
  uint64_t cmd_cnt;            // CMD_CNT: commands taken
  int lifetime;                // LIFETIME: blocks until the channel goes away; 0 = it stays
  int64_t input_samples;       // INPUT_SAMPLES: A/D sample index of the channel's latest block
  double radio_frequency;      // RADIO_FREQUENCY: carrier frequency, Hz
  double second_lo_frequency;  // SECOND_LO_FREQUENCY: Hz
  double shift_frequency;      // SHIFT_FREQUENCY: post-detection shift, Hz (linear)
  enum demod_type demod_type;  // DEMOD_TYPE
  char preset[32];             // PRESET: name of the last mode preset (deprecated in radiod)
  float low_edge;              // LOW_EDGE: channel filter edges, Hz
  float high_edge;             // HIGH_EDGE
  float kaiser_beta;           // KAISER_BETA
  int filter2;                 // FILTER2: second filter's blocking factor, 0 = off
  int filter2_blocksize;       // FILTER2_BLOCKSIZE
  int filter2_fir_length;      // FILTER2_FIR_LENGTH
  float filter2_kaiser_beta;   // FILTER2_KAISER_BETA
  int filter_drops;            // FILTER_DROPS: blocks the channel missed
  float baseband_power;        // BASEBAND_POWER: dB
  float noise_density;         // NOISE_DENSITY: dB/Hz
  float output_level;          // OUTPUT_LEVEL: dB
  float freq_offset;           // FREQ_OFFSET: Hz

  // Output stream
  struct sockaddr_storage output_data_source_socket; // OUTPUT_DATA_SOURCE_SOCKET
  struct sockaddr_storage output_data_dest_socket;   // OUTPUT_DATA_DEST_SOCKET
  int output_ttl;              // OUTPUT_TTL
  int output_samprate;         // OUTPUT_SAMPRATE: Hz
  int output_channels;         // OUTPUT_CHANNELS: 1 or 2
  int output_encoding;         // OUTPUT_ENCODING: enum encoding in rtp.h
  int rtp_pt;                  // RTP_PT: RTP payload type
  uint32_t rtp_timesnap;       // RTP_TIMESNAP: RTP timestamp at gps_time
  uint64_t output_data_packets;     // OUTPUT_DATA_PACKETS
  uint64_t output_metadata_packets; // OUTPUT_METADATA_PACKETS
  uint64_t output_samples;     // OUTPUT_SAMPLES
  uint64_t output_errors;      // OUTPUT_ERRORS
  int maxdelay;                // MAXDELAY: output aggregation, blocks
  int status_interval;         // STATUS_INTERVAL: status on the data group every this many blocks; 0 = never
  uint64_t setopts;            // SETOPTS: option bits
  int opus_bit_rate;           // OPUS_BIT_RATE: bit/s
  int opus_bandwidth;          // OPUS_BANDWIDTH
  int opus_application;        // OPUS_APPLICATION
  int opus_fec;                // OPUS_FEC: assumed loss, %
  bool opus_dtx;               // OPUS_DTX

  // Gain and squelch
  float gain;                  // GAIN: dB (linear)
  float headroom;              // HEADROOM: dB
  bool agc_enable;             // AGC_ENABLE (linear)
  float agc_hangtime;          // AGC_HANGTIME: s
  float agc_threshold;         // AGC_THRESHOLD: dB
  float agc_recovery_rate;     // AGC_RECOVERY_RATE: dB/s
  bool snr_squelch;            // SNR_SQUELCH
  float squelch_open;          // SQUELCH_OPEN: dB
  float squelch_close;         // SQUELCH_CLOSE: dB

  // Linear demodulator
  bool independent_sideband;   // INDEPENDENT_SIDEBAND
  bool envelope;               // ENVELOPE
  bool pll_enable;             // PLL_ENABLE
  bool pll_lock;               // PLL_LOCK
  bool pll_square;             // PLL_SQUARE
  float pll_phase;             // PLL_PHASE: radians
  float pll_bw;                // PLL_BW: Hz
  int64_t pll_wraps;           // PLL_WRAPS: whole rotations, signed
  float pll_snr;               // PLL_SNR: dB

  // FM demodulators
  float fm_snr;                // FM_SNR: dB
  float peak_deviation;        // PEAK_DEVIATION: Hz
  bool thresh_extend;          // THRESH_EXTEND
  float deemph_tc;             // DEEMPH_TC: s
  float deemph_gain;           // DEEMPH_GAIN: dB
  float pl_tone;               // PL_TONE: Hz
  float pl_deviation;          // PL_DEVIATION: Hz
  int dcs_code;                // DCS_CODE
  bool dcs_inverted;           // DCS_INVERTED

  // Sweep. The epoch pair is present only while a sweep is in force: SWEEP_RATE in a packet clears them
  double sweep_rate;           // SWEEP_RATE: Hz/s
  double sweep_duration;       // SWEEP_DURATION: s
  double sweep_period;         // SWEEP_PERIOD: s
  double sweep_start;          // SWEEP_START: s
  int64_t sweep_epoch_sample;  // SWEEP_EPOCH_SAMPLE: A/D sample index
  double sweep_epoch_frac;     // SWEEP_EPOCH_FRAC: fraction of a sample after it

  // Spectrum analysis. The bins themselves (BIN_DATA, BIN_BYTE_DATA) are not copied; their bits in present are set
  int window_type;             // WINDOW_TYPE
  float resolution_bw;         // RESOLUTION_BW: Hz
  int bin_count;               // BIN_COUNT
  float crossover;             // CROSSOVER: Hz
  float spectrum_shape;        // SPECTRUM_SHAPE
  int spectrum_fft_n;          // SPECTRUM_FFT_N
  float noise_bw;              // NOISE_BW: bins
  int spectrum_avg;            // SPECTRUM_AVG
  float spectrum_overlap;      // SPECTRUM_OVERLAP
  float spectrum_base;         // SPECTRUM_BASE: dB
  float spectrum_step;         // SPECTRUM_STEP: dB

  float tp1;                   // TP1: test points
  float tp2;                   // TP2
};

// Decode a status packet into *status. buffer and length are as for decode_radio_status(): the packet after
// its first byte (enum pkt_type)
// Sets the members the packet carries and marks them present, and leaves the rest alone, so decoding into a
// zeroed structure shows one packet and decoding again and again into the same one keeps the latest of each
// Returns 0, or -1 if an argument is NULL
int decode_client_status(struct client_status *status,uint8_t const *buffer,int length);

// True if a packet decoded into *status carried tag 'type'
static inline bool client_status_has(struct client_status const *status,enum status_type type){
  unsigned const t = (unsigned)type;
  return t < 256 && ((status->present[t / 64] >> (t % 64)) & 1) != 0;
}

#endif
