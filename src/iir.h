// Various simple IIR filters
// Copyright 2022-2023, Phil Karn, KA9Q
#ifndef _IIR_H
#define _IIR_H 1
#include <complex.h>
#include <math.h>
#include <stdlib.h>
#include "iir.h"

// IIR filter operating on real data
#define FILT_ORDER 6

// Experimental complex notch filter
struct notchfilter {
  float complex osc_phase; // Phase of local complex mixer
  float complex osc_step;  // mixer phase increment (frequency)
  float complex dcstate;    // Average signal at mixer frequency
  float bw;                 // Relative bandwidth of notch
};
// Direct form II IIR data structure (single feedback array)
// There's some confusion in the literature about notation
// I use a[] for the poles (feedback) coefficients, b[] for the zeroes (feed forward)
struct iir {
  int order;
  float a[FILT_ORDER+1]; // feedback coefficients (poles)
  float b[FILT_ORDER+1]; // feedforward coefficients (zeroes)
  float w[FILT_ORDER+1]; // filter state
};
// Goertzel state
struct goertzel {
  float coeff; // 2 * cos(2*pi*f/fs) = 2 * creal(cf)
  float complex cf; // exp(-j*2*pi*f/fs)
  float s0,s1; // IIR filter state, s0 is the most recent
};

// Initialize goertzel state to fractional frequency f
void init_goertzel(struct goertzel *gp,float f);
static inline void reset_goertzel(struct goertzel *gp){
  gp->s0 = gp->s1 = 0;
}

inline static void update_goertzel(struct goertzel *gp,float x){
  float s0save = gp->s0;
  gp->s0 = x + gp->coeff * gp->s0 - gp->s1;
  gp->s1 = s0save;
}
#define notch_delete(x) free(x)
float complex notch(struct notchfilter *,float complex);


// Written by ChatGPT, untested
// Same coefficient convention and state layout as applyIIR(), for order 2.
static inline float applyIIR2(struct iir *f, float x){
  float const w1 = f->w[0];
  float const w2 = f->w[1];
  float const w0 = x - f->a[1] * w1 - f->a[2] * w2;
  float const y = f->b[0] * w0 + f->b[1] * w1 + f->b[2] * w2;

  f->w[0] = w0;
  f->w[1] = w1;
  f->w[2] = w2;
  return y;
}

enum lp4_shape {
  LP4_BUTTERWORTH,
  LP4_BESSEL,
  LP4_CHEBYSHEV1,
  LP4_ELLIPTIC
};

// Initialize two cascaded biquads in application order.
// edge_hz is the -3 dB frequency for Butterworth and Bessel,
// and the -0.5 dB passband edge for Chebyshev I and elliptic.
int setIIRlp4(struct iir sections[2], enum lp4_shape shape, double sample_rate_hz, double edge_hz);

int setIIRbutterworth4(struct iir sections[2], double sample_rate_hz,double cutoff_hz);
int setIIRelliptic4(struct iir sections[2], double sample_rate_hz, double cutoff_hz);
float complex output_goertzel(struct goertzel *gp);
float applyIIR(struct iir *,float);
void setIIRnotch(struct iir *,float);
void setIIRlp(struct iir * const iir,float f);
void setIIRdc(struct iir * const iir);
struct notchfilter *notch_create(float,float);

// Fixed-frequency audio notch (e.g. a CTCSS tone), sample by sample.
// The filter restarts whenever the frequency changes, so a new tone doesn't inherit another's state
struct audio_notch {
  struct iir filter;
  float frequency;
};
static inline float apply_audio_notch(struct audio_notch *state,float sample,float hz,float samprate){
  if(hz != state->frequency){
    state->filter = (struct iir){0};
    state->frequency = hz;
    if(hz > 0)
      setIIRnotch(&state->filter,hz / samprate);
  }
  return hz > 0 ? applyIIR(&state->filter,sample) : sample;
}

#endif
