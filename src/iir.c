// Various simple IIR filters
// Copyright 2022-2024, Phil Karn, KA9Q
#include <string.h>
#include <assert.h>
#include "misc.h"
#include "iir.h"

// Experimental IIR complex notch filter
struct notchfilter *notch_create(float const f,float const bw){
  struct notchfilter *nf = calloc(1,sizeof(struct notchfilter));
  if(nf == NULL)
    return NULL;

  nf->osc_phase = 1;
  nf->osc_step = cispif(2.0f * f);
  nf->dcstate = 0;
  nf->bw = bw;
  return nf;
}

float complex notch(struct notchfilter * const nf,float complex s){
  if(nf == NULL)
    return NAN;
  s = s * conjf(nf->osc_phase) - nf->dcstate; // Spin down and remove DC
  nf->dcstate += nf->bw * s;   // Update smoothed estimate
  s *= nf->osc_phase;          // Spin back up
  nf->osc_phase *= nf->osc_step;
  return s;
}

// Goertzel filter
// Initialize goertzel state to fractional frequency f
void init_goertzel(struct goertzel *gp,float f){
  reset_goertzel(gp);
  float s,c;
  sincospif(2*f,&s,&c);
  gp->coeff = 2 * c;
  __real__ gp->cf = c; // exp(-j*2*pi*f/fs)
  __imag__ gp->cf = -s;
}

// Produce one sample of filter output
// The overall gain is such that N samples of an on-frequency sinusoid with peak amplitude 1 (2 units peak-to-peak)
// gives an output with a magnitude of N/2
float complex output_goertzel(struct goertzel *gp){
  update_goertzel(gp,0); // Nth sample must be zero
  return gp->s0 - gp->cf * gp->s1;
}

// Simple 2-pole real IIR notch filter, useful for suppressing FM PL tones

// Set notch frequency
// Note: does not clear filter state
// https://eeweb.engineering.nyu.edu/iselesni/EL6113/matlab_examples/notch_filter_demo/html/notch_filter_demo.html
void setIIRnotch(struct iir * const iir,float rel_freq){
  if(iir == NULL)
    return;

  // Sets positions of poles; closer to 1 increases sharpness. MUST be < 1 for stability
  // .999 gives 3 dB bandwidth of about 8 Hz (+/-4 Hz) at 100 Hz
  // It blocks tones very well, but it's so narrow that it lets through a
  // short burst at the beginning of a transmission since it doesn't
  // block the sidebands created by the turn-on transient.

  // .997 gives a 3 dB bandwidth of +/-11.5 Hz @ 100 Hz and seems to be
  // a good compromise
  float const r = 0.997;
  iir->order = 2;

  iir->b[0] = 1;
  iir->b[1] = -2 * cospif(2*rel_freq); // Complex zeroes on unit circle
  iir->b[2] = 1;

  iir->a[0] = 1;             // not actually used
  iir->a[1] = iir->b[1] * r; // Complex poles just inside unit circle, same angles as zeroes
  iir->a[2] = r*r;
}
// Simple 4-stage lowpass
// Stevens, The Scientist and Engineer's Guide to Digital Signal Processing, p 326
// Note a[] and b[] are swapped in that reference. Signs on a[] are also flipped
void setIIRlp(struct iir * const iir,float f){
  float x = expf(-14.445f * f);

  iir->order = 4;
  iir->b[0] = powf(1-x,4.);
  iir->a[1] = -4 * x;
  iir->a[2] = 6 * x * x;
  iir->a[3] = -4 * x * x * x;
  iir->a[4] = powf(x,4.);
}

// Simple DC block
//https://user.eng.umd.edu/~tretter/commlab/c6713slides/ch5.pdf
// untested
void setIIRdc(struct iir * const iir){
  float c = .999f;
  iir->b[0] = (1 + c)/2;
  iir->b[1] = -1 * (1+c)/2;
  iir->a[0] = 1;
  iir->a[1] = -c;
}

// IIR, direct form II
// https://schaumont.dyn.wpi.edu/ece4703b21/lecture3.html
float applyIIR(struct iir * const iir,float input){
  if (iir->order == 2)
    return applyIIR2(iir, input);

  memmove(&iir->w[1],&iir->w[0],iir->order*sizeof(iir->w[0]));
  // Feedback part (poles)
  iir->w[0] = input;
  for(int m=1;m <= iir->order; m++)
    iir->w[0] -= iir->a[m] * iir->w[m];

  // Feedforward part (zeroes)
  float output = 0;
  for(int m = 0; m <= iir->order; m++)
    output += iir->b[m] * iir->w[m];

  return output;
}
struct lp4_section {
  double q;
  double pole_frequency;
  double zero_frequency;
};

struct lp4_prototype {
  struct lp4_section sections[2];
  double dc_gain;
};


// Initialize a fourth-order Butterworth low-pass as two cascaded biquads.
// cutoff_hz is the -3 dB frequency of the cascade.
// Returns 0 on success or -1 for invalid arguments or unstable rounding.
int setIIRbutterworth4(struct iir sections[2], double sample_rate_hz, double cutoff_hz){
  if (sections == NULL || !isfinite(sample_rate_hz) ||
      !(cutoff_hz > 0.0 && cutoff_hz < 0.5 * sample_rate_hz))
    return -1;

  static const double q[2] = {
    0.541196100146197, // 1 / (2 cos(pi/8)
    1.306562964876377  // 1 / (2 cos (3 pi/8)
  };

  // Prewarp the cutoff for the bilinear transform.
  double const k = tanpi(cutoff_hz / sample_rate_hz);
  double const k2 = k * k;
  struct iir next[2] = {0};

  for (int i = 0; i < 2; i++) {
    double const damping = k / q[i];
    double const norm = 1.0 / (1.0 + damping + k2);
    double const b0 = k2 * norm;

    next[i].order = 2;
    next[i].b[0] = (float)b0;
    next[i].b[1] = (float)(2.0 * b0);
    next[i].b[2] = (float)b0;
    next[i].a[0] = 1.0f;
    next[i].a[1] = (float)(2.0 * (k2 - 1.0) * norm);
    next[i].a[2] = (float)((1.0 - damping + k2) * norm);

    // Check stability after rounding to the stored float coefficients.
    double const a1 = next[i].a[1];
    double const a2 = next[i].a[2];
    if (!(a2 < 1.0 && 1.0 + a1 + a2 > 0.0 && 1.0 - a1 + a2 > 0.0))
      return -1;
  }
  sections[0] = next[0];
  sections[1] = next[1];
  return 0;
}
// Fourth-order analog elliptic prototype, normalized to a passband
// edge of 1 rad/s, with 0.5 dB passband ripple and 40 dB stopband
// attenuation. Regenerate with scipy.signal.ellipap(4, 0.5, 40).
//
// For each conjugate pole pair p, conj(p):
//   pole_frequency = abs(p)
//   Q = abs(p) / (-2 * real(p))
//
// For each imaginary-axis zero pair +/-j*wz:
//   zero_frequency = wz
//
// Pair the higher-frequency zero with the lower-Q pole pair.
// Each section is normalized to unity DC gain before applying the
// overall even-order gain, 10^(-0.5/20) = 0.9440608762859234.

// Initialize two biquads for a fourth-order elliptic low-pass.
// Returns 0 on success or -1 for invalid arguments or unstable rounding.
int setIIRelliptic4(struct iir sections[2], double sample_rate_hz, double cutoff_hz){
  if (sections == NULL || !isfinite(sample_rate_hz) ||
      !(cutoff_hz > 0.0 && cutoff_hz < 0.5 * sample_rate_hz))
    return -1;

  // Analog prototype normalized to a passband edge of 1 rad/s.
  static const struct {
    double q;
    double pole_frequency;
    double zero_frequency;
  } prototype[2] = {
    { 0.7377155166270322, 0.6691501143502212, 3.8613802284151695 },
    { 3.7887607047556378, 1.0302300974048190, 1.7346634239502094 }
  };

  double const warped_edge = tanpi(cutoff_hz / sample_rate_hz);
  struct iir next[2] = {0};

  for (int i = 0; i < 2; i++) {
    double const pole = warped_edge * prototype[i].pole_frequency;
    double const pole_sq = pole * pole;
    double const damping = pole / prototype[i].q;
    double const norm = 1.0 / (1.0 + damping + pole_sq);

    double const pole_to_zero = prototype[i].pole_frequency / prototype[i].zero_frequency;
    double const ratio_sq = pole_to_zero * pole_to_zero;

    // Even-order elliptic response has -0.5 dB DC gain and unity peaks.
    double const gain = i == 0 ? 0.9440608762859234 : 1.0;

    next[i].order = 2;
    next[i].b[0] = (float)(gain * norm * (pole_sq + ratio_sq));
    next[i].b[1] = (float)(2.0 * gain * norm * (pole_sq - ratio_sq));
    next[i].b[2] = next[i].b[0];
    next[i].a[0] = 1.0f;
    next[i].a[1] = (float)(2.0 * norm * (pole_sq - 1.0));
    next[i].a[2] = (float)(norm * (1.0 - damping + pole_sq));

    // Check stability after conversion to the stored float coefficients.
    double const a1 = next[i].a[1];
    double const a2 = next[i].a[2];
    if (!(a2 < 1.0 && 1.0 + a1 + a2 > 0.0 && 1.0 - a1 + a2 > 0.0))
      return -1;
  }

  sections[0] = next[0];
  sections[1] = next[1];
  return 0;
}
// Analog prototypes normalized to an edge frequency of 1 rad/s.
// For a conjugate pole pair p, conj(p), pole_frequency = abs(p)
// and Q = abs(p) / (-2 * real(p)).
// INFINITY represents the zeros at infinity of an all-pole section.
//
// Regenerate with scipy.signal.buttap(4), besselap(4, norm="mag"),
// cheb1ap(4, 0.5), and ellipap(4, 0.5, 40).
static const struct lp4_prototype lp4_prototypes[] = {
  [LP4_BUTTERWORTH] = {
    {{0.541196100146197, 1.0, INFINITY},
     {1.306562964876377, 1.0, INFINITY}},
    1.0
  },
  [LP4_BESSEL] = {
    {{0.521934581668, 1.430171559988, INFINITY},
     {0.805538281845, 1.603357516248, INFINITY}},
    1.0
  },
  [LP4_CHEBYSHEV1] = {
    {{0.705110236803, 0.597002395120, INFINITY},
     {2.940554174394, 1.031270401478, INFINITY}},
    0.9440608762859234
  },
  [LP4_ELLIPTIC] = {
    {{0.737715516627, 0.669150114350, 3.861380228415},
     {3.788760704756, 1.030230097405, 1.734663423950}},
    0.9440608762859234
  }
};

int setIIRlp4(struct iir sections[2], enum lp4_shape shape, double sample_rate_hz, double edge_hz){
  if (sections == NULL ||
      (unsigned)shape >= sizeof(lp4_prototypes) / sizeof(lp4_prototypes[0]) ||
      !isfinite(sample_rate_hz) ||
      !(edge_hz > 0.0 && edge_hz < 0.5 * sample_rate_hz))
    return -1;

  struct lp4_prototype const *prototype = &lp4_prototypes[shape];
  double const warped_edge = tanpi(edge_hz / sample_rate_hz);
  struct iir next[2] = {0};

  for (int i = 0; i < 2; i++) {
    struct lp4_section const *section = &prototype->sections[i];
    double const pole = warped_edge * section->pole_frequency;
    double const pole_sq = pole * pole;
    double const damping = pole / section->q;
    double const norm = 1.0 / (1.0 + damping + pole_sq);

    // Zero at infinity gives ratio_sq = 0 and a 1:2:1 numerator.
    double const pole_to_zero = section->pole_frequency / section->zero_frequency;
    double const ratio_sq = pole_to_zero * pole_to_zero;

    // Apply the overall DC gain once, in the first section.
    double const gain = i == 0 ? prototype->dc_gain : 1.0;

    next[i].order = 2;
    next[i].b[0] = (float)(gain * norm * (pole_sq + ratio_sq));
    next[i].b[1] = (float)(2.0 * gain * norm * (pole_sq - ratio_sq));
    next[i].b[2] = next[i].b[0];
    next[i].a[0] = 1.0f;
    next[i].a[1] = (float)(2.0 * norm * (pole_sq - 1.0));
    next[i].a[2] = (float)(norm * (1.0 - damping + pole_sq));

    // Check that both poles remain inside the unit circle after rounding.
    double const a1 = next[i].a[1];
    double const a2 = next[i].a[2];
    if (!(a2 < 1.0 && 1.0 + a1 + a2 > 0.0 && 1.0 - a1 + a2 > 0.0))
      return -1;
  }
  sections[0] = next[0];
  sections[1] = next[1];
  return 0;
}
