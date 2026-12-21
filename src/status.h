// Type definitions for TLV encodings of status and commands from/to ka9q-radio radiod program
// Copyright 2017-2023, Phil Karn, KA9Q

#ifndef _STATUS_H
#define _STATUS_H 1
#include <stdio.h>
#include <stdint.h>
#include <stdint.h>
#include <sys/time.h>
#include <stdbool.h>

// Type field, first byte in command/status packets
enum pkt_type {
  STATUS = 0,
  CMD,
};

// I try not to delete or rearrange these entries since that makes the different programs incompatible
// with each other until they are all recompiled
enum status_type {
  EOL = 0,
  COMMAND_TAG,   // Echoes tag from requester
  CMD_CNT,       // Count of input commands
  GPS_TIME,      // Nanoseconds since GPS epoch (remember to update the leap second tables!)

  DESCRIPTION,   // Free form text describing source
  STATUS_DEST_SOCKET,
  SETOPTS,
  CLEAROPTS,
  RTP_TIMESNAP, // snapshot of current real-time-protocol timestamp, for linking RTP timestamps to clock time via GPS_TIME
  BIN_BYTE_DATA,   // Vector of 1-byte spectrum analyzer data
  INPUT_SAMPRATE, // Nominal sample rate (integer)
  SPECTRUM_BASE,  // base level of 1-byte analyzer data, dB
  SPECTRUM_AVG,   // Number of FFTs averaged into each spectrum response
  INPUT_SAMPLES,
  WINDOW_TYPE,   // Window type for FFT analyzer
  NOISE_BW,      // Noise bandwidth of FFT spectrum bin, in bins

  OUTPUT_DATA_SOURCE_SOCKET,
  OUTPUT_DATA_DEST_SOCKET,
  OUTPUT_SSRC,
  OUTPUT_TTL,
  OUTPUT_SAMPRATE,
  OUTPUT_METADATA_PACKETS,
  OUTPUT_DATA_PACKETS,
  OUTPUT_ERRORS,

  // Hardware
  CALIBRATE,
  // Hardware-specific analog gains
  LNA_GAIN,
  MIXER_GAIN,
  IF_GAIN,

  DC_I_OFFSET,
  DC_Q_OFFSET,
  IQ_IMBALANCE,
  IQ_PHASE,
  DIRECT_CONVERSION, // Boolean indicating SDR is direct conversion -- should avoid DC

  // Tuning
  RADIO_FREQUENCY,
  FIRST_LO_FREQUENCY,
  SECOND_LO_FREQUENCY,
  SHIFT_FREQUENCY,
  UNUSED6,
  UNUSED7,

  // Filtering
  LOW_EDGE,
  HIGH_EDGE,
  KAISER_BETA,
  FILTER_BLOCKSIZE,
  FILTER_FIR_LENGTH,
  FILTER2,

  // Signals
  IF_POWER,
  BASEBAND_POWER,
  NOISE_DENSITY,

  // Demodulation configuration
  DEMOD_TYPE, // 0 = linear (default), 1 = FM, 2 = WFM/Stereo, 3 = spectrum
  OUTPUT_CHANNELS, // 1 or 2 in Linear and WFM, 1 in FM
  INDEPENDENT_SIDEBAND, // Linear only
  PLL_ENABLE,
  PLL_LOCK,       // Linear PLL
  PLL_SQUARE,     // Linear PLL
  PLL_PHASE,      // Linear PLL
  PLL_BW,         // PLL loop bandwidth
  ENVELOPE,       // Envelope detection in linear mode
  SNR_SQUELCH,    // Enable SNR squelch, all modes

  // Demodulation status
  PLL_SNR,      // FM, PLL linear
  FREQ_OFFSET,    // FM, PLL linear
  PEAK_DEVIATION, // FM only
  PL_TONE,        // PL tone squelch frequency (FM only)

  // Settable gain parameters
  AGC_ENABLE,     // boolean, linear modes only
  HEADROOM,       // Audio level headroom, stored as amplitude ratio, exchanged as dB
  AGC_HANGTIME,   // AGC hang time, stored as samples, exchanged as sec
  AGC_RECOVERY_RATE, // stored as amplitude ratio/sample, exchanged as dB/sec
  FM_SNR,         // selected FM SNR (variance or signal snr)
  AGC_THRESHOLD,   // stored as amplitude ratio, exchanged as dB

  GAIN,     // AM, Linear only, stored as amplitude ratio, exchanged as dB
  OUTPUT_LEVEL,     // All modes
  OUTPUT_SAMPLES,

  OPUS_BIT_RATE,
  MAXDELAY,      // Maximum allowable aggregation delay, blocks (0-5)
  FILTER2_BLOCKSIZE,
  FILTER2_FIR_LENGTH,
  FILTER2_KAISER_BETA,
  SPECTRUM_FFT_N,

  FILTER_DROPS,
  LOCK,     // Tuner is locked, will ignore retune commands (boolean)

  TP1, // General purpose test points (floating point)
  TP2,

  UNUSED4,
  AD_BITS_PER_SAMPLE, // Front end A/D width, used for gain scaling
  SQUELCH_OPEN,   // Squelch opening threshold SNR
  SQUELCH_CLOSE,  // and closing
  PRESET,         // char string containing mode presets
  DEEMPH_TC,      // De-emphasis time constant (FM only)
  DEEMPH_GAIN,    // De-emphasis gain (FM only)
  UNUSED3,
  PL_DEVIATION,     // Measured PL tone deviation, Hz (FM only)
  THRESH_EXTEND,    // threshold extension enable (FM only)

  // Spectral analysis
  SPECTRUM_SHAPE,  // parameter for spectrum analysis window (eg, Kaiser beta)
  UNUSED2,
  RESOLUTION_BW, // Bandwidth (Hz) of noncoherent integration bin, some multiple of COHERENT_BIN_SPACING
  BIN_COUNT,        // Integer number of bins accumulating energy noncoherently
  CROSSOVER,        // Frequency in Hz where spectrum algorithm changes
  BIN_DATA,         // Vector of relative bin energies, real (I^2 + Q^2)

  RF_ATTEN,       // Front end attenuation (introduced with rx888)
  RF_GAIN,        // Front end gain (introduced with rx888)
  RF_AGC,         // Front end AGC on/off
  FE_LOW_EDGE,    // edges of front end filter
  FE_HIGH_EDGE,
  FE_ISREAL,        // Boolean, true -> front end uses real sampling, false -> front end uses complex
  UNUSED,
  AD_OVER,          // A/D full scale samples, proxy for overranges
  RTP_PT,           // Real Time Protocol Payload Type
  STATUS_INTERVAL,      // Automatically send channel status over *data* channel every STATUS_INTERVAL frames
  OUTPUT_ENCODING,    // Output data encoding (see enum encoding in multicast.h)
  SAMPLES_SINCE_OVER, // Samples since last A/D overrange
  PLL_WRAPS,          // Count of complete linear mode PLL rotations
  RF_LEVEL_CAL,        // Adjustment relating dBm to dBFS
  OPUS_DTX,         // Opus encoder discontinuous transmission enable/disable
  OPUS_APPLICATION,   // Opus encoder application voice/audio/etc
  OPUS_BANDWIDTH,     // Opus encoder audio bandwidth limita
  OPUS_FEC,           // Opus encoder forward error correction loss rate, %
  SPECTRUM_STEP,  // size of byte spectrum data level step, dB
  SPECTRUM_OVERLAP,   // Overlap of FFT windows when averaging (0-1)
  LIFETIME,           // frames until channel goes away
  SWEEP_RATE,
  SWEEP_DURATION,
  SWEEP_PERIOD,
  SWEEP_START,
  DCS_CODE,       // Configured DCS code in decimal-octal notation (FM only)
  DCS_INVERTED,   // Configured DCS polarity (FM only)
  // TS-1 pilot detector (pilot_status.c). Explicit values, counting down from
  // 240 so they stay clear of anything Phil appends after SWEEP_START
  INPUT_EPOCH = 240,     // int64, front end epoch the channel's anchor belongs to
  ANCHOR_RTP = 239,      // int32, RTP timestamp of the anchor
  ANCHOR_INPUT_SAMPLE = 238, // int64, input sample index of the anchor
  PILOT_EDGE_SAMPLE = 237,   // int64, edge on the input sample counter
  PILOT_EDGE_FRAC = 236,     // double, fraction of an input sample after it
  PILOT_EDGE_UTC = 235,      // int64, named second, ns since GPS epoch
  PILOT_HOST_TIME = 234,     // int64, host clock mapped back to the edge, ns
  PILOT_EDGE_SIGMA = 233,    // double, seconds
  PILOT_SNR = 232,           // double, dB
  PILOT_LOCK = 231,          // bool, Costas quiet gate and SNR floor
  PILOT_FOLD_COUNT = 230,    // int, seconds folded
  PILOT_FILTER_DELAY = 229,  // double, channel filter group delay, seconds
  PILOT_BATTERY = 228,       // vector of 8 floats
  PILOT_ENABLE = 218,        // bool, command and status: the pilot detector on for this channel
};

/**
   @brief The four demodulator types
 */
enum demod_type {
  INVALID_DEMOD = -1,   // used as sentinel
  LINEAR_DEMOD = 0,     // Linear demodulation, i.e., everything else: SSB, CW, DSB, CAM, IQ
  FM_DEMOD,             // Frequency/phase demodulation
  WFM_DEMOD,            // wideband frequency modulation (broadcast stereo)
  SPECT_DEMOD,          // Spectrum analysis pseudo-demod
  SPECT2_DEMOD,         // spectrum v2: 8-bit log bins, low-to-high order
  IDLE_DEMOD,           // placeholder that just processes commands
  N_DEMOD,              // Dummy equal to number of valid entries
};



/**
   @brief list of demodulator enums and readable strings
*/
struct demodtab {
  enum demod_type type;
  char name[16];
};
extern struct demodtab const Demodtab[];

size_t encode_string(uint8_t **bp,enum status_type type,void const *buf,size_t buflen);
int encode_eol(uint8_t **buf);
int encode_byte(uint8_t **buf,enum status_type type,uint8_t x);
int encode_bool(uint8_t **buf,enum status_type type,bool x);
int encode_int(uint8_t **buf,enum status_type type,int x);
int encode_int16(uint8_t **buf,enum status_type type,uint16_t x);
int encode_int32(uint8_t **buf,enum status_type type,uint32_t x);
int encode_int64(uint8_t **buf,enum status_type type,uint64_t x);
int encode_float(uint8_t **buf,enum status_type type,float x);
int encode_double(uint8_t **buf,enum status_type type,double x);
int encode_socket(uint8_t **buf,enum status_type type,void const *sock);
size_t encode_vector(uint8_t **buf,enum status_type type,float const *array,size_t size);

uint64_t decode_int64(uint8_t const *,int);
uint32_t decode_int32(uint8_t const *,int);
uint16_t decode_int16(uint8_t const *,int);
uint8_t decode_int8(uint8_t const *,int);
bool decode_bool(uint8_t const *,int);
int decode_int(uint8_t const *,int);

float decode_float(uint8_t const *,int);
double decode_double(uint8_t const *,int);
struct sockaddr *decode_socket(void *,uint8_t const *,int);
struct sockaddr *decode_local_socket(void *,uint8_t const *,int);
char *decode_string(uint8_t const *,int);
uint32_t get_ssrc(uint8_t const *buffer,int length);
uint32_t get_tag(uint8_t const *buffer,int length);

void dump_metadata(FILE *,uint8_t const *,size_t,bool);

#endif
