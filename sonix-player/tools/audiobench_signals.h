// Test signals for the audio bench (tools/audiobench.c), made by code so the
// bench needs no files: every sample is a function of its index, so any
// stretch of any signal can be produced again exactly.
//
//   sine       one tone, at a level in dBFS (0 = peak at full scale)
//   multitone  31 tones a third of an octave apart, 20 Hz to 20 kHz, whose
//              summed peak cannot pass the level asked for
//   sweep      logarithmic, 20 Hz to 20 kHz over the signal's length
//   noise      white, Gaussian, its RMS at the level asked for (clamped at
//              full scale: at 0 dBFS a few per cent of the samples sit there)
//   silence    zeros
//   isp        a quarter of the sample rate, 45 degrees off the sample grid:
//              every sample at the level asked for, the waveform between them
//              3 dB higher -- the inter-sample peak a filter can turn into a
//              sample over full scale
//
// The right channel is the left one, its negative, or another tone.
//
// Levels are dBFS of the peak: a sine at 0 dBFS touches full scale. Noise
// figures elsewhere in the bench are RMS against that same full scale, the
// convention of the earlier simulations (sonix-medidas/eq-precision).

#ifndef AUDIOBENCH_SIGNALS_H
#define AUDIOBENCH_SIGNALS_H

#include <math.h>
#include <stdint.h>

typedef enum {
	SIG_SINE,
	SIG_MULTITONE,
	SIG_SWEEP,
	SIG_NOISE,
	SIG_SILENCE,
	SIG_ISP,
} sig_kind_t;

typedef enum {
	SIG_RIGHT_SAME,	  // the same signal on both channels: a mono source
	SIG_RIGHT_INVERT, // the left one upside down: all side, no mid
	SIG_RIGHT_TONE,	  // a sine of its own at right_hz, same level
	SIG_RIGHT_NOISE,  // noise uncorrelated with the left (noise signals only)
} sig_right_t;

typedef struct {
	sig_kind_t kind;
	double hz;		 // sine
	double dbfs;	 // level, see above
	double seconds;	 // the sweep's length
	sig_right_t right;
	double right_hz; // SIG_RIGHT_TONE
} sig_t;

#define SIG_MULTITONE_COUNT 31

static inline double sig_amplitude(double dbfs) { return pow(10.0, dbfs / 20.0); }

// SplitMix64: a well-mixed 64-bit value from any index, so noise has random
// access like every other signal.
static inline uint64_t sig_mix(uint64_t x) {
	x += 0x9e3779b97f4a7c15ull;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
	return x ^ (x >> 31);
}

// A standard normal value for sample n of stream `stream` (Box-Muller).
static inline double sig_gauss(uint64_t n, uint64_t stream) {
	uint64_t a = sig_mix(n * 2 + stream * 0x100000000ull);
	uint64_t b = sig_mix(n * 2 + 1 + stream * 0x100000000ull);
	double u1 = ((double)(a >> 11) + 1.0) / 9007199254740993.0; // (0, 1]
	double u2 = (double)(b >> 11) / 9007199254740992.0;
	return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

static inline double sig_tone(double hz, long n, int rate) { return sin(2.0 * M_PI * hz * (double)n / rate); }

// One sample of the left channel (or of the right, `ch` 1), in [-1, 1].
static inline double sig_value(const sig_t *s, int ch, long n, int rate) {
	if (ch == 1 && s->right == SIG_RIGHT_TONE) {
		return sig_amplitude(s->dbfs) * sig_tone(s->right_hz, n, rate);
	}
	double sign = (ch == 1 && s->right == SIG_RIGHT_INVERT) ? -1.0 : 1.0;
	double a = sig_amplitude(s->dbfs);
	double v = 0.0;
	switch (s->kind) {
	case SIG_SINE:
		v = a * sig_tone(s->hz, n, rate);
		break;
	case SIG_MULTITONE: {
		// Tones on the one-third-octave grid from 20 Hz, phases spread by
		// Newman's rule so the peak sits well under the bound.
		for (int k = 0; k < SIG_MULTITONE_COUNT; k++) {
			double hz = 20.0 * pow(2.0, k / 3.0);
			if (hz * 2.0 >= rate) {
				break;
			}
			double phase = M_PI * k * k / SIG_MULTITONE_COUNT;
			v += sin(2.0 * M_PI * hz * (double)n / rate + phase);
		}
		v *= a / SIG_MULTITONE_COUNT;
		break;
	}
	case SIG_SWEEP: {
		double t = (double)n / rate;
		double len = s->seconds > 0 ? s->seconds : 1.0;
		double k = log(20000.0 / 20.0);
		v = a * sin(2.0 * M_PI * 20.0 * len / k * (exp(t / len * k) - 1.0));
		break;
	}
	case SIG_NOISE: {
		uint64_t stream = (ch == 1 && s->right == SIG_RIGHT_NOISE) ? 1 : 0;
		v = a * sig_gauss((uint64_t)n, stream);
		break;
	}
	case SIG_SILENCE:
		v = 0.0;
		break;
	case SIG_ISP:
		// Samples at +-a, the sine through them at a * sqrt(2).
		v = a * M_SQRT2 * sin(M_PI / 2.0 * (double)n + M_PI / 4.0);
		break;
	}
	v *= sign;
	if (v > 1.0) {
		v = 1.0;
	} else if (v < -1.0) {
		v = -1.0;
	}
	return v;
}

// Rounded to the nearest step of a format, clamped to its range.
static inline int16_t sig_to_s16(double v) {
	double x = floor(v * 32768.0 + 0.5);
	if (x > 32767.0) {
		x = 32767.0;
	} else if (x < -32768.0) {
		x = -32768.0;
	}
	return (int16_t)x;
}

// 24 bits left-justified in 32, the way every 24-bit source reaches the chain.
static inline int32_t sig_to_s24_in_32(double v) {
	double x = floor(v * 8388608.0 + 0.5);
	if (x > 8388607.0) {
		x = 8388607.0;
	} else if (x < -8388608.0) {
		x = -8388608.0;
	}
	return (int32_t)x * 256;
}

static inline void sig_fill_s16(const sig_t *s, int16_t *out, long frames, int channels, int rate, long first) {
	for (long i = 0; i < frames; i++) {
		for (int c = 0; c < channels; c++) {
			out[i * channels + c] = sig_to_s16(sig_value(s, c, first + i, rate));
		}
	}
}

static inline void sig_fill_s32(const sig_t *s, int32_t *out, long frames, int channels, int rate, long first) {
	for (long i = 0; i < frames; i++) {
		for (int c = 0; c < channels; c++) {
			out[i * channels + c] = sig_to_s24_in_32(sig_value(s, c, first + i, rate));
		}
	}
}

#endif // AUDIOBENCH_SIGNALS_H
