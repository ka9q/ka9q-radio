// Written by Google, untested
#include <complex.h>
#include <math.h>
#include <fftw3.h>
#include <string.h>
#include <stdatomic.h>
#include <assert.h>
#include "ka9q-math.h"
#include "iir.h"
#include "subaudible.h"


#define FS_IN       48000
#define FS_DECIM    1200
#define DECIM_STEP  24      // 20 ms @ 1200 Hz
#define PL_WIN_N    216     // 180 ms @ 1200 Hz
#define PL_FFT_N    8192    // 0.14648 Hz/bin
#define DCS_WIN_N   205     // 170.83 ms (~1 full 23-bit cycle @ 134.4 bps)
#define DCS_BITRATE 134.4f

// 2-pole Butterworth LPF: fs = 4800 Hz, fc = 280 Hz, Q = 0.70710678
static const float B0 = 0.02680216f;
static const float B1 = 0.05360432f;
static const float B2 = 0.02680216f;
static const float A1 = -1.49123318f;
static const float A2 = 0.59844182f;

// 51 Standard TIA/EIA + NATO (150.0 Hz) CTCSS tones
static const float PL_tones[] = {
     67.0f,  69.3f,  71.9f,  74.4f,  77.0f,  79.7f,  82.5f,  85.4f,  88.5f,  91.5f,
     94.8f,  97.4f, 100.0f, 103.5f, 107.2f, 110.9f, 114.8f, 118.8f, 123.0f, 127.3f,
    131.8f, 136.5f, 141.3f, 146.2f, 150.0f, 151.4f, 156.7f, 159.8f, 162.2f, 165.5f,
    167.9f, 171.3f, 173.8f, 177.3f, 179.9f, 183.5f, 186.2f, 189.9f, 192.8f, 196.6f,
    199.5f, 203.5f, 206.5f, 210.7f, 218.1f, 225.7f, 229.1f, 233.6f, 241.8f, 250.3f,
    254.1f
};
#define NUM_PL_TONES ((int)(sizeof PL_tones / sizeof PL_tones[0]))

// 104 Standard DCS octal codes (stored as octal literals, printed with %03o)
static const uint16_t DCS_codes[] = {
    0023, 0025, 0026, 0031, 0032, 0036, 0043, 0047, 0051, 0053, 0054, 0065, 0071,
    0072, 0073, 0074, 0114, 0115, 0116, 0122, 0125, 0131, 0132, 0134, 0143, 0145,
    0152, 0155, 0156, 0162, 0165, 0172, 0174, 0205, 0212, 0223, 0225, 0226, 0243,
    0244, 0245, 0246, 0251, 0252, 0255, 0261, 0263, 0265, 0266, 0271, 0274, 0306,
    0311, 0315, 0325, 0331, 0332, 0343, 0346, 0351, 0356, 0364, 0365, 0371, 0411,
    0412, 0413, 0423, 0431, 0432, 0445, 0446, 0452, 0454, 0455, 0462, 0464, 0465,
    0466, 0503, 0506, 0516, 0523, 0526, 0532, 0546, 0565, 0606, 0612, 0624, 0627,
    0631, 0632, 0654, 0662, 0664, 0703, 0712, 0723, 0731, 0732, 0734, 0743, 0754
};
#define NUM_DCS_CODES ((int)(sizeof DCS_codes / sizeof DCS_codes[0]))

// Shared FFTW buffers & plans (safe to reuse sequentially in monitor's audio loop)
static fftwf_plan Plan_pl_r2c;
static fftwf_plan Plan_dcs_r2c;
static fftwf_plan Plan_dcs_c2r;

// Precomputed conjugate spectra & RMS norms for all 104 DCS templates
struct code {
  float complex conj[DCS_WIN_N / 2 + 1];
  float rms;
} DCS_ref[NUM_DCS_CODES];

// Encode 9-bit octal DCS code into 23-bit Golay (23,12) codeword
// Generator polynomial: g(x) = x^11 + x^9 + x^7 + x^6 + x^5 + x + 1 (0xAE3)
static uint32_t dcs_golay_encode(uint16_t const octal_code) {
  // 12-bit data word: 9 code bits (LSB first) + 3 fixed marker bits (100 -> bit 11 = 1)
  uint32_t const data = (octal_code & 0x1FFu) | (1u << 11);
  uint32_t reg = data;
  for (int i = 0; i < 12; i++) {
    if (reg & 1u)
      reg ^= 0xAE3u;
    reg >>= 1;
  }
  return data | (reg << 12); // 23-bit word, transmitted LSB (bit 0) first
}

void subaudible_init(void) {
  float *pl_in = fftwf_alloc_real(PL_FFT_N);
  float complex *pl_out = fftwf_alloc_complex(PL_FFT_N / 2 + 1);
  assert(pl_in != NULL && pl_out != NULL);
  Plan_pl_r2c = fftwf_plan_dft_r2c_1d(PL_FFT_N, pl_in, pl_out, FFTW_MEASURE);
  fftwf_free(pl_in);
  pl_in = NULL;
  fftwf_free(pl_out);
  pl_out = NULL;

  float *dcs_in = fftwf_alloc_real(DCS_WIN_N);
  float complex *dcs_spec = fftwf_alloc_complex(DCS_WIN_N / 2 + 1);
  assert(dcs_in != NULL && dcs_spec != NULL);
  Plan_dcs_r2c = fftwf_plan_dft_r2c_1d(DCS_WIN_N, dcs_in, dcs_spec, FFTW_MEASURE);

  float complex *dcs_prod = fftwf_alloc_complex(DCS_WIN_N / 2 + 1);
  float *dcs_corr = fftwf_alloc_real(DCS_WIN_N);
  assert(dcs_prod != NULL && dcs_corr != NULL);
  Plan_dcs_c2r = fftwf_plan_dft_c2r_1d(DCS_WIN_N, dcs_prod, dcs_corr, FFTW_MEASURE);
  fftwf_free(dcs_prod);
  dcs_prod = NULL;
  fftwf_free(dcs_corr);
  dcs_corr = NULL;

  // Pre-render each DCS template through the exact same Butterworth filter
  for (int code = 0; code < NUM_DCS_CODES; code++) {
    uint32_t const cw = dcs_golay_encode(DCS_codes[code]);
    float z1 = 0.0f, z2 = 0.0f;

    // Run 4 full cycles at 4.8 kHz through the biquad so IIR reaches steady state
    int const total_4k8 = DCS_WIN_N * 4 * 4;
    int const last_cycle_start = DCS_WIN_N * 4 * 3;
    int out_idx = 0;

    for (int n = 0; n < total_4k8; n++) {
      float const t_sec = (float)(n % (DCS_WIN_N * 4)) / 4800.0f;
      int const bit_idx = ((int)floorf(t_sec * DCS_BITRATE)) % 23;
      float const raw = ((cw >> bit_idx) & 1u) ? 1.0f : -1.0f;

      float const y = B0 * raw + z1;
      z1 = B1 * raw - A1 * y + z2;
      z2 = B2 * raw - A2 * y;

      if (n >= last_cycle_start && ((n - last_cycle_start) % 4) == 3) {
	if (out_idx < DCS_WIN_N)
	  dcs_in[out_idx++] = y;
      }
    }
    // Remove residual DC and compute template RMS energy
    float sum = 0.0f;
    for (int i = 0; i < DCS_WIN_N; i++)
      sum += dcs_in[i];
    float const mean = sum / DCS_WIN_N;

    float energy = 0.0f;
    for (int i = 0; i < DCS_WIN_N; i++) {
      dcs_in[i] -= mean;
      energy += dcs_in[i] * dcs_in[i];
    }
    DCS_ref[code].rms = sqrtf(energy);
    // Compute forward FFT and store conjugated template spectrum
    fftwf_execute_dft_r2c(Plan_dcs_r2c,dcs_in,dcs_spec);
    for (int k = 0; k < DCS_WIN_N / 2 + 1; k++) {
      DCS_ref[code].conj[k] = conjf(dcs_spec[k]);
    }
  }
  fftwf_free(dcs_spec); dcs_spec = NULL;
  fftwf_free(dcs_in); dcs_in = NULL;
}

void subaudible_cleanup(void) {
  // should probably be in a mutex
  fftwf_destroy_plan(Plan_pl_r2c);
  fftwf_destroy_plan(Plan_dcs_r2c);
  fftwf_destroy_plan(Plan_dcs_c2r);
}

bool subaudible_process_20ms(struct subaudible_state *st,
                             const float * restrict pcm, // must be 960 samples
                             struct subaudible_result *out) {
  // 1. 40:1 decimation (48 kHz -> 1200 Hz) via 10:1 boxcar + 280 Hz Butterworth + 4:1 drop
  if(sp->decimate == 0)
    sp->decimate = 5; // default to 24 ks/s, what ka9q-radio usually uses for NBFM
  float z1 = st->z1, z2 = st->z2;
  for (int i = 0; i < DECIM_STEP; i++) {
    float y_dec = 0.0f;
    for (int j = 0; j < 4; j++) {
      float x = 0.0f;
      for (int k = 0; k < sp->decimate; k++)
	x += *pcm++;
      x /= sp->decimate;
      float const y = B0 * x + z1;
      z1 = B1 * x - A1 * y + z2;
      z2 = B2 * x - A2 * y;
      y_dec = y;
    }
    st->ring[st->ring_idx] = y_dec;
    st->ring_idx = (st->ring_idx + 1) % PL_WIN_N;
  }
  st->z1 = z1;
  st->z2 = z2;
  if (st->samples_filled < PL_WIN_N) {
    st->samples_filled += DECIM_STEP;
    if (st->samples_filled < PL_WIN_N)
      return false;
  }
  // 2. Unwrap 216-sample ring buffer & compute AC time-domain energy
  float buf[PL_WIN_N];
  float sum = 0.0f;
  for (int i = 0; i < PL_WIN_N; i++) {
    float const v = st->ring[(st->ring_idx + i) % PL_WIN_N];
    buf[i] = v;
    sum += v;
  }
  float const mean = sum / PL_WIN_N;
  float e_ac = 0.0f;
  for (int i = 0; i < PL_WIN_N; i++) {
    buf[i] -= mean;
    e_ac += buf[i] * buf[i];
  }
  struct subaudible_result res = { .mode = SUBAUDIBLE_NONE };
  // Ignore pure silence / noise floor
  if (e_ac <= 1e-8f)
    goto done;

  // First look for a CTCSS tone with a zero-padded 8192-pt RFFT
  float *pl_in  = fftwf_alloc_real(PL_FFT_N);
  memcpy(pl_in, buf, PL_WIN_N * sizeof *pl_in);
  memset(pl_in + PL_WIN_N, 0, (PL_FFT_N - PL_WIN_N) * sizeof *pl_in);
  float complex *pl_out = fftwf_alloc_complex(PL_FFT_N / 2 + 1);
  fftwf_execute_dft_r2c(Plan_pl_r2c,pl_in,pl_out);
  fftwf_free(pl_in);
  pl_in = NULL;

  // Search 65 Hz to 260 Hz (bins 443 to 1775)
  int const bin_lo = (int)floorf(65.0f * PL_FFT_N / FS_DECIM);
  int const bin_hi = (int)ceilf(260.0f * PL_FFT_N / FS_DECIM);
  int best_bin = -1;
  float best_mag2 = 0.0f;
  for (int k = bin_lo; k <= bin_hi; k++) {
    float const m2 = cnrmf(pl_out[k]);
    if (m2 > best_mag2) {
      best_mag2 = m2;
      best_bin = k;
    }
  }
  fftwf_free(pl_out);
  pl_out = NULL;
  assert(best_bin >= 0 && best_mag2 > 0.0f); // Must be SOME energy in the best tone
  // Single-tone purity ratio: 2 * |X[k]|^2 / (M * E_ac) approaches 1.0 for pure sine
  float const pl_purity = (2.0f * best_mag2) / ((float)PL_WIN_N * e_ac);
  if (pl_purity > 0.72f) {
    float const est_hz = (float)best_bin * (float)FS_DECIM / (float)PL_FFT_N;
    // Snap to nearest of the 51 tones within +/- 0.65 Hz (resolves 150.0 vs 151.4)
    float min_diff = 0.65f;
    int matched_idx = -1;
    for (int t = 0; t < NUM_PL_TONES; t++) {
      float d = fabsf(est_hz - PL_tones[t]);
      if (d < min_diff) {
	min_diff = d;
	matched_idx = t;
      }
    }
    if (matched_idx >= 0) {
      res.mode = SUBAUDIBLE_PL;
      res.pl_hz = PL_tones[matched_idx];
      res.confidence = pl_purity;
      goto done; // Found a PL tone, we're done
    }
  }
  float *dcs_in = fftwf_alloc_real(DCS_WIN_N);
  // --- Branch B: DCS (205-pt Circular Fast Convolution) ---
  // Take latest 205 samples (170.83 ms = 1 exact 23-bit period)
  // Find mean value - must be subtracted because we're zero-padding
  float dcs_sum = 0.0f;
  for (int i = 0; i < DCS_WIN_N; i++) {
    dcs_in[i] = buf[(PL_WIN_N - DCS_WIN_N) + i];
    dcs_sum += dcs_in[i];
  }
  float const dcs_mean = dcs_sum / DCS_WIN_N;
  // Remove mean, compute energy in buffer
  float dcs_e = 0.0f;
  for (int i = 0; i < DCS_WIN_N; i++) {
    dcs_in[i] -= dcs_mean;
    dcs_e += cnrmf(dcs_in[i]);
  }
  float const sig_rms = sqrtf(dcs_e);
  if (sig_rms < 1e-4f){
    fftwf_free(dcs_in);
    dcs_in = NULL;
    goto done; // Not enough energy for a DCS signal
  }
  float complex *dcs_spec = fftwf_alloc_complex(DCS_WIN_N / 2 + 1);
  fftwf_execute_dft_r2c(Plan_dcs_r2c,dcs_in,dcs_spec);
  fftwf_free(dcs_in);
  dcs_in = NULL;
  dcs_spec[0] = 0.0f; // Ensure zero DC
  float best_norm_corr = 0.68f; // Normalized correlation threshold
  int best_code_idx = -1;
  bool best_inv = false;
  float const scale = 1.0f / (float)DCS_WIN_N;
  float complex *dcs_prod = fftwf_alloc_complex(DCS_WIN_N / 2 + 1);
  float *dcs_corr = fftwf_alloc_real(DCS_WIN_N);
  for (int code = 0; code < NUM_DCS_CODES; code++) {
    // Convolution in time is multiplication in frequency
    for (int k = 0; k < DCS_WIN_N / 2 + 1; k++)
      dcs_prod[k] = dcs_spec[k] * DCS_ref[code].conj[k];

    // Back to time domain, look for correlation peak
    fftwf_execute_dft_c2r(Plan_dcs_c2r,dcs_prod,dcs_corr);
    float const denom = sig_rms * DCS_ref[code].rms;
    for (int n = 0; n < DCS_WIN_N; n++) {
      float const rho = (dcs_corr[n] * scale) / denom;
      float const arho = fabsf(rho);
      if (arho > best_norm_corr) {
	best_norm_corr = arho;
	best_code_idx = code;
	best_inv = (rho < 0.0f); // Correlations negative for inverted codes
      }
    }
  }
  fftwf_free(dcs_corr);
  dcs_corr = NULL;
  fftwf_free(dcs_prod);
  dcs_prod = NULL;
  fftwf_free(dcs_spec);
  dcs_spec = NULL;
  if (best_code_idx >= 0) {
    res.mode = SUBAUDIBLE_DCS;
    res.dcs_code = DCS_codes[best_code_idx];
    res.dcs_inverted = best_inv;
    res.confidence = best_norm_corr;
  }
 done:;

  bool const changed = (res.mode != st->current.mode) ||
    (res.mode == SUBAUDIBLE_PL && res.pl_hz != st->current.pl_hz) ||
    (res.mode == SUBAUDIBLE_DCS && (res.dcs_code != st->current.dcs_code ||
				    res.dcs_inverted != st->current.dcs_inverted));
  st->current = res;
  if (out) *out = res;
  return changed;
}
