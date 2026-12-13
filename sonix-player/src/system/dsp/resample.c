#include "resample.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// See resample.h.

#define REJECTION_DB 100.0
#define MAX_TAPS 512
#define MAX_TABLE (256 * 1024) // doubles: 2 MB at most for the coefficients

struct resampler {
	int channels;
	int up, down; // out_rate / in_rate reduced: `up` phases, `down` phases a step
	int taps;	  // coefficients a phase, a multiple of 2
	double *h;	  // [phase][tap], each phase's taps reversed in time (newest first)
	double *x;	  // per channel: taps - 1 of history, then the block, as doubles
	int x_capacity; // frames, per channel
	int phase;		// of the next output, 0 .. up - 1
	long index;		// of the next output's newest input sample, from the block's first
};

static long gcd(long a, long b) {
	while (b) {
		long t = a % b;
		a = b;
		b = t;
	}
	return a;
}

// Zeroth-order modified Bessel function, for the Kaiser window.
static double bessel_i0(double x) {
	double sum = 1, term = 1;
	for (int k = 1; k < 64; k++) {
		term *= (x / (2.0 * k)) * (x / (2.0 * k));
		sum += term;
		if (term < sum * 1e-17) {
			break;
		}
	}
	return sum;
}

resampler_t *resample_open(int channels, int in_rate, int out_rate) {
	if (channels < 1 || channels > 2 || in_rate < 8000 || in_rate > 768000 || out_rate < 8000 || out_rate > 768000 ||
		in_rate == out_rate) {
		return NULL;
	}
	long g = gcd(in_rate, out_rate);
	int up = (int)(out_rate / g), down = (int)(in_rate / g);
	if (up > RESAMPLE_MAX_PHASES) {
		return NULL;
	}

	// Flat to 20 kHz, or to 0.45 of the lower rate where that is less; the
	// stopband starts as far above that rate's Nyquist as the passband ends
	// below it, so the transition folds over into what is above 20 kHz.
	double low = in_rate < out_rate ? in_rate : out_rate;
	double pass = 20000.0 < 0.4535 * low ? 20000.0 : 0.4535 * low;
	double stop = low - pass;
	double cutoff = (pass + stop) / 2.0; // = low / 2
	// Kaiser's estimate of the length for that transition, in input samples.
	double width = (stop - pass) / in_rate;
	int taps = (int)ceil((REJECTION_DB - 7.95) / (2.285 * 2.0 * M_PI * width));
	taps = (taps + 1) & ~1;
	if (taps < 8) {
		taps = 8;
	}
	if (taps > MAX_TAPS || (long)taps * up > MAX_TABLE) {
		return NULL;
	}

	resampler_t *r = calloc(1, sizeof(*r));
	if (!r) {
		return NULL;
	}
	r->channels = channels;
	r->up = up;
	r->down = down;
	r->taps = taps;
	r->h = malloc(sizeof(double) * (size_t)taps * (size_t)up);
	r->x_capacity = taps - 1 + 8192;
	r->x = calloc((size_t)r->x_capacity * (size_t)channels, sizeof(double));
	if (!r->h || !r->x) {
		resample_close(r);
		return NULL;
	}

	// The prototype at up x in_rate: taps x up coefficients of a windowed sinc
	// with its cut at `cutoff`, and a gain of `up` so each phase sums to one.
	double beta = 0.1102 * (REJECTION_DB - 8.7);
	double norm = bessel_i0(beta);
	long n = (long)taps * up;
	double centre = (n - 1) / 2.0;
	double fc = cutoff / ((double)in_rate * up); // of the prototype's rate
	for (int p = 0; p < up; p++) {
		for (int k = 0; k < taps; k++) {
			long i = (long)k * up + p;
			double t = i - centre;
			double sinc = t == 0 ? 2.0 * fc : sin(2.0 * M_PI * fc * t) / (M_PI * t);
			double w = (double)(i - centre) / (centre > 0 ? centre : 1);
			double win = bessel_i0(beta * sqrt(fmax(0.0, 1.0 - w * w))) / norm;
			// Newest sample first: tap k of phase p multiplies the sample k
			// back from the output's position.
			r->h[(size_t)p * taps + (taps - 1 - k)] = sinc * win * up;
		}
	}
	resample_reset(r);
	return r;
}

void resample_close(resampler_t *r) {
	if (!r) {
		return;
	}
	free(r->h);
	free(r->x);
	free(r);
}

void resample_reset(resampler_t *r) {
	if (!r) {
		return;
	}
	memset(r->x, 0, sizeof(double) * (size_t)r->x_capacity * (size_t)r->channels);
	r->phase = 0;
	r->index = 0;
}

int resample_max_out(const resampler_t *r, int in_frames) {
	return (int)(((long)in_frames * r->up) / r->down) + 2;
}

int resample_taps(const resampler_t *r) { return r ? r->taps : 0; }
int resample_phases(const resampler_t *r) { return r ? r->up : 0; }

// One channel's line: taps - 1 frames of history, then the block.
static double *line(const resampler_t *r, int c) { return r->x + (size_t)c * (size_t)r->x_capacity; }

int resample_s32(resampler_t *r, const int32_t *in, int in_frames, int32_t *out) {
	if (!r || !in || !out || in_frames <= 0) {
		return 0;
	}
	int written = 0;
	int hist = r->taps - 1;
	int room = r->x_capacity - hist;
	for (int done = 0; done < in_frames;) {
		int n = in_frames - done < room ? in_frames - done : room;
		for (int c = 0; c < r->channels; c++) {
			double *x = line(r, c);
			for (int i = 0; i < n; i++) {
				x[hist + i] = in[(size_t)(done + i) * r->channels + c] * (1.0 / 2147483648.0);
			}
		}
		// Every output whose newest sample is in this block.
		while (r->index < n) {
			const double *h = r->h + (size_t)r->phase * r->taps;
			if (r->channels == 2) {
				// Both channels in one walk of the phase: four independent sums,
				// which keep the FPU's pipeline busy where two per channel left
				// it waiting on each result. Measured on the X1600 for 44.1 ->
				// 48 kHz: 9.1 % of the core one channel at a time, 6.7 % like
				// this, 10 % with eight sums (they no longer fit the 16 double
				// registers).
				const double *xl = line(r, 0) + r->index;
				const double *xr = line(r, 1) + r->index;
				double al = 0, bl = 0, ar = 0, br = 0;
				for (int k = 0; k < r->taps; k += 2) {
					double h0 = h[k], h1 = h[k + 1];
					al += h0 * xl[k];
					ar += h0 * xr[k];
					bl += h1 * xl[k + 1];
					br += h1 * xr[k + 1];
				}
				double v[2] = {(al + bl) * 2147483648.0, (ar + br) * 2147483648.0};
				for (int c = 0; c < 2; c++) {
					double w = v[c] > 2147483647.0 ? 2147483647.0 : v[c] < -2147483648.0 ? -2147483648.0 : v[c];
					out[(size_t)written * 2 + c] = (int32_t)(w >= 0 ? w + 0.5 : w - 0.5);
				}
				written++;
				r->phase += r->down;
				r->index += r->phase / r->up;
				r->phase %= r->up;
				continue;
			}
			for (int c = 0; c < r->channels; c++) {
				// The `taps` samples ending at the newest, oldest first, against
				// the reversed phase: two sums, so the FPU has two chains.
				const double *x = line(r, c) + r->index;
				double a = 0, b = 0;
				for (int k = 0; k < r->taps; k += 2) {
					a += h[k] * x[k];
					b += h[k + 1] * x[k + 1];
				}
				double v = (a + b) * 2147483648.0;
				if (v > 2147483647.0) {
					v = 2147483647.0;
				} else if (v < -2147483648.0) {
					v = -2147483648.0;
				}
				out[(size_t)written * r->channels + c] = (int32_t)(v >= 0 ? v + 0.5 : v - 0.5);
			}
			written++;
			r->phase += r->down;
			r->index += r->phase / r->up;
			r->phase %= r->up;
		}
		// The last taps - 1 samples become the next block's history.
		for (int c = 0; c < r->channels; c++) {
			double *x = line(r, c);
			memmove(x, x + n, sizeof(double) * (size_t)hist);
		}
		r->index -= n;
		done += n;
	}
	return written;
}
