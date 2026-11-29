#include "dsp.h"

#include <math.h>
#include <stdio.h>

#include "src/system/audio/effects.h"
#include "src/system/audio/eq.h"
#include "src/system/audio/replaygain.h"

// See dsp.h.

// Up to eight channels: the decoders hand over as many as the file has, and
// ReplayGain and the fade apply to all of them (the stereo effects skip
// anything that is not two).
#define DSP_MAX_CHANNELS 8

static double pass[FX_PASS_FRAMES * DSP_MAX_CHANNELS];

// What one block goes through, worked out once at its start.
typedef struct {
	double gain; // ReplayGain, 1.0 for none
	bool eq, soundfield, crossfeed, mono, balance, fade;
} plan_t;

static bool plan_for(const dsp_block_t *b, plan_t *p) {
	if (b->rate <= 0 || b->channels <= 0 || b->channels > DSP_MAX_CHANNELS) {
		return false;
	}
	p->gain = b->replaygain ? replaygain_gain() : 1.0;
	p->eq = eq_dsp_prepare(b->channels, b->rate);
	p->soundfield = soundfield_dsp_active(b->channels);
	p->crossfeed = crossfeed_dsp_active(b->channels);
	p->mono = mono_dsp_active(b->channels);
	p->balance = balance_dsp_active(b->channels);
	p->fade = !(b->fade_from == 1.0 && b->fade_to == 1.0);
	return p->gain != 1.0 || p->eq || p->soundfield || p->crossfeed || p->mono || p->balance || p->fade;
}

void dsp_reset(void) { crossfeed_reset(); }

bool dsp_alters(const dsp_block_t *block) {
	plan_t p;
	return plan_for(block, &p);
}

int dsp_output_bits(int source_bits, bool replaygain) {
	if (source_bits > 16) {
		return 32;
	}
	if (effects_settings_alter() || (replaygain && replaygain_gain() != 1.0)) {
		return 32;
	}
	return 16;
}

// The chain over one pass of `n` frames already in `pass`, the first of them
// frame `first` of a block of `total`.
static void run_pass(const plan_t *p, const dsp_block_t *b, int n, int first, int total) {
	int ch = b->channels;
	int samples = n * ch;
	if (p->gain != 1.0) {
		for (int i = 0; i < samples; i++) {
			pass[i] *= p->gain;
		}
	}
	if (p->eq) {
		eq_dsp_run(pass, n, ch, b->rate);
	}
	if (p->soundfield) {
		soundfield_dsp_run(pass, n);
	}
	if (p->crossfeed) {
		crossfeed_dsp_run(pass, n, b->rate);
	}
	if (p->mono) {
		mono_dsp_run(pass, n);
	}
	if (p->balance) {
		balance_dsp_run(pass, n);
	}
	if (p->fade) {
		// A straight line from one end of the block to the other, frame by
		// frame, instead of one gain held for the whole block.
		double step = (b->fade_to - b->fade_from) / total;
		for (int i = 0; i < n; i++) {
			double g = b->fade_from + step * (first + i);
			for (int c = 0; c < ch; c++) {
				pass[i * ch + c] *= g;
			}
		}
	}
}

// The soft limiter at the end of the chain (A19): untouched up to -0.5 dBFS,
// and from there a tanh knee that bends everything above towards full scale
// without ever reaching it. Every effect is meant to stay under -0.5 dBFS on
// its own -- the equalisers' clip guard, ReplayGain's peak ceiling, the
// crossfeed's and soundfield's levels -- so ordinary music never gets here.
// What does is what those guards cannot see: peaks between the samples of a
// loud master that a treble boost turns into real samples over full scale
// (the bench's test signal clipped half of them). Rounded off here instead of
// cut flat at the clamp.
#define LIMIT_KNEE 0.94406087628592339 // -0.5 dBFS

static inline double soft_limit(double x) {
	if (x > LIMIT_KNEE) {
		return LIMIT_KNEE + (1.0 - LIMIT_KNEE) * tanh((x - LIMIT_KNEE) / (1.0 - LIMIT_KNEE));
	}
	if (x < -LIMIT_KNEE) {
		return -LIMIT_KNEE - (1.0 - LIMIT_KNEE) * tanh((-x - LIMIT_KNEE) / (1.0 - LIMIT_KNEE));
	}
	return x;
}

// Rounded to the nearest step and clamped: the one reduction of the chain.
static inline int32_t to_s32(double x) {
	double v = soft_limit(x) * 2147483648.0;
	if (v > 2147483647.0) {
		v = 2147483647.0;
	} else if (v < -2147483648.0) {
		v = -2147483648.0;
	}
	return (int32_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

static inline int32_t to_s24(double x) {
	double v = soft_limit(x) * 8388608.0;
	if (v > 8388607.0) {
		v = 8388607.0;
	} else if (v < -8388608.0) {
		v = -8388608.0;
	}
	return (int32_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

// TPDF dither for the 16-bit exit: the difference of two uniform values, a
// triangle one step either side, added before rounding. It turns the rounding
// error into a steady noise floor (about -98 dBFS) that no longer follows the
// music -- undithered, a quiet passage or a fade comes out as distortion.
static uint32_t dither_state = 0x9e3779b9u;

static inline double dither(void) {
	uint32_t x = dither_state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	uint32_t y = x;
	y ^= y << 13;
	y ^= y >> 17;
	y ^= y << 5;
	dither_state = y;
	return ((double)x - (double)y) * (1.0 / 4294967296.0);
}

static inline int16_t to_s16(double x) {
	double v = soft_limit(x) * 32768.0 + dither();
	if (v > 32767.0) {
		v = 32767.0;
	} else if (v < -32768.0) {
		v = -32768.0;
	}
	return (int16_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

void dsp_process_s16(int16_t *frames, int frame_count, const dsp_block_t *block) {
	plan_t p;
	if (!frames || frame_count <= 0 || !plan_for(block, &p)) {
		return;
	}
	int ch = block->channels;
	for (int done = 0; done < frame_count; done += FX_PASS_FRAMES) {
		int n = frame_count - done < FX_PASS_FRAMES ? frame_count - done : FX_PASS_FRAMES;
		int16_t *io = frames + (size_t)done * ch;
		for (int i = 0; i < n * ch; i++) {
			pass[i] = io[i] * (1.0 / 32768.0);
		}
		run_pass(&p, block, n, done, frame_count);
		for (int i = 0; i < n * ch; i++) {
			io[i] = to_s16(pass[i]);
		}
	}
}

void dsp_process_s32(int32_t *frames, int frame_count, const dsp_block_t *block) {
	plan_t p;
	if (!frames || frame_count <= 0 || !plan_for(block, &p)) {
		return;
	}
	int ch = block->channels;
	for (int done = 0; done < frame_count; done += FX_PASS_FRAMES) {
		int n = frame_count - done < FX_PASS_FRAMES ? frame_count - done : FX_PASS_FRAMES;
		int32_t *io = frames + (size_t)done * ch;
		for (int i = 0; i < n * ch; i++) {
			pass[i] = io[i] * (1.0 / 2147483648.0);
		}
		run_pass(&p, block, n, done, frame_count);
		for (int i = 0; i < n * ch; i++) {
			io[i] = to_s32(pass[i]);
		}
	}
}

void dsp_process_f32_to_s32(const float *in, int32_t *out, int frame_count, const dsp_block_t *block) {
	if (!in || !out || frame_count <= 0 || block->channels <= 0) {
		return;
	}
	plan_t p;
	bool alters = plan_for(block, &p);
	int ch = block->channels;
	if (!alters) {
		// Nothing to do but turn the floats into samples, the way any S32
		// read would: rounded, and clamped here at full scale.
		for (long i = 0; i < (long)frame_count * ch; i++) {
			double v = in[i] * 2147483648.0;
			if (v > 2147483647.0) {
				v = 2147483647.0;
			} else if (v < -2147483648.0) {
				v = -2147483648.0;
			}
			out[i] = (int32_t)(v >= 0 ? v + 0.5 : v - 0.5);
		}
		return;
	}
	for (int done = 0; done < frame_count; done += FX_PASS_FRAMES) {
		int n = frame_count - done < FX_PASS_FRAMES ? frame_count - done : FX_PASS_FRAMES;
		const float *src = in + (size_t)done * ch;
		int32_t *dst = out + (size_t)done * ch;
		for (int i = 0; i < n * ch; i++) {
			pass[i] = src[i];
		}
		run_pass(&p, block, n, done, frame_count);
		for (int i = 0; i < n * ch; i++) {
			dst[i] = to_s32(pass[i]);
		}
	}
}

void dsp_process_s24_3le(unsigned char *frames, int frame_count, const dsp_block_t *block) {
	plan_t p;
	if (!frames || frame_count <= 0 || !plan_for(block, &p)) {
		return;
	}
	int ch = block->channels;
	for (int done = 0; done < frame_count; done += FX_PASS_FRAMES) {
		int n = frame_count - done < FX_PASS_FRAMES ? frame_count - done : FX_PASS_FRAMES;
		unsigned char *io = frames + (size_t)done * ch * 3;
		for (int i = 0; i < n * ch; i++) {
			const unsigned char *b = io + i * 3;
			int32_t v = (int32_t)((uint32_t)b[0] << 8 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 24) / 256;
			pass[i] = v * (1.0 / 8388608.0);
		}
		run_pass(&p, block, n, done, frame_count);
		for (int i = 0; i < n * ch; i++) {
			int32_t v = to_s24(pass[i]);
			unsigned char *b = io + i * 3;
			b[0] = (unsigned char)v;
			b[1] = (unsigned char)(v >> 8);
			b[2] = (unsigned char)(v >> 16);
		}
	}
}

// ---------------------------------------------------------------------------
// The fade
// ---------------------------------------------------------------------------

static volatile bool fade_on;
static volatile int fade_secs = 3;

void dsp_fade_set(bool enabled, int seconds) {
	if (seconds < 1) {
		seconds = 1;
	}
	if (seconds > 12) {
		seconds = 12;
	}
	fade_on = enabled;
	fade_secs = seconds;
	fprintf(stderr, "audio: fade %s (%d s)\n", enabled ? "on" : "off", seconds);
}

bool dsp_fade_enabled(void) { return fade_on; }

// The curve is even in decibels (A15): over the fade the level falls by the
// same number of dB every second, 40 dB in all, and the last hundredth is
// taken off in a straight line so it ends in silence rather than at -40 dB.
// Halfway through a fade the music is at -20 dB. A straight line in amplitude,
// as it was up to 1.3.0.7, sits at -6 dB halfway and drops the last 20 dB
// in the final tenth of the fade.
#define FADE_RANGE_DB 40.0

static double fade_shape(double t) {
	if (t <= 0.0) {
		return 0.0;
	}
	if (t >= 1.0) {
		return 1.0;
	}
	double floor = pow(10.0, -FADE_RANGE_DB / 20.0);
	return (pow(10.0, FADE_RANGE_DB * (t - 1.0) / 20.0) - floor) / (1.0 - floor);
}

double dsp_fade_gain(double pos_secs, double total_secs) {
	if (!fade_on) {
		return 1.0;
	}
	double span = (double)fade_secs;
	double t = 1.0; // how far out of the fade: 0 at silence, 1 at full level
	if (pos_secs < span) {
		double in = pos_secs > 0 ? pos_secs / span : 0.0;
		t = in < t ? in : t;
	}
	if (total_secs > span * 2 && pos_secs > total_secs - span) {
		double left = total_secs - pos_secs;
		double out = left > 0 ? left / span : 0.0;
		t = out < t ? out : t;
	}
	return fade_shape(t);
}
