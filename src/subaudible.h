// Written by Google, untested
#ifndef SUBAUDIBLE_H
#define SUBAUDIBLE_H

#include <stdbool.h>
#include <stdint.h>

enum subaudible_mode {
    SUBAUDIBLE_NONE = 0,
    SUBAUDIBLE_PL,
    SUBAUDIBLE_DCS
};

struct subaudible_result {
    enum subaudible_mode mode;
    float pl_hz;          // Detected PL frequency (Hz), or 0.0f
    uint16_t dcs_code;    // Octal code as decimal integer (e.g., 23 for 023, 754 for 754)
    bool dcs_inverted;    // true = Inverted ('I'), false = Normal ('N')
    float confidence;     // Normalized energy ratio (0.0 to 1.0)
};

// Per-session state (embed inside monitor's session struct)
struct subaudible_state {
  int decimate;         // Decimation ratio from input sample rate to 1200 samp/sec, must be integer
  float z1, z2;         // 2-pole Butterworth decimator biquad state
  float ring[216];      // 180 ms circular history @ 1200 Hz (9 x 20 ms frames)
  int ring_idx;
  int samples_filled;
  struct subaudible_result current;
};

// Call once at monitor startup (builds FFTW plans + 104 filtered DCS templates)
void subaudible_init(void);

// Call once at monitor shutdown
void subaudible_cleanup(void);

// Feed 960 samples @ 48 kHz (20 ms frame) upstream of your audio notch/HPF.
// Returns true if the detected tone/code state changed.
bool subaudible_process_20ms(struct subaudible_state *st,
                             const float * restrict pcm48k,
                             struct subaudible_result *out);

#endif
