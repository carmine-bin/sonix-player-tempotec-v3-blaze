#include "downmix.h"

// See downmix.h.

#define M3 0.70710678118654752 // -3 dB
#define M6 0.5				   // -6 dB

// Left and right coefficients of each source channel, before normalisation,
// for 3 to 8 channels in SMPTE order.
static const double MIX[DOWNMIX_MAX_CHANNELS + 1][DOWNMIX_MAX_CHANNELS][2] = {
	[3] = {{1, 0}, {0, 1}, {M3, M3}},						   // FL FR FC
	[4] = {{1, 0}, {0, 1}, {M3, 0}, {0, M3}},				   // FL FR BL BR
	[5] = {{1, 0}, {0, 1}, {M3, M3}, {M3, 0}, {0, M3}},		   // FL FR FC BL BR
	[6] = {{1, 0}, {0, 1}, {M3, M3}, {0, 0}, {M3, 0}, {0, M3}}, // FL FR FC LFE BL BR
	[7] = {{1, 0}, {0, 1}, {M3, M3}, {0, 0}, {M6, M6}, {M3, 0}, {0, M3}},		// ... LFE BC SL SR
	[8] = {{1, 0}, {0, 1}, {M3, M3}, {0, 0}, {M3, 0}, {0, M3}, {M3, 0}, {0, M3}}, // ... LFE BL BR SL SR
};

bool downmix_needed(int channels) { return channels > 2 && channels <= DOWNMIX_MAX_CHANNELS; }

double downmix_gain(int channels, int c, int side) {
	if (!downmix_needed(channels) || c < 0 || c >= channels || side < 0 || side > 1) {
		return 0.0;
	}
	double sum = 0;
	for (int k = 0; k < channels; k++) {
		sum += MIX[channels][k][0];
	}
	return MIX[channels][c][side] / sum;
}

// The coefficients of one layout, normalised, once per call.
static void gains(int channels, double l[DOWNMIX_MAX_CHANNELS], double r[DOWNMIX_MAX_CHANNELS]) {
	for (int c = 0; c < channels; c++) {
		l[c] = downmix_gain(channels, c, 0);
		r[c] = downmix_gain(channels, c, 1);
	}
}

static inline double round_clamp(double v, double lo, double hi) {
	v = v >= 0 ? v + 0.5 : v - 0.5;
	return v > hi ? hi : v < lo ? lo : v;
}

// Frame i's two outputs land on slots 2i and 2i+1, which are at or before the
// start of frame i's own samples (i * channels): in place, front to back.
void downmix_s16(int16_t *buf, int frames, int channels) {
	if (!downmix_needed(channels) || !buf) {
		return;
	}
	double l[DOWNMIX_MAX_CHANNELS], r[DOWNMIX_MAX_CHANNELS];
	gains(channels, l, r);
	for (int i = 0; i < frames; i++) {
		const int16_t *in = buf + (long)i * channels;
		double a = 0, b = 0;
		for (int c = 0; c < channels; c++) {
			a += in[c] * l[c];
			b += in[c] * r[c];
		}
		buf[2 * i] = (int16_t)round_clamp(a, -32768.0, 32767.0);
		buf[2 * i + 1] = (int16_t)round_clamp(b, -32768.0, 32767.0);
	}
}

void downmix_s32(int32_t *buf, int frames, int channels) {
	if (!downmix_needed(channels) || !buf) {
		return;
	}
	double l[DOWNMIX_MAX_CHANNELS], r[DOWNMIX_MAX_CHANNELS];
	gains(channels, l, r);
	for (int i = 0; i < frames; i++) {
		const int32_t *in = buf + (long)i * channels;
		double a = 0, b = 0;
		for (int c = 0; c < channels; c++) {
			a += in[c] * l[c];
			b += in[c] * r[c];
		}
		buf[2 * i] = (int32_t)round_clamp(a, -2147483648.0, 2147483647.0);
		buf[2 * i + 1] = (int32_t)round_clamp(b, -2147483648.0, 2147483647.0);
	}
}

void downmix_f32(float *buf, int frames, int channels) {
	if (!downmix_needed(channels) || !buf) {
		return;
	}
	double l[DOWNMIX_MAX_CHANNELS], r[DOWNMIX_MAX_CHANNELS];
	gains(channels, l, r);
	for (int i = 0; i < frames; i++) {
		const float *in = buf + (long)i * channels;
		double a = 0, b = 0;
		for (int c = 0; c < channels; c++) {
			a += in[c] * l[c];
			b += in[c] * r[c];
		}
		buf[2 * i] = (float)a;
		buf[2 * i + 1] = (float)b;
	}
}
