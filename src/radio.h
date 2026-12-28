// Internal structures and functions of the 'ka9q-radio' package
// Nearly all internal state is in the 'demod' structure
// More than one can exist in the same program,
// but so far it seems easier to just run separate instances of the 'radio' program.
// Copyright 2018-2025, Phil Karn, KA9Q
#ifndef _RADIO_H
#define _RADIO_H 1

#include <pthread.h>
#include <complex.h>

#include <sys/socket.h>
#include <stdint.h>
#include <stdbool.h>
#include <limits.h>
#include <iniparser/iniparser.h>
#include <dlfcn.h>
#include <opus/opus.h>
#include <stdatomic.h>
#include <fftw3.h>

#include "config.h"
#include "multicast.h"
#include "rtp.h"
#include "pll.h"
#include "status.h"
#include "filter.h"
#include "iir.h"
#include "dcs.h"
#include "window.h"
#include "sweep.h"

/**
@brief Front end control block, one per radiod instance
*/
#define NSPURS 20 // Size of table of front end spurs - works on coherent only
struct frontend {
  struct sockaddr_storage metadata_dest_socket; // Moved here from global to remove unnecessary dynamic linkages
  // Stuff we maintain about our upstream source
  uint64_t samples;     // Count of raw I/Q samples received
  uint64_t overranges;  // Count of full scale A/D samples
  uint64_t samp_since_over; // Samples since last overrange

  int M;            // Impulse length of input filter
  int L;            // Block length of input filter
  int max_write;    // Most samples the driver writes at input_write_pointer before calling write_cfilter(); 0 = small

  // Stuff maintained by our upstream source and filled in by the status daemon
  char description[128];  // free-form text, must be unique per radiod instance
  double samprate;      // Nominal (requested) sample rate on raw input data stream
  double frequency;
  double calibrate;  // Clock frequency error ratio, e.g, +1e-6 means 1 ppm high
  // R820T/828 tuner gains, dB. Informational only; total is reported in rf_gain
  int lna_gain;
  int mixer_gain;
  int filter_gain;
  int if_gain;

  float rf_atten;         // dB (RX888 only, pretty useless)
  float rf_gain;          // dB gain (RX888) or lna_gain + mixer_gain + if_gain for R820/828 tuners
  bool rf_agc;            // Front end AGC of some sort is active
  bool mixer_agc;
  bool filter_agc;
  float rf_level_cal;      // adjust to make 0 dBm give 0 dBFS: when zero, 0dBm gives "rf_gain_cal" dBFS
  bool direct_conversion; // Try to avoid DC spike if set
  bool isreal;            // Use real->complex FFT (otherwise complex->complex)
  int bitspersample;      // 1, 8, 12 or 16
  bool lock;              // Tuning is locked; clients cannot change
  float phase_error;
  float gain_error;

  // Limits on usable IF due to aliasing, filtering, etc
  // Less than or equal to +/- samprate/2
  // Straddles 0 Hz for complex, will have same sign for real output from a low IF tuner
  // Usually negative for the 820/828 tuners, which are effectively wideband LSB radios
  float min_IF;
  float max_IF;

  /* For efficiency, signal levels now scaled to full A/D range, e.g.,
     16 bit real:    0 dBFS = +87.2984 dB = 32767/sqrt(2) units RMS
     16 bit complex: 0 dBFS = +90.3087 dB = 32767 units RMS
     12 bit real:    0 dBFS = +63.2121 dB = 2047/sqrt(2) units RMS
     12 bit complex: 0 dBFS = +66.2224 dB = 2047 units RMS
      8 bit complex: 0 dBFS = +42.0761 dB = 127 units RMS

      so full A/D range now corresponds to different levels internally, and are scaled
      in radio_status.c when sending status messages
  */
  float if_power;   // Exponentially smoothed power measurement in A/D units (not normalized)
  float if_power_max;

  // This structure is updated asynchronously by the front end thread, so it's protected
  pthread_mutex_t status_mutex;
  pthread_cond_t status_cond;     // Signalled whenever status changes

  // Entry points for local front end driver
  void *context;         // Stash hardware-dependent control block
  int (*setup)(struct frontend *,dictionary const *,char const *); // Get front end ready to go
  int (*start)(struct frontend *);          // Start front end sampling
  int (*shutdown)(struct frontend *);           // Stop front end, used when there are no channels. Optional for now.
  double (*tune)(struct frontend *,double); // Tune front end, return actual frequency
  float (*gain)(struct frontend *,float); // optional
  float (*atten)(struct frontend *,float);// optional
  struct filter_in in; // Input half of fast convolver, shared with all channels
  double spurs[NSPURS]; // List of frequency spurs to notch, in Hertz (testing)
};

/**
@brief  radiod channel state block

This is primarily for radiod, but it is also used by 'control' and 'monitor' to shadow
radiod's state, encoded for network transmission by send_radio_status() and decoded by decode_radio_status().
The transfer protocol uses a series of TLV-encoded tuples that do *not* send every element of this
structure, so shadow copies can be incomplete.

Be careful with memcpy(): there are a few pointers (spectrum.bin_data, status.command, etc)
If you use these in shadow copies you must malloc these arrays yourself.
*/
struct channel {
  _Atomic enum {
    CHANNEL_IDLE = 0,
    CHANNEL_STARTING,
    CHANNEL_RUNNING,
    CHANNEL_STOPPING
  } state;               // prevents races when creating and deleting
  char name[100];
  bool advertise;        // Enable avahi advertising of services
  bool use_dns;
  struct frontend *frontend; // Linkage to avoid global use

  int lifestart;         // Initial lifetime, frames
  int lifetime;          // Remaining lifetime, frames
  int prio;              // Realtime priority, if supported
  int64_t clocktime;     // Sender's clock time (ns since GPS epoch)
  // Tuning parameters
  struct {
    double freq;         // Desired carrier frequency (settable)
    double shift;        // Post-demod frequency shift (settable)
    double second_LO;    // Added to IF to produce DC
    double sweep_rate;   // Sweep rate, Hz/s, positive (up) or negative (down)
    double sweep_duration; // sweep duration, sec
    double sweep_period;   // sweep period, sec before repeat, must be >= sweep_duration
    double sweep_start;    // Start of sweep in relative seconds
  } tune;
  // Sweep in force for the latest block and its epoch. downconvert() copies tune.sweep_* (the commanded values)
  // here at each block start; status reports the epoch from it. Only the channel's own thread touches either.
  // Control programs fill it from status (decode_sweep_status)
  struct sweep_report sweep;
  uint64_t fine_phase;   // State of downconverter fine tuning nco
  uint64_t shift_phase;  // state of post-demod shift nco

  // Zero IF pre-demod filter params
  struct {
    struct filter_out out;
    float min_IF;          // Edges of filter (settable)
    float max_IF;          // (settable)
    float kaiser_beta;     // shape factor for filter window
    int bin_shift;         // FFT bin shift for frequency conversion
    int64_t phase_adjust;  // phase adjustment to fine tuning osc to compensate for shifts not divisible by Overlap
    bool beam;             // Use beamforming on independent I&Q inputs
    float complex a_weight;// beamforming weights
    float complex b_weight;
  } filter;

  // Optional secondary filter (linear demod only)
  struct {
    struct filter_in in;
    struct filter_out out;
    float low;
    float high;
    float kaiser_beta;
    int blocking;  // Ratio of output to input blocksize; 0 = filter2 disabled
  } filter2;

  enum demod_type demod_type;  // Index into demodulator table (Linear, FM, FM Stereo, Spectrum, Idle)
  char preset[32];             // name of last mode preset -- DEPRECATED
  float complex *baseband;     // Output buffer of filter or filter 2 as appropriate
  int sampcount;               // Count of baseband samples

  struct {               // Used only in linear demodulator
    bool env;            // Envelope detection in linear mode (settable)
    bool agc;            // Automatic gain control enabled (settable)
    float hangtime;      // AGC hang time, seconds (settable)
    float recovery_rate; // AGC recovery rate, amplitude ratio/sec (settable)
    float threshold;     // AGC threshold above noise, amplitude ratio
    int hangcount;       // AGC hang timer before gain recovery starts (samples)
    float dc_alpha;      // smoothing factor for simple IIR carrier (DC) removal
  } linear;

  struct {
    bool snr_enable; // Use raw SNR for AM/SSB/FM squelch
    float open;      // squelch open threshold, power ratio
    float close;     // squelch close threshold
    int tail;        // Frames to hold open after loss of SNR
  } squelch;

  struct {
    struct pll pll;    // PLL state
    bool was_on;       // Was on in last iteration
    int lock_count;    // hysteresis timer for declaring lock/unlock
    bool enable;       // Linear mode PLL tracking of carrier / FM PLL demodulation
    bool square;       // Squarer on PLL input (settable)
    bool lock;         // PLL is locked
    float loop_bw;     // Loop bw (coherent modes)
    double cphase;     // Carrier phase change radians (DSB/PSK)
    int64_t rotations; // Integer counts of cphase wraps through -π, +π
    float snr;         // in-phase power to quadrature power ratio
  } pll;

  // Signal levels & status, common to all demods
  struct {
    float bb_power;   // Average power of signal after filter but before digital gain, power ratio
    float foffset;    // Frequency offset Hz (FM, coherent AM, dsb)
    float n0;         // per-demod N0
  } sig;

  struct {                  // Used only in FM demodulator
    float devmax;           // configured peak deviation, Hz (eg 5 kHz for NBFM)
    float modbw;            // configured modulation bandwidth, e,g, 3 kHz for NBFM
    float pdeviation;       // measured frequency deviation Hz (FM)
    float tone_freq;        // PL tone squelch frequency
    float notch_freq;       // CTCSS tone removed from the output audio, Hz; zero disables
    float tone_deviation;   // Measured deviation of tone
    int dcs_code;           // DCS code in decimal-octal notation; zero disables
    bool dcs_inverted;       // DCS inverted-polarity setting
    bool threshold;         // Threshold extension
    float gain;             // Empirically set to match overall gain with deemphasis to that without
    float rate;             // de-emphasis filter coefficient computed from exp(-1 / (tc * output.samprate));
                            // tc = 75 μs for North American FM broadcasting
                            // tc = 1 / (2π * 300) = 530.5e-6 μs for NBFM (300 Hz corner freq)
    bool stereo_enable;     // wfm only
    float snr;              // from variance squelch, if selected, otherwise signal snr
  } fm;

  // Used by spectrum analysis only
  // Coherent bin bandwidth = block rate in Hz
  // Coherent bin spacing = block rate * 1 - ((M-1)/(L+M-1))
  struct {
    float rbw;         // Requested bandwidth (Hz) of noncoherent integration bin
    float noise_bw;    // Estimated noise bandwidth (Hz) of bin with current window
    int bin_count;     // Requested bin count
    float *bin_data;   // Array of real floats with bin_count elements
    int bin_data_size; // sizeof bin_data allocation, in floats
    float crossover;   // Crossover frequency between algorithms, Hz
    float shape;       // Analysis window parameter if any (kaiser β, gaussian σ)
    int fft_n;         // size of analysis FFT
    int fft_avg;       // Number of consecutive FFTs to average into each spectrum response
    enum window_type window_type;
    float *window;     // Analysis window
    fftwf_plan plan;
    float complex *ring; // Ring buffer of demodulated data in narrowband mode
    int ring_size;     // size of ring, in float complex
    int ring_idx;      // index into ring buffer
    float base;        // lowest bin energy, dB (v2 byte format)
    float step;        // dB/step (v2 byte format)
    float overlap;     // Overlap between successive FFTs when averaging
  } spectrum;

  // Output
  struct {
    int samprate;         // Audio D/A sample rate
    float headroom;       // Audio level headroom, amplitude ratio (settable)
    bool silent;          // last packet was suppressed (used to generate RTP mark bit)
    struct rtp_state rtp; // RTP network streaming

    struct sockaddr_storage source_socket;     // Source address of our data output
    struct sockaddr_storage dest_socket;       // Dest of our data output (typically multicast)
    char dest_string[_POSIX_HOST_NAME_MAX+20]; // Allow room for :portnum

    int channels;   // 1 = mono, 2 = stereo (settable)
    float power;    // Output power

    float deemph_state_left;
    float deemph_state_right;
    uint64_t samples;
    bool pacing;           // Pace output packets to avoid ethernet device/switch drops
    enum encoding encoding;
    float *queue;          // delayed output data for aggregation when minpacket > 0
    int queue_length;      // Size of allocation, in floats (in stereo, twice the stereo frame count)
    int queue_age;         // in frames
    int maxdelay;          // maximum allowable extra latency for output aggregation in blocks, max 5
    uint64_t errors;       // Count of errors with sendto()
    float gain;            // Audio gain to normalize amplitude
    int ttl;               // per-channel IP TTL for multicast scope control
    uint32_t time_snap;    // Snapshot of RTP timestamp sampled by sender in status packets, for linking RTP time to clock time
  } output;

  struct {
    OpusEncoder *encoder;
    int channels;     // 1 or 2
    int bitrate;      // variable, 0 = auto
    int bandwidth;    // OPUS_BANDWIDTH_FULLBAND, _MEDIUMBAND, etc
    int application;  // Opus application setting (OPUS_APPLICATION_AUDIO, etc)
    int signal;       // speech/music: OPUS_AUTO, OPUS_SIGNAL_VOICE, OPUS_SIGNAL_MUSIC
    int fec;
    bool dtx;         // discontinuous transmission
  } opus;

  struct {
    uint64_t packets_in;
    uint64_t tag;               // arbitrary value computed by client and sent in status responses
    pthread_mutex_t lock;       // Protect statistics during updates and reads
    int global_timer;
    int output_timer;
    int output_interval;
    uint64_t packets_out;
    struct sockaddr_storage dest_socket; // Local status output; same IP as output.dest_socket but different port
  } status;

#define CQLEN 2
  struct {
    uint8_t *buffer;
    int length;
  } commands[CQLEN];
  bool response_needed;

  struct {
    struct sockaddr_storage dest_socket;
    pthread_t thread;
    bool running;
  } rtcp;

  struct {
    struct sockaddr_storage dest_socket;
    pthread_t thread;
    bool running;
  } sap;

  pthread_t demod_thread;
  uint64_t options; // misc options not needing their own entries and flags
  double tp1,tp2; // Spare test points that can be read on the status channel
};
typedef struct channel chan_t;

// The commanded sweep (tune.sweep_*) as a struct sweep_params, and back
static inline struct sweep_params chan_sweep(chan_t const *chan){
  return (struct sweep_params){ .rate = chan->tune.sweep_rate, .period = chan->tune.sweep_period,
      .duration = chan->tune.sweep_duration, .start = chan->tune.sweep_start };
}
static inline void set_chan_sweep(chan_t *chan,struct sweep_params const *p){
  chan->tune.sweep_rate = p->rate;
  chan->tune.sweep_period = p->period;
  chan->tune.sweep_duration = p->duration;
  chan->tune.sweep_start = p->start;
}
// The core of check_sweep() (modes.c), without the log line: run sweep_admit on the channel's commanded sweep
// and always write the result back: a refusal zeroes fields, and an admitted sweep has its start folded into
// [0,period) (a LAN command may send 1e30). Returns NULL when admitted (or no sweep), else the reason to log
extern double Blocktime;
static inline char const *admit_chan_sweep(chan_t *chan){
  struct sweep_params sp = chan_sweep(chan);
  char const *why = sweep_admit(&sp,chan->demod_type == LINEAR_DEMOD,chan->output.samprate,Blocktime);
  set_chan_sweep(chan,&sp);
  return why;
}

extern struct frontend Frontend;
extern chan_t Channel_list[];
extern chan_t Template;
extern int Channel_idle_timeout;
extern int Ctl_fd;     // File descriptor for receiving user commands
extern int Output_fd,Output_fd0;
extern int Loopback_pkt_bytes; // PCM bytes per packet when ttl == 0
extern int Output_fd_lo;
extern struct sockaddr_storage Metadata_dest_socket; // Socket for main metadata
extern int Verbose;
extern char const *Channel_keys[]; // Lists of valid keywords in config files
extern double User_blocktime;
extern double Blocktime;
extern double Dynamic_lifetime; // [global] dynamic-lifetime, seconds; 0 = forever
extern struct string_table opus_application[];
extern pthread_mutex_t Channel_list_mutex;
extern dictionary const *Preset_table;   // Table of presets, usually in /usr/local/share/ka9q-radio/presets.conf, never closed so can be const
extern char Hostname[256]; // can't use sysconf(_SC_HOST_NAME_MAX) at file scope
extern float N0_alpha; // smoothing for noise estimator

// Channel configuration, initialization & manipulation
int loadconfig(char const *file);
chan_t *lookup_or_create_chan(uint32_t ssrc,chan_t const *chan);
void set_defaults(chan_t *);
int loadpreset(chan_t *chan,dictionary const *table,char const *preset);
void check_sweep(chan_t *chan);
int start_demod(chan_t * restrict chan);
double set_freq(chan_t * restrict ,double);
double set_first_LO(chan_t const * restrict, double);
void encode_byte_data(chan_t const *chan,uint8_t *buffer);

// Routines common to the internals of all channel demods
int compute_tuning(int N, double samprate,int *shift,double *remainder, double freq);
int downconvert(chan_t *chan);
int set_channel_filter(chan_t *chan);
void response(chan_t *chan);
float estimate_noise(chan_t const *chan,int shift);// Noise estimator tuning

float energy(float complex const *buffer, int count);
uint64_t mixdown(float complex *buffer, int count, uint64_t phase, uint64_t increment);
uint64_t mixdown_chirp(float complex *buffer, int count, uint64_t phase, uint64_t increment, uint64_t chirp);
void kernel_init(void);

void *sap_send(void *p);
void *rtcp_send(void *p);

// extract front end scaling factors (depends on width of A/D sample)
float scale_voltage_out2FS(struct frontend *frontend);
float scale_AD(struct frontend const *frontend);
float scale_ADpower2FS(struct frontend const *frontend);

void *radio_status(void *);

// Demodulator thread entry points
int demod_idle(void *);
int demod_fm(void *);
int demod_wfm(void *);
int demod_linear(void *);
int demod_spectrum(void *);

// Control and status
int send_output(chan_t * restrict ,const float * ,int,bool);
void skip_output(chan_t * restrict,unsigned);
int send_radio_status(struct sockaddr const *,struct frontend const *, chan_t *);
int reset_radio_status(chan_t *chan);
bool decode_radio_commands(chan_t *chan,uint8_t const *buffer,int length);
bool is_poll(uint8_t const * const buffer,int const length);
bool handle_commands(chan_t *chan);
int decode_radio_status(struct frontend *frontend,chan_t *channel,uint8_t const *buffer,int length);
int flush_output(chan_t *chan,bool marker,bool complete);
unsigned int round_samprate(unsigned int x);
#endif
