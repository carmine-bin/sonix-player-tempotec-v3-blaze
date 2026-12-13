// Audio bench: measures the real processing code on the PC.
//
// Builds src/system/dsp/dsp.c with the effects behind it (eq.c, replaygain.c)
// and dsd.c as they are -- the code that ships, through the same entry points
// audio.c calls -- feeds them the test signals of audiobench_signals.h and
// holds every result to a fixed target:
//
//   bit-perfect   every effect off, flat, or behind Direct: output identical
//                 to the input, bit for bit
//   noise         what the effects add stays under -130 dBFS (RMS against the
//                 full-scale peak), measured as what is left of a sine once
//                 the best-fitting sine of the same frequency is taken away
//   response      the filters' gain within 0.01 dB of the theory, worked out
//                 here in double from the same RBJ formulas
//   DC            no offset from rounding: under 0.05 of a step at 16 bits
//   centre        crossfeed leaves a centred (mono) sound flat within +-0.5 dB
//   clipping      no sample clipped by any effect with a signal at -0.1 dBFS
//   DSD           3 dB over SACD's 0 dB without clipping; under 0.1 dB of
//                 droop at 20 kHz
//   fade          no gain step over 0.01 dB from one sample to the next
//   clicks        moving an EQ band leaves nothing over -100 dBFS above 8 kHz
//
// Each check has an id (the A-codes are the ones in the fix list, "SonixOS
// -- pendientes por arreglar"). tools/audiobench-conocidos.txt lists the ones
// that fail today: they are reported and do not stop the build. The run fails
// on a check that fails and is not on the list, and on one that is on the list
// and now passes -- the fix is real, so its line comes out of the list.
//
//   make bench                 (or as part of make test)
//   build_test/audiobench DIR CONOCIDOS       DIR gets audiobench.txt, the report
//   build_test/audiobench --senales DIR       writes the test signals as WAVs

#include "src/system/audio/eq.h"
#include "src/system/audio/replaygain.h"
#include "src/system/dsp/dsp.h"
#include "src/system/dsp/downmix.h"
#include "src/system/audio/speed.h"
#include "src/system/dsp/resample.h"
#include "src/system/core/config.h"
#include "src/system/decode/dsd.h"
#include "src/system/library/metadata.h"
#include "tools/audiobench_signals.h"

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// audio.c hands the chain blocks of one output period: 4096 frames at 44.1 kHz.
#define BLOCK 4096
#define FS16 32768.0
#define FS32 2147483648.0
// Where eq_process_s32 clamps: 32767 scaled back up by 65536.
#define CLAMP32 (32767LL * 65536LL)

static FILE *rep; // the report: stdout and DIR/audiobench.txt
static FILE *rep_file;

static void out(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vfprintf(rep, fmt, ap);
	va_end(ap);
	if (rep_file) {
		va_start(ap, fmt);
		vfprintf(rep_file, fmt, ap);
		va_end(ap);
	}
}

static double db(double x) { return 20.0 * log10(x > 1e-30 ? x : 1e-30); }

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------

typedef struct {
	char id[40];
	char what[120];
	double value;
	double limit;
	bool below; // passes at or under the limit; otherwise at or over it
	char unit[12];
	bool pass;
} result_t;

#define MAX_RESULTS 64
static result_t results[MAX_RESULTS];
static int nresults;

static void check(const char *id, const char *what, double value, const char *unit, double limit, bool below) {
	if (nresults >= MAX_RESULTS) {
		fprintf(rep, "bench: too many checks\n");
		exit(2);
	}
	result_t *r = &results[nresults++];
	snprintf(r->id, sizeof(r->id), "%s", id);
	snprintf(r->what, sizeof(r->what), "%s", what);
	snprintf(r->unit, sizeof(r->unit), "%s", unit);
	r->value = value;
	r->limit = limit;
	r->below = below;
	r->pass = below ? value <= limit : value >= limit;
	out("  %-24s %-6s %10.3f %-8s (meta %s %g)  %s\n", id, r->pass ? "PASA" : "FALLA", value, unit,
		below ? "<=" : ">=", limit, what);
}

// ---------------------------------------------------------------------------
// The chain as audio.c calls it, one output period at a time
// ---------------------------------------------------------------------------

static dsp_block_t block_of(int rate, int ch) {
	dsp_block_t b = {.rate = rate, .channels = ch, .replaygain = true, .fade_from = 1.0, .fade_to = 1.0};
	return b;
}

static void run_s16(int16_t *buf, long frames, int ch, int rate) {
	dsp_block_t b = block_of(rate, ch);
	for (long done = 0; done < frames; done += BLOCK) {
		int n = (int)(frames - done < BLOCK ? frames - done : BLOCK);
		dsp_process_s16(buf + done * ch, n, &b);
	}
}

static void run_s32(int32_t *buf, long frames, int ch, int rate) {
	dsp_block_t b = block_of(rate, ch);
	for (long done = 0; done < frames; done += BLOCK) {
		int n = (int)(frames - done < BLOCK ? frames - done : BLOCK);
		dsp_process_s32(buf + done * ch, n, &b);
	}
}

// An external source (receiver, USB DAC mode, AirPlay, radio) in S24_3LE:
// no ReplayGain, as audio_external_write() asks.
static void run_s24_3le(unsigned char *buf, long frames, int ch, int rate) {
	dsp_block_t b = block_of(rate, ch);
	b.replaygain = false;
	for (long done = 0; done < frames; done += BLOCK) {
		int n = (int)(frames - done < BLOCK ? frames - done : BLOCK);
		dsp_process_s24_3le(buf + done * ch * 3, n, &b);
	}
}

// Every effect off and at its starting values.
static void neutral(void) {
	direct_set_enabled(false);
	eq_reset();
	eq_set_enabled(false);
	mseb_reset();
	mseb_set_enabled(false);
	peq_reset();
	peq_set_enabled(false);
	soundfield_set_width(SOUNDFIELD_WIDTH_DEFAULT);
	soundfield_set_enabled(false);
	crossfeed_set_level(CROSSFEED_LEVEL_DEFAULT);
	crossfeed_set_cutoff(CROSSFEED_CUTOFF_DEFAULT);
	crossfeed_set_delay(CROSSFEED_DELAY_DEFAULT);
	crossfeed_set_enabled(false);
	crossfeed_reset();
	mono_set_enabled(false);
	balance_set_value(BALANCE_CENTRE);
	balance_set_enabled(false);
	replaygain_set_mode(REPLAYGAIN_OFF);
	replaygain_set_preamp_tenths(0);
	replaygain_set_untagged_tenths(0);
	replaygain_load(NULL);
	dsp_fade_set(false, 3);
	dsp_reset();
}

static void peq_one(int index, int type, int freq, int gain_tenths, int q_cent) {
	peq_band_t b = {.on = true, .type = type, .freq = freq, .gain_tenths = gain_tenths, .q_cent = q_cent};
	peq_set_band(index, &b);
	peq_set_enabled(true);
}

static void replaygain_track(double gain_db, double peak) {
	static song_metadata_t meta;
	memset(&meta, 0, sizeof(meta));
	meta.has_track_gain = true;
	meta.track_gain_db = (float)gain_db;
	meta.track_peak = (float)peak;
	replaygain_set_mode(REPLAYGAIN_TRACK);
	replaygain_load(&meta);
}

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

static void chan_s16(const int16_t *b, long frames, int ch, int c, double *o) {
	for (long i = 0; i < frames; i++) {
		o[i] = b[i * ch + c] / FS16;
	}
}

static void chan_s32(const int32_t *b, long frames, int ch, int c, double *o) {
	for (long i = 0; i < frames; i++) {
		o[i] = b[i * ch + c] / FS32;
	}
}

typedef struct {
	double amp;	  // of the fitted sine
	double dc;	  // the fitted offset
	double resid; // RMS of what is left
} fit_t;

// Least squares of y[from..to) against sin, cos at `hz` and a constant: the
// sine the signal carries, its offset, and everything else -- noise,
// distortion, anything an effect added that is not that sine.
static fit_t fit_sine(const double *y, long from, long to, double hz, int rate) {
	double m[3][4] = {{0}};
	double w = 2.0 * M_PI * hz / rate;
	for (long n = from; n < to; n++) {
		double v[3] = {sin(w * n), cos(w * n), 1.0};
		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				m[i][j] += v[i] * v[j];
			}
			m[i][3] += v[i] * y[n];
		}
	}
	// Gauss-Jordan on the 3x3 system.
	for (int i = 0; i < 3; i++) {
		int p = i;
		for (int k = i + 1; k < 3; k++) {
			if (fabs(m[k][i]) > fabs(m[p][i])) {
				p = k;
			}
		}
		for (int j = 0; j < 4; j++) {
			double t = m[i][j];
			m[i][j] = m[p][j];
			m[p][j] = t;
		}
		for (int k = 0; k < 3; k++) {
			if (k == i) {
				continue;
			}
			double f = m[k][i] / m[i][i];
			for (int j = i; j < 4; j++) {
				m[k][j] -= f * m[i][j];
			}
		}
	}
	double a = m[0][3] / m[0][0], b = m[1][3] / m[1][1], d = m[2][3] / m[2][2];
	double sum = 0;
	for (long n = from; n < to; n++) {
		double e = y[n] - a * sin(w * n) - b * cos(w * n) - d;
		sum += e * e;
	}
	fit_t f = {hypot(a, b), d, sqrt(sum / (double)(to - from))};
	return f;
}

// A biquad in double: the reference the real filters are held to, and the
// high-pass that looks for clicks.
typedef struct {
	double b0, b1, b2, a1, a2;
	double z1, z2;
} dbq_t;

enum { R_PEAK, R_LOWSHELF, R_HIGHSHELF, R_HIGHPASS };

// RBJ's cookbook, with the shelf width from Q as eq.c takes it.
static dbq_t rbj(int type, double f0, double gain_db, double q, int rate) {
	double A = pow(10.0, gain_db / 40.0), w0 = 2.0 * M_PI * f0 / rate;
	double cw = cos(w0), sw = sin(w0), al = sw / (2.0 * q), sq = sqrt(A);
	double b0, b1, b2, a0, a1, a2;
	switch (type) {
	case R_PEAK:
		b0 = 1 + al * A, b1 = -2 * cw, b2 = 1 - al * A, a0 = 1 + al / A, a1 = -2 * cw, a2 = 1 - al / A;
		break;
	case R_LOWSHELF:
		b0 = A * ((A + 1) - (A - 1) * cw + 2 * sq * al);
		b1 = 2 * A * ((A - 1) - (A + 1) * cw);
		b2 = A * ((A + 1) - (A - 1) * cw - 2 * sq * al);
		a0 = (A + 1) + (A - 1) * cw + 2 * sq * al;
		a1 = -2 * ((A - 1) + (A + 1) * cw);
		a2 = (A + 1) + (A - 1) * cw - 2 * sq * al;
		break;
	case R_HIGHSHELF:
		b0 = A * ((A + 1) + (A - 1) * cw + 2 * sq * al);
		b1 = -2 * A * ((A - 1) + (A + 1) * cw);
		b2 = A * ((A + 1) + (A - 1) * cw - 2 * sq * al);
		a0 = (A + 1) - (A - 1) * cw + 2 * sq * al;
		a1 = 2 * ((A - 1) - (A + 1) * cw);
		a2 = (A + 1) - (A - 1) * cw - 2 * sq * al;
		break;
	default: // R_HIGHPASS
		b0 = (1 + cw) / 2, b1 = -(1 + cw), b2 = (1 + cw) / 2, a0 = 1 + al, a1 = -2 * cw, a2 = 1 - al;
		break;
	}
	dbq_t f = {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0, 0, 0};
	return f;
}

static double dbq_gain_db(const dbq_t *f, double hz, int rate) {
	double w = 2.0 * M_PI * hz / rate;
	double nr = f->b0 + f->b1 * cos(w) + f->b2 * cos(2 * w), ni = -f->b1 * sin(w) - f->b2 * sin(2 * w);
	double dr = 1 + f->a1 * cos(w) + f->a2 * cos(2 * w), di = -f->a1 * sin(w) - f->a2 * sin(2 * w);
	return 10.0 * log10((nr * nr + ni * ni) / (dr * dr + di * di));
}

static double dbq_run(dbq_t *f, double x) {
	double y = f->b0 * x + f->z1;
	f->z1 = f->b1 * x - f->a1 * y + f->z2;
	f->z2 = f->b2 * x - f->a2 * y;
	return y;
}

// ---------------------------------------------------------------------------
// Buffers
// ---------------------------------------------------------------------------

static void *must(size_t bytes) {
	void *p = calloc(1, bytes);
	if (!p) {
		fprintf(rep, "bench: out of memory\n");
		exit(2);
	}
	return p;
}

// ---------------------------------------------------------------------------
// Bit-perfect
// ---------------------------------------------------------------------------

static const sig_t BP_SIGNALS[] = {
	{.kind = SIG_SINE, .hz = 997, .dbfs = 0},
	{.kind = SIG_SINE, .hz = 997, .dbfs = -20},
	{.kind = SIG_SINE, .hz = 997, .dbfs = -60},
	{.kind = SIG_MULTITONE, .dbfs = -1},
	{.kind = SIG_SWEEP, .dbfs = -1, .seconds = 1.0},
	{.kind = SIG_NOISE, .dbfs = -12, .right = SIG_RIGHT_NOISE},
	{.kind = SIG_SILENCE},
	{.kind = SIG_ISP, .dbfs = 0},
};
static const int RATES[] = {44100, 48000, 96000, 192000};
#define NRATES ((int)(sizeof(RATES) / sizeof(RATES[0])))

// Every effect switched on and at a setting that does nothing.
static void flat_but_on(void) {
	eq_set_enabled(true);
	mseb_set_enabled(true);
	peq_set_enabled(true);
	soundfield_set_enabled(true);
	balance_set_enabled(true);
}

// Every effect on and changing the sound, then Direct over them.
static void all_on_then_direct(void) {
	eq_set_band(5, 6);
	eq_set_enabled(true);
	mseb_set_value(1, 50);
	mseb_set_enabled(true);
	peq_one(0, PEQ_TYPE_PEAK, 1000, 60, 100);
	soundfield_set_width(150);
	soundfield_set_enabled(true);
	crossfeed_set_enabled(true);
	mono_set_enabled(true);
	balance_set_value(-60);
	balance_set_enabled(true);
	replaygain_track(-6.0, 0.5);
	direct_set_enabled(true);
}

static void test_bitperfect(void) {
	out("\nBit-perfect: 8 señales x 4 frecuencias x 16 y 24 bits, 1 s cada una\n");
	void (*states[3])(void) = {NULL, flat_but_on, all_on_then_direct};
	const char *ids[3] = {"bitperfect.neutro", "bitperfect.plano", "bitperfect.direct"};
	const char *what[3] = {"todo apagado", "todo encendido pero plano (EQ 0 dB, ancho 1.00, balance 0)",
						   "todo encendido y cambiando el sonido, con Direct"};
	for (int s = 0; s < 3; s++) {
		long diffs = 0;
		for (int r = 0; r < NRATES; r++) {
			int rate = RATES[r];
			long frames = rate;
			int16_t *a16 = must(sizeof(int16_t) * 2 * frames), *b16 = must(sizeof(int16_t) * 2 * frames);
			int32_t *a32 = must(sizeof(int32_t) * 2 * frames), *b32 = must(sizeof(int32_t) * 2 * frames);
			for (size_t k = 0; k < sizeof(BP_SIGNALS) / sizeof(BP_SIGNALS[0]); k++) {
				sig_fill_s16(&BP_SIGNALS[k], a16, frames, 2, rate, 0);
				sig_fill_s32(&BP_SIGNALS[k], a32, frames, 2, rate, 0);
				neutral();
				if (states[s]) {
					states[s]();
				}
				memcpy(b16, a16, sizeof(int16_t) * 2 * frames);
				memcpy(b32, a32, sizeof(int32_t) * 2 * frames);
				run_s16(b16, frames, 2, rate);
				run_s32(b32, frames, 2, rate);
				for (long i = 0; i < 2 * frames; i++) {
					diffs += (a16[i] != b16[i]) + (a32[i] != b32[i]);
				}
			}
			free(a16), free(b16), free(a32), free(b32);
		}
		check(ids[s], what[s], (double)diffs, "muestras", 0, true);
	}
}

// ---------------------------------------------------------------------------
// A1 / A2: the filters' noise
// ---------------------------------------------------------------------------

typedef struct {
	const char *name;
	void (*setup)(void);
} eq_case_t;

static void case_shelf105(void) { peq_one(0, PEQ_TYPE_LOWSHELF, 105, 60, 70); }
static void case_shelf25(void) { peq_one(0, PEQ_TYPE_LOWSHELF, 25, 60, 70); }
static void case_geq(void) {
	eq_set_band(0, 6);
	eq_set_band(9, 3);
	eq_set_enabled(true);
}
static void case_mseb(void) {
	mseb_set_value(1, 50);
	mseb_set_enabled(true);
}

static const eq_case_t EQ_CASES[] = {
	{"PEQ shelf graves 105 Hz +6 dB Q0.70 (típico AutoEq)", case_shelf105},
	{"PEQ shelf graves 25 Hz +6 dB Q0.70", case_shelf25},
	{"EQ gráfico 31 Hz +6, 16 kHz +3", case_geq},
	{"MSEB graves (bass0) +50", case_mseb},
};
#define NCASES ((int)(sizeof(EQ_CASES) / sizeof(EQ_CASES[0])))

// One sine through one setting on the 24-bit path; the residual of the output
// in dBFS, and of the input for reference.
static double eq_noise_s32(const eq_case_t *c, int rate, double level, double *input_db) {
	long frames = rate; // 1 s; the first quarter is left to the filters to settle
	sig_t s = {.kind = SIG_SINE, .hz = 997, .dbfs = level};
	int32_t *b = must(sizeof(int32_t) * 2 * frames);
	double *y = must(sizeof(double) * frames);
	sig_fill_s32(&s, b, frames, 2, rate, 0);
	chan_s32(b, frames, 2, 0, y);
	fit_t in = fit_sine(y, frames / 4, frames, 997, rate);
	neutral();
	c->setup();
	run_s32(b, frames, 2, rate);
	chan_s32(b, frames, 2, 0, y);
	fit_t o = fit_sine(y, frames / 4, frames, 997, rate);
	free(b), free(y);
	if (input_db) {
		*input_db = db(in.resid);
	}
	return db(o.resid);
}

static void test_eq_noise(void) {
	out("\nA1 — ruido de los filtros en la ruta de 24 bits (seno 997 Hz, residuo RMS en dBFS)\n");
	const int rates[] = {44100, 96000, 192000};
	const char *ids[] = {"A1.ruido.44k", "A1.ruido.96k", "A1.ruido.192k"};
	double floor_db = 0;
	for (int r = 0; r < 3; r++) {
		double worst = -400;
		for (int c = 0; c < NCASES; c++) {
			double in_db;
			double at20 = eq_noise_s32(&EQ_CASES[c], rates[r], -20, &in_db);
			double at1 = eq_noise_s32(&EQ_CASES[c], rates[r], -1, NULL);
			out("    %6d Hz  %-52s  −20 dBFS: %7.1f   −1 dBFS: %7.1f\n", rates[r], EQ_CASES[c].name, at20, at1);
			worst = fmax(worst, fmax(at20, at1));
			floor_db = in_db;
		}
		char what[120];
		snprintf(what, sizeof(what), "peor caso a %d Hz", rates[r]);
		check(ids[r], what, worst, "dBFS", -130, true);
	}
	out("    (piso de la señal de entrada de 24 bits: %.1f dBFS)\n", floor_db);
}

// A2: a 16-bit track with an effect on. It goes out at the depth
// dsp_output_bits() picks for it, as audio.c opens it; the noise the effect
// adds on that path is what counts.
static void test_16bit_requant(void) {
	out("\nA2 — pista de 16 bits con efectos, por la ruta que elige dsp_output_bits (44.1 kHz)\n");
	int rate = 44100;
	long frames = rate;
	sig_t s = {.kind = SIG_SINE, .hz = 997, .dbfs = -20};
	int16_t *a = must(sizeof(int16_t) * 2 * frames);
	int32_t *w = must(sizeof(int32_t) * 2 * frames);
	double *x = must(sizeof(double) * frames);
	double *y = must(sizeof(double) * frames);
	sig_fill_s16(&s, a, frames, 2, rate, 0);
	chan_s16(a, frames, 2, 0, x);
	neutral();
	case_shelf105();
	int bits = dsp_output_bits(16, true);
	if (bits == 32) {
		// What the decoder hands the 32-bit path for a 16-bit source.
		for (long i = 0; i < 2 * frames; i++) {
			w[i] = (int32_t)a[i] * 65536;
		}
		run_s32(w, frames, 2, rate);
		chan_s32(w, frames, 2, 0, y);
	} else {
		run_s16(a, frames, 2, rate);
		chan_s16(a, frames, 2, 0, y);
	}
	// The reference: the same 16-bit input through the same shelf in double,
	// scaled by the chain's own level (its headroom), fitted at the tone. What
	// is left is only what the path added -- the input's own quantisation
	// noise, shaped by the shelf, is in both and cancels.
	dbq_t ref = rbj(R_LOWSHELF, 105, 6.0, 0.70, rate);
	double *r = must(sizeof(double) * frames);
	for (long i = 0; i < frames; i++) {
		r[i] = dbq_run(&ref, x[i]);
	}
	double k = fit_sine(y, frames / 4, frames, 997, rate).amp / fit_sine(r, frames / 4, frames, 997, rate).amp;
	double sum = 0;
	for (long i = frames / 4; i < frames; i++) {
		double e = y[i] - k * r[i];
		sum += e * e;
	}
	double added = sqrt(sum / (double)(frames - frames / 4));

	// For comparison, the same through the 16-bit exit (dithered), which is
	// where a track stays when an effect is switched on in mid-track.
	sig_fill_s16(&s, a, frames, 2, rate, 0);
	neutral();
	case_shelf105();
	run_s16(a, frames, 2, rate);
	chan_s16(a, frames, 2, 0, y);
	sum = 0;
	for (long i = frames / 4; i < frames; i++) {
		double e = y[i] - k * r[i];
		sum += e * e;
	}
	out("    sale a %d bits; nivel de la cadena %+.2f dB; por la salida de 16 bits serían %.1f dBFS\n", bits, db(k),
		db(sqrt(sum / (double)(frames - frames / 4))));
	check("A2.ruido16", "ruido agregado a una pista de 16 bits por PEQ shelf 105 Hz +6 dB", db(added), "dBFS", -130,
		  true);
	free(x), free(r);

	// An effect switched on in mid-track: the track stays at 16 bits until the
	// next one, and the 16-bit exit has to be dithered -- a steady floor, not
	// distortion that follows the music. Measured as the strongest harmonic of
	// a quiet tone over the noise.
	// The tone itself carries TPDF dither, so whatever harmonics come out were
	// made on the way, not brought in by a source rounded to 16 bits.
	sig_t q = {.kind = SIG_SINE, .hz = 1000, .dbfs = -60};
	for (long i = 0; i < frames; i++) {
		double d = ((double)(sig_mix((uint64_t)i * 2 + 7) >> 11) - (double)(sig_mix((uint64_t)i * 2 + 8) >> 11)) /
				   9007199254740992.0;
		a[2 * i] = a[2 * i + 1] = sig_to_s16(sig_value(&q, 0, i, rate) + d / 32768.0);
	}
	chan_s16(a, frames, 2, 0, y);
	double brought = -400;
	for (int h = 2; h <= 9; h++) {
		brought = fmax(brought, db(fit_sine(y, frames / 4, frames, 1000.0 * h, rate).amp));
	}
	neutral();
	case_shelf105();
	run_s16(a, frames, 2, rate);
	chan_s16(a, frames, 2, 0, y);
	double worst = -400;
	for (int h = 2; h <= 9; h++) {
		worst = fmax(worst, db(fit_sine(y, frames / 4, frames, 1000.0 * h, rate).amp));
	}
	out("    salida de 16 bits, seno de 1 kHz a −60 dBFS: armónico más fuerte %.1f dBFS (en la entrada: %.1f)\n", worst,
		brought);
	check("A2.armonicos16", "armónico más fuerte de un seno a −60 dBFS por la salida de 16 bits", worst, "dBFS", -120,
		  true);
	free(a), free(w), free(y);
}

// ---------------------------------------------------------------------------
// A1: response against the theory
// ---------------------------------------------------------------------------

// The chain's measured gain at one frequency, in dB, on the 24-bit path.
static double chain_gain_db(void (*setup)(void), double hz, int rate, int32_t *b, double *y, long frames) {
	sig_t s = {.kind = SIG_SINE, .hz = hz, .dbfs = -6};
	sig_fill_s32(&s, b, frames, 2, rate, 0);
	chan_s32(b, frames, 2, 0, y);
	fit_t in = fit_sine(y, rate / 2, frames, hz, rate);
	neutral();
	setup();
	run_s32(b, frames, 2, rate);
	chan_s32(b, frames, 2, 0, y);
	fit_t o = fit_sine(y, rate / 2, frames, hz, rate);
	return db(o.amp / in.amp);
}

static int resp_knee;
static void resp_setup(void) { peq_one(0, PEQ_TYPE_LOWSHELF, resp_knee, -60, 70); }

// The shape of the curve, not its level: every gain is taken relative to the
// one at an eighth of the sample rate, where the shelf is flat. That level
// carries the chain's own -0.5 dB ceiling (CLIP_GUARD_CEILING_DB in eq.c),
// which is deliberate and is not what this checks.
static void test_eq_response(void) {
	out("\nA1 — forma de la respuesta de un shelf de graves −6 dB Q0.70 contra la teoría en double\n");
	out("    (relativa a la ganancia en fs/8; ahí la cadena aplica a propósito su techo de −0.5 dB)\n");
	const int rates[] = {44100, 192000};
	const int knees[] = {25, 105};
	const double probes[] = {20, 50, 200, 1000};
	double worst = 0;
	for (int r = 0; r < 2; r++) {
		int rate = rates[r];
		long frames = rate * 3 / 2; // 1.5 s, the first half second to settle
		int32_t *b = must(sizeof(int32_t) * 2 * frames);
		double *y = must(sizeof(double) * frames);
		for (int k = 0; k < 2; k++) {
			resp_knee = knees[k];
			dbq_t ref = rbj(R_LOWSHELF, knees[k], -6.0, 0.70, rate);
			double flat_hz = rate / 8.0;
			double level = chain_gain_db(resp_setup, flat_hz, rate, b, y, frames) - dbq_gain_db(&ref, flat_hz, rate);
			out("    %6d Hz  shelf %3d Hz (nivel %+.3f dB):", rate, knees[k], level);
			for (size_t p = 0; p < sizeof(probes) / sizeof(probes[0]); p++) {
				double dev =
					chain_gain_db(resp_setup, probes[p], rate, b, y, frames) - level - dbq_gain_db(&ref, probes[p], rate);
				out("  %g Hz %+.4f", probes[p], dev);
				worst = fmax(worst, fabs(dev));
			}
			out(" dB\n");
		}
		free(b), free(y);
	}
	check("A1.respuesta", "desvío máximo de la forma de la respuesta contra la teoría", worst, "dB", 0.01, true);
}

// ---------------------------------------------------------------------------
// A3: truncation offsets at 16 bits
// ---------------------------------------------------------------------------

static void test_dc(void) {
	out("\nA3 — offset de DC por truncar en vez de redondear (ruta de 16 bits, seno −20 dBFS)\n");
	int rate = 44100;
	long frames = 2L * rate;
	sig_t s = {.kind = SIG_SINE, .hz = 997, .dbfs = -20};
	int16_t *a = must(sizeof(int16_t) * 2 * frames), *b = must(sizeof(int16_t) * 2 * frames);
	double *y = must(sizeof(double) * frames);
	sig_fill_s16(&s, a, frames, 2, rate, 0);
	chan_s16(a, frames, 2, 0, y);
	double dc_in = fit_sine(y, 0, frames, 997, rate).dc;

	// ReplayGain, a track asking for 6 dB less.
	neutral();
	replaygain_track(-6.0, 0.5);
	memcpy(b, a, sizeof(int16_t) * 2 * frames);
	run_s16(b, frames, 2, rate);
	chan_s16(b, frames, 2, 0, y);
	double dc = (fit_sine(y, 0, frames, 997, rate).dc - dc_in) * FS16;
	check("A3.dc.replaygain16", "ReplayGain −6 dB", fabs(dc), "LSB", 0.05, true);

	// Balance 6 dB to the left: the right channel is the one scaled.
	neutral();
	balance_set_value(-60);
	balance_set_enabled(true);
	memcpy(b, a, sizeof(int16_t) * 2 * frames);
	run_s16(b, frames, 2, rate);
	chan_s16(b, frames, 2, 1, y);
	dc = (fit_sine(y, 0, frames, 997, rate).dc - dc_in) * FS16;
	check("A3.dc.balance16", "balance 6 dB a la izquierda, canal derecho", fabs(dc), "LSB", 0.05, true);

	// The fade, as audio.c asks for it: the gain at each period's first frame
	// and past its last, ramped in between.
	neutral();
	dsp_fade_set(true, 3);
	memcpy(b, a, sizeof(int16_t) * 2 * frames);
	double bias = 0;
	for (long done = 0; done < frames; done += BLOCK) {
		int n = (int)(frames - done < BLOCK ? frames - done : BLOCK);
		dsp_block_t fx = block_of(rate, 2);
		fx.fade_from = dsp_fade_gain((double)done / rate, 60.0);
		fx.fade_to = dsp_fade_gain((double)(done + n) / rate, 60.0);
		dsp_process_s16(b + done * 2, n, &fx);
		for (long i = done; i < done + n; i++) {
			double g = fx.fade_from + (fx.fade_to - fx.fade_from) * (double)(i - done) / n;
			bias += (b[i * 2] - a[i * 2] * g) + (b[i * 2 + 1] - a[i * 2 + 1] * g);
		}
	}
	check("A3.dc.fade16", "fade de entrada de 3 s", fabs(bias / (2.0 * frames)), "LSB", 0.05, true);
	free(a), free(b), free(y);
}

// ---------------------------------------------------------------------------
// A15: the fade's steps
// ---------------------------------------------------------------------------

static void test_fade_steps(void) {
	out("\nA15 — escalones del fade (3 s, 44.1 kHz, periodos de %d frames), medidos muestra a muestra\n", BLOCK);
	int rate = 44100;
	double total = 60.0;
	// A steady level at half of full scale, so the output over the input is the
	// gain each sample got.
	long span = (long)(3.5 * rate);
	int32_t *b = must(sizeof(int32_t) * 2 * span);
	double worst = 0, where = 0;
	for (int pass = 0; pass < 2; pass++) {
		long start = pass == 0 ? 0 : (long)((total - 3.5) * rate);
		for (long i = 0; i < 2 * span; i++) {
			b[i] = 1 << 30;
		}
		neutral();
		dsp_fade_set(true, 3);
		for (long done = 0; done < span; done += BLOCK) {
			int n = (int)(span - done < BLOCK ? span - done : BLOCK);
			dsp_block_t fx = block_of(rate, 2);
			fx.fade_from = dsp_fade_gain((double)(start + done) / rate, total);
			fx.fade_to = dsp_fade_gain((double)(start + done + n) / rate, total);
			dsp_process_s32(b + done * 2, n, &fx);
		}
		for (long i = 1; i < span; i++) {
			double g0 = b[(i - 1) * 2] / (double)(1 << 30), g1 = b[i * 2] / (double)(1 << 30);
			// Only where the music is still loud enough to hear a step: over -60 dB.
			if (fmin(g0, g1) > 0.001) {
				double step = fabs(db(g1 / g0));
				if (step > worst) {
					worst = step;
					where = (double)(start + i) / rate;
				}
			}
		}
	}
	dsp_fade_set(false, 3);
	free(b);
	out("    mayor escalón a los %.2f s de la pista\n", where);
	check("A15.escalon", "mayor salto de ganancia entre dos muestras seguidas", worst, "dB", 0.01, true);
}

// ---------------------------------------------------------------------------
// A9: crossfeed on a centred sound
// ---------------------------------------------------------------------------

static void test_crossfeed_centre(void) {
	out("\nA9 — crossfeed por defecto (%d %%, %d Hz, %d µs) con un sonido al centro (L = R), 44.1 kHz\n",
		CROSSFEED_LEVEL_DEFAULT, CROSSFEED_CUTOFF_DEFAULT, CROSSFEED_DELAY_DEFAULT);
	int rate = 44100;
	long frames = rate;
	const double probes[] = {50, 100, 200, 500, 1000, 1700, 3000, 5000, 10000, 15000, 20000};
	int32_t *b = must(sizeof(int32_t) * 2 * frames);
	double *y = must(sizeof(double) * frames);
	double lo = 1e9, hi = -1e9;
	out("   ");
	for (size_t p = 0; p < sizeof(probes) / sizeof(probes[0]); p++) {
		sig_t s = {.kind = SIG_SINE, .hz = probes[p], .dbfs = -20};
		sig_fill_s32(&s, b, frames, 2, rate, 0);
		chan_s32(b, frames, 2, 0, y);
		fit_t in = fit_sine(y, frames / 4, frames, probes[p], rate);
		neutral();
		crossfeed_set_enabled(true);
		run_s32(b, frames, 2, rate);
		chan_s32(b, frames, 2, 0, y);
		fit_t o = fit_sine(y, frames / 4, frames, probes[p], rate);
		double g = db(o.amp / in.amp);
		out(" %g Hz %+.2f", probes[p], g);
		lo = fmin(lo, g), hi = fmax(hi, g);
	}
	out(" dB\n");
	check("A9.centro", "variación del centro de 50 Hz a 20 kHz (máx − mín)", hi - lo, "dB", 1.0, true);

	// And it still crosses: the bass of a sound hard left reaches the right
	// ear. A level of 60 %% puts k = 0.375 of it there, -8.5 dB, less the
	// guard against clipping.
	sig_t side = {.kind = SIG_SINE, .hz = 100, .dbfs = -20};
	for (long i = 0; i < frames; i++) {
		b[2 * i] = sig_to_s24_in_32(sig_value(&side, 0, i, rate));
		b[2 * i + 1] = 0;
	}
	chan_s32(b, frames, 2, 0, y);
	fit_t in = fit_sine(y, frames / 4, frames, 100, rate);
	neutral();
	crossfeed_set_enabled(true);
	run_s32(b, frames, 2, rate);
	chan_s32(b, frames, 2, 1, y);
	double cross = db(fit_sine(y, frames / 4, frames, 100, rate).amp / in.amp);
	out("    sonido a la izquierda, 100 Hz: llega al oído derecho a %.2f dB\n", cross);
	check("A9.cruce", "graves de un sonido a un lado en el otro oído (que el crossfeed siga cruzando)", cross, "dB",
		  -10.0, false);
	free(b), free(y);
}

// ---------------------------------------------------------------------------
// A7: ReplayGain's preamp and the gain for untagged files
// ---------------------------------------------------------------------------

// The gain the chain applies to a 997 Hz tone, in dB.
static double applied_gain_db(void) {
	int rate = 44100;
	long frames = rate / 2;
	sig_t s = {.kind = SIG_SINE, .hz = 997, .dbfs = -20};
	int32_t *b = must(sizeof(int32_t) * 2 * frames);
	double *y = must(sizeof(double) * frames);
	sig_fill_s32(&s, b, frames, 2, rate, 0);
	chan_s32(b, frames, 2, 0, y);
	double in = fit_sine(y, 0, frames, 997, rate).amp;
	run_s32(b, frames, 2, rate);
	chan_s32(b, frames, 2, 0, y);
	double g = db(fit_sine(y, 0, frames, 997, rate).amp / in);
	free(b), free(y);
	return g;
}

static void test_replaygain_levels(void) {
	out("\nA7 — ReplayGain: preamp y ganancia para pistas sin etiqueta\n");
	static song_metadata_t untagged;
	memset(&untagged, 0, sizeof(untagged));

	neutral();
	replaygain_set_preamp_tenths(20);
	replaygain_track(-6.0, 0.25);
	double tagged = applied_gain_db();
	out("    pista con −6 dB y preamp +2 dB: %+.3f dB\n", tagged);
	check("A7.preamp", "desvío de la ganancia aplicada con preamp (esperado −4 dB)", fabs(tagged + 4.0), "dB", 0.01,
		  true);

	neutral();
	replaygain_set_mode(REPLAYGAIN_TRACK);
	replaygain_set_untagged_tenths(-80);
	replaygain_load(&untagged);
	double plain = applied_gain_db();
	out("    pista sin etiqueta, ajuste −8 dB: %+.3f dB\n", plain);
	check("A7.sin_etiqueta", "desvío de la ganancia aplicada sin etiqueta (esperado −8 dB)", fabs(plain + 8.0), "dB",
		  0.01, true);

	// At 0 dB, an untagged file is left exactly as it is.
	neutral();
	replaygain_set_mode(REPLAYGAIN_TRACK);
	replaygain_load(&untagged);
	check("A7.sin_etiqueta_0db", "con el ajuste en 0 dB, una pista sin etiqueta no se toca (ReplayGain activo)",
		  replaygain_active() ? 1.0 : 0.0, "", 0, true);
}

// ---------------------------------------------------------------------------
// A6: a lossy decoder's peaks over full scale
// ---------------------------------------------------------------------------

static void test_float_decode(void) {
	out("\nA6 — MP3/Vorbis: un seno que sale del decodificador a +2 dBFS, con ReplayGain −6 dB\n");
	int rate = 44100;
	long frames = rate;
	double a = pow(10.0, 2.0 / 20.0); // 1.26 of full scale
	float *f = must(sizeof(float) * 2 * frames);
	int32_t *b = must(sizeof(int32_t) * 2 * frames);
	double *y = must(sizeof(double) * frames);
	for (long i = 0; i < frames; i++) {
		f[2 * i] = f[2 * i + 1] = (float)(a * sin(2 * M_PI * 997.0 * i / rate));
	}
	dsp_block_t blk = block_of(rate, 2);

	// As floats (the new read): the gain comes before anything clips.
	neutral();
	replaygain_track(-6.0, 0.0);
	for (long done = 0; done < frames; done += BLOCK) {
		int n = (int)(frames - done < BLOCK ? frames - done : BLOCK);
		dsp_process_f32_to_s32(f + done * 2, b + done * 2, n, &blk);
	}
	chan_s32(b, frames, 2, 0, y);
	fit_t o = fit_sine(y, frames / 4, frames, 997, rate);

	// As S32 (the old read): clamped on the way in, then the same gain.
	for (long i = 0; i < 2 * frames; i++) {
		double v = f[i] * 2147483648.0;
		b[i] = v > 2147483647.0 ? INT32_MAX : v < -2147483648.0 ? INT32_MIN : (int32_t)v;
	}
	neutral();
	replaygain_track(-6.0, 0.0);
	run_s32(b, frames, 2, rate);
	chan_s32(b, frames, 2, 0, y);
	fit_t old = fit_sine(y, frames / 4, frames, 997, rate);
	out("    como float: seno a %+.2f dBFS, residuo %.1f dBFS; recortado al entrar (antes): residuo %.1f dBFS\n",
		db(o.amp), db(o.resid), db(old.resid));
	check("A6.picos", "residuo de un pico de +2 dBFS del decodificador tras ReplayGain −6 dB", db(o.resid), "dBFS",
		  -130, true);
	free(f), free(b), free(y);
}

// ---------------------------------------------------------------------------
// A12: multichannel folded into stereo
// ---------------------------------------------------------------------------

static void test_downmix(void) {
	out("\nA12 — 5.1 (FL FR FC LFE BL BR) a estéreo: un tono distinto por canal, nivel en cada lado\n");
	int rate = 48000;
	long frames = rate;
	const double hz[6] = {300, 500, 1000, 60, 2000, 3000};
	const char *name[6] = {"FL", "FR", "FC", "LFE", "BL", "BR"};
	// ITU: centre and surrounds -3 dB, LFE out, normalised by 1 + 2 x 0.707.
	const double n = 1.0 / (1.0 + 2.0 * M_SQRT1_2);
	const double want[6][2] = {{n, 0}, {0, n}, {M_SQRT1_2 * n, M_SQRT1_2 * n}, {0, 0}, {M_SQRT1_2 * n, 0},
							   {0, M_SQRT1_2 * n}};
	int32_t *b = must(sizeof(int32_t) * 6 * frames);
	double *y = must(sizeof(double) * frames);
	double a = 0.5;
	for (long i = 0; i < frames; i++) {
		for (int c = 0; c < 6; c++) {
			b[i * 6 + c] = (int32_t)(a * sin(2 * M_PI * hz[c] * i / rate) * FS32);
		}
	}
	downmix_s32(b, (int)frames, 6);
	double worst = 0;
	for (int side = 0; side < 2; side++) {
		chan_s32(b, frames, 2, side, y);
		out("    %s:", side ? "derecha  " : "izquierda");
		for (int c = 0; c < 6; c++) {
			double got = fit_sine(y, 0, frames, hz[c], rate).amp / a;
			double dev = want[c][side] > 0 ? fabs(db(got / want[c][side])) : (got > 1e-6 ? 99 : 0);
			worst = fmax(worst, dev);
			out("  %s %s", name[c], got > 1e-6 ? "" : "—");
			if (got > 1e-6) {
				out("%.1f dB", db(got));
			}
		}
		out("\n");
	}
	check("A12.mezcla", "desvío máximo de cada canal contra la matriz ITU normalizada", worst, "dB", 0.01, true);
	free(b), free(y);
}

// ---------------------------------------------------------------------------
// A18: the speed on a 24-bit track
// ---------------------------------------------------------------------------

typedef struct {
	const int32_t *src;
	long frames, at;
} feed_t;

static int feed_s32(void *user, int32_t *dst, int frames) {
	feed_t *f = user;
	long left = f->frames - f->at;
	int n = frames < left ? frames : (int)left;
	memcpy(dst, f->src + f->at * 2, sizeof(int32_t) * 2 * (size_t)n);
	f->at += n;
	return n;
}

typedef struct {
	const int16_t *src;
	long frames, at;
} feed16_t;

static int feed_s16(void *user, short *dst, int frames) {
	feed16_t *f = user;
	long left = f->frames - f->at;
	int n = frames < left ? frames : (int)left;
	memcpy(dst, f->src + f->at * 2, sizeof(int16_t) * 2 * (size_t)n);
	f->at += n;
	return n;
}

// The 16-bit entry, which audiobooks (AAC, 16-bit) go through: untouched at
// 1.0, the same pitch at 1.5 after the engine moved to 32 bits.
static void test_speed16(int rate) {
	long frames = 4L * rate;
	sig_t s = {.kind = SIG_SINE, .hz = 1000, .dbfs = -6};
	int16_t *in = must(sizeof(int16_t) * 2 * frames);
	int16_t *o = must(sizeof(int16_t) * 2 * frames);
	double *y = must(sizeof(double) * frames);
	sig_fill_s16(&s, in, frames, 2, rate, 0);
	speed_t *sp = speed_open(2, rate);
	feed16_t f = {in, frames, 0};
	long got = 0;
	uint64_t took;
	while (got < frames) {
		int n = speed_pull(sp, o + got * 2, 4096, feed_s16, &f, &took);
		if (n <= 0) {
			break;
		}
		got += n;
	}
	check("A18.bitperfect16", "a velocidad 1.0, por la entrada de 16 bits, muestras distintas a la entrada",
		  (double)(got == frames ? (memcmp(in, o, sizeof(int16_t) * 2 * (size_t)frames) != 0) : frames), "", 0, true);
	speed_set_factor(sp, 1.5);
	speed_reset(sp);
	f.at = 0;
	got = 0;
	while (1) {
		int n = speed_pull(sp, o + got * 2, 4096, feed_s16, &f, &took);
		if (n <= 0) {
			break;
		}
		got += n;
	}
	speed_close(sp);
	chan_s16(o, got, 2, 0, y);
	double best_hz = 0, best_amp = 0;
	for (double hz = 990; hz <= 1010; hz += 0.25) {
		double amp = fit_sine(y, got / 10, got - got / 10, hz, rate).amp;
		if (amp > best_amp) {
			best_amp = amp, best_hz = hz;
		}
	}
	out("    16 bits a 1.5x: tono en %.2f Hz\n", best_hz);
	check("A18.tono16", "desvío del tono a 1.5x en 16 bits", fabs(best_hz - 1000.0), "Hz", 1.0, true);
	free(in), free(o), free(y);
}

static void test_speed(void) {
	out("\nA18 — cambio de velocidad en una pista de 24 bits (seno 1 kHz, 48 kHz)\n");
	int rate = 48000;
	long frames = 4L * rate;
	sig_t s = {.kind = SIG_SINE, .hz = 1000, .dbfs = -6};
	int32_t *in = must(sizeof(int32_t) * 2 * frames);
	int32_t *o = must(sizeof(int32_t) * 2 * frames);
	double *y = must(sizeof(double) * frames);
	sig_fill_s32(&s, in, frames, 2, rate, 0);

	// At 1.0: the frames as they came.
	speed_t *sp = speed_open(2, rate);
	feed_t f = {in, frames, 0};
	long got = 0;
	uint64_t took;
	while (got < frames) {
		int n = speed_pull_s32(sp, o + got * 2, 4096, feed_s32, &f, &took);
		if (n <= 0) {
			break;
		}
		got += n;
	}
	check("A18.bitperfect", "a velocidad 1.0, por la entrada de 32 bits, muestras distintas a la entrada",
		  (double)(got == frames ? (memcmp(in, o, sizeof(int32_t) * 2 * (size_t)frames) != 0) : frames), "", 0, true);
	speed_close(sp);

	// At 1.5: shorter, the same pitch.
	sp = speed_open(2, rate);
	speed_set_factor(sp, 1.5);
	f.at = 0;
	got = 0;
	uint64_t consumed = 0;
	while (1) {
		int n = speed_pull_s32(sp, o + got * 2, 4096, feed_s32, &f, &took);
		consumed += took;
		if (n <= 0) {
			break;
		}
		got += n;
	}
	speed_close(sp);
	chan_s32(o, got, 2, 0, y);
	// The pitch: the frequency that fits best, searched around 1 kHz.
	double best_hz = 0, best_amp = 0;
	for (double hz = 990; hz <= 1010; hz += 0.25) {
		double amp = fit_sine(y, got / 10, got - got / 10, hz, rate).amp;
		if (amp > best_amp) {
			best_amp = amp, best_hz = hz;
		}
	}
	double ratio = (double)consumed / (double)got;
	out("    a 1.5x: %ld frames de entrada dieron %ld (%.3fx), tono en %.2f Hz\n", (long)consumed, got, ratio, best_hz);
	check("A18.tono", "desvío del tono a 1.5x en 24 bits", fabs(best_hz - 1000.0), "Hz", 1.0, true);
	check("A18.factor", "desvío del factor de velocidad a 1.5x", fabs(ratio - 1.5), "", 0.02, true);
	free(in), free(o), free(y);
	test_speed16(44100);
}

// ---------------------------------------------------------------------------
// A5 / A11: sample-rate conversion
// ---------------------------------------------------------------------------

// What alsa's plug does by default: a straight line between the two input
// samples either side of each output instant. For comparison only.
static long linear_convert(const int32_t *in, long frames, int in_rate, int out_rate, int32_t *out) {
	long n = (long)((double)frames * out_rate / in_rate) - 2;
	for (long j = 0; j < n; j++) {
		double t = (double)j * in_rate / out_rate;
		long i = (long)t;
		double f = t - i;
		for (int c = 0; c < 2; c++) {
			out[j * 2 + c] = (int32_t)((1 - f) * in[i * 2 + c] + f * in[(i + 1) * 2 + c]);
		}
	}
	return n;
}

static void resample_case(int in_rate, int out_rate, double hz, double *gain_dev, double *resid_db, double *linear_db) {
	long frames = in_rate;
	sig_t s = {.kind = SIG_SINE, .hz = hz, .dbfs = -6};
	int32_t *in = must(sizeof(int32_t) * 2 * frames);
	sig_fill_s32(&s, in, frames, 2, in_rate, 0);
	resampler_t *r = resample_open(2, in_rate, out_rate);
	int32_t *o = must(sizeof(int32_t) * 2 * (size_t)resample_max_out(r, (int)frames) + 64);
	long got = 0;
	for (long done = 0; done < frames; done += 1000) {
		int n = (int)(frames - done < 1000 ? frames - done : 1000);
		got += resample_s32(r, in + done * 2, n, o + got * 2);
	}
	resample_close(r);
	double *y = must(sizeof(double) * (size_t)got);
	chan_s32(o, got, 2, 0, y);
	fit_t f = fit_sine(y, got / 4, got, hz, out_rate);
	*gain_dev = fabs(db(f.amp / sig_amplitude(-6)));
	*resid_db = db(f.resid);
	long ln = linear_convert(in, frames, in_rate, out_rate, o);
	double *z = must(sizeof(double) * (size_t)ln);
	chan_s32(o, ln, 2, 0, z);
	*linear_db = db(fit_sine(z, ln / 4, ln, hz, out_rate).resid);
	free(in), free(o), free(y), free(z);
}

static void test_resample(void) {
	out("\nA5 / A11 — conversión de frecuencia propia (seno −6 dBFS; residuo = imágenes, alias y ruido)\n");
	const int pairs[2][2] = {{44100, 48000}, {48000, 44100}};
	const double tones[2] = {1000, 19000};
	double worst_gain = 0, worst_resid = -400;
	for (int p = 0; p < 2; p++) {
		resampler_t *r = resample_open(2, pairs[p][0], pairs[p][1]);
		out("    %d -> %d Hz (%d fases, %d coeficientes por salida):\n", pairs[p][0], pairs[p][1], resample_phases(r),
			resample_taps(r));
		resample_close(r);
		for (int t = 0; t < 2; t++) {
			double g, res, lin;
			resample_case(pairs[p][0], pairs[p][1], tones[t], &g, &res, &lin);
			out("      %5.0f Hz: ganancia ±%.4f dB, residuo %.1f dBFS (interpolación lineal de ALSA: %.1f dBFS)\n",
				tones[t], g, res, lin);
			worst_gain = fmax(worst_gain, g);
			worst_resid = fmax(worst_resid, res);
		}
	}
	check("A5.plano", "desvío de la ganancia a 1 y 19 kHz", worst_gain, "dB", 0.01, true);
	check("A5.residuo", "residuo de la conversión (imágenes, alias, ruido)", worst_resid, "dBFS", -100, true);
}

// ---------------------------------------------------------------------------
// A13: external sources through the same chain
// ---------------------------------------------------------------------------

static void test_external(void) {
	out("\nA13 — fuentes externas (receptor, DAC USB, AirPlay, radio) en S24_3LE, 48 kHz\n");
	int rate = 48000;
	long frames = rate;
	sig_t s = {.kind = SIG_SINE, .hz = 997, .dbfs = -1};
	unsigned char *p = must(3 * 2 * (size_t)frames);
	unsigned char *ref = must(3 * 2 * (size_t)frames);
	double *y = must(sizeof(double) * frames);
	for (long i = 0; i < frames; i++) {
		for (int c = 0; c < 2; c++) {
			int32_t v = sig_to_s24_in_32(sig_value(&s, c, i, rate)) / 256;
			unsigned char *b = ref + (i * 2 + c) * 3;
			b[0] = (unsigned char)v, b[1] = (unsigned char)(v >> 8), b[2] = (unsigned char)(v >> 16);
		}
	}

	// ReplayGain belongs to a file's tags: an external stream never gets it.
	neutral();
	replaygain_track(-6.0, 0.5);
	memcpy(p, ref, 3 * 2 * (size_t)frames);
	run_s24_3le(p, frames, 2, rate);
	check("bitperfect.externo", "fuente externa con ReplayGain cargado: intacta", (double)(memcmp(p, ref, 3 * 2 * frames) != 0),
		  "bloques", 0, true);

	// The parametric does apply, at the chain's precision.
	neutral();
	case_shelf105();
	memcpy(p, ref, 3 * 2 * (size_t)frames);
	run_s24_3le(p, frames, 2, rate);
	for (long i = 0; i < frames; i++) {
		const unsigned char *b = p + i * 2 * 3;
		y[i] = (int32_t)((uint32_t)b[0] << 8 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 24) / FS32;
	}
	fit_t o = fit_sine(y, frames / 4, frames, 997, rate);
	out("    PEQ shelf 105 Hz +6 dB: seno a %.2f dBFS, residuo %.1f dBFS\n", db(o.amp), db(o.resid));
	check("A13.externo", "residuo de una fuente externa de 24 bits con PEQ", db(o.resid), "dBFS", -130, true);
	free(p), free(ref), free(y);
}

// ---------------------------------------------------------------------------
// Clipping, A17 among them
// ---------------------------------------------------------------------------

static long clipped_s32(const int32_t *b, long samples) {
	long n = 0;
	for (long i = 0; i < samples; i++) {
		n += (b[i] >= CLAMP32 || b[i] <= -CLAMP32);
	}
	return n;
}

// The loudest sample, in dBFS.
static double peak_s32(const int32_t *b, long samples) {
	double m = 0;
	for (long i = 0; i < samples; i++) {
		m = fmax(m, fabs(b[i] / FS32));
	}
	return db(m);
}

// Returns the output's loudest sample in dBFS, after the first 50 ms.
static double clip_case(const char *id, const char *what, sig_t s, void (*setup)(void)) {
	int rate = 44100;
	long frames = rate;
	int32_t *b = must(sizeof(int32_t) * 2 * frames);
	sig_fill_s32(&s, b, frames, 2, rate, 0);
	long before = clipped_s32(b, 2 * frames);
	neutral();
	setup();
	run_s32(b, frames, 2, rate);
	check(id, what, (double)(clipped_s32(b, 2 * frames) - before), "muestras", 0, true);
	double peak = peak_s32(b + 2 * (rate / 20), 2 * (frames - rate / 20));
	free(b);
	return peak;
}

static void clip_soundfield(void) {
	soundfield_set_width(SOUNDFIELD_WIDTH_MAX);
	soundfield_set_enabled(true);
}
static void clip_peq(void) { peq_one(0, PEQ_TYPE_PEAK, 1000, 120, 100); }
static void clip_geq(void) {
	eq_set_band(5, 12);
	eq_set_enabled(true);
}
static void clip_isp(void) { peq_one(0, PEQ_TYPE_HIGHSHELF, 8000, 60, 70); }
static void clip_mseb(void) {
	mseb_set_value(1, 100);
	mseb_set_value(9, 100);
	mseb_set_enabled(true);
}
static void clip_crossfeed(void) { crossfeed_set_enabled(true); }
static void clip_crossfeed_max(void) {
	crossfeed_set_level(CROSSFEED_LEVEL_MAX);
	crossfeed_set_delay(CROSSFEED_DELAY_MAX);
	crossfeed_set_enabled(true);
}

static void test_clipping(void) {
	out("\nRecortes — ruta de 24 bits, señal a −0.1 dBFS, 44.1 kHz\n");
	clip_case("A17.recortes", "soundfield ancho 2.00, L 997 Hz y R 1499 Hz",
			  (sig_t){.kind = SIG_SINE, .hz = 997, .dbfs = -0.1, .right = SIG_RIGHT_TONE, .right_hz = 1499},
			  clip_soundfield);
	double peq_peak = clip_case("recortes.peq", "PEQ pico 1 kHz +12 dB con un seno de 1 kHz",
								(sig_t){.kind = SIG_SINE, .hz = 1000, .dbfs = -0.1}, clip_peq);
	// The equaliser's own guard keeps ordinary music under the soft limiter's
	// knee (-0.5 dBFS): the limiter is a net for what the guard cannot see,
	// not a part of the sound.
	out("    PEQ +12 dB, seno a −0.1 dBFS: pico de salida %.2f dBFS\n", peq_peak);
	check("limitador.intacto", "pico de un seno a −0.1 dBFS con PEQ +12 dB (bajo la rodilla, −0.5 dBFS)", peq_peak,
		  "dBFS", -0.5, true);
	clip_case("recortes.geq", "EQ gráfico 1 kHz +12 dB con un seno de 1 kHz",
			  (sig_t){.kind = SIG_SINE, .hz = 1000, .dbfs = -0.1}, clip_geq);
	double isp_peak = clip_case("recortes.isp", "PEQ shelf agudos 8 kHz +6 dB, picos entre muestras",
								(sig_t){.kind = SIG_ISP, .dbfs = -0.1}, clip_isp);
	out("    picos entre muestras con shelf +6 dB: el limitador deja el pico en %.2f dBFS\n",
		isp_peak);
	clip_case("recortes.mseb", "MSEB graves y aire +100, barrido", (sig_t){.kind = SIG_SWEEP, .dbfs = -0.1, .seconds = 1.0},
			  clip_mseb);
	clip_case("recortes.crossfeed", "crossfeed, L y R en contrafase",
			  (sig_t){.kind = SIG_SINE, .hz = 997, .dbfs = -0.1, .right = SIG_RIGHT_INVERT}, clip_crossfeed);
	clip_case("recortes.crossfeed_max", "crossfeed 100 % y 600 µs, contrafase a 595 Hz (donde más sube)",
			  (sig_t){.kind = SIG_SINE, .hz = 595, .dbfs = -0.1, .right = SIG_RIGHT_INVERT}, clip_crossfeed_max);
}

// ---------------------------------------------------------------------------
// A16: moving an EQ band while it plays
// ---------------------------------------------------------------------------

static void test_eq_click(void) {
	out("\nA16 — mover una banda del PEQ mientras suena (pico 1 kHz de −3 a +3 dB, seno 1 kHz −6 dBFS)\n");
	int rate = 44100;
	long frames = rate * 3 / 2;
	long change = (rate / BLOCK) * BLOCK; // the period boundary just before 1 s
	sig_t s = {.kind = SIG_SINE, .hz = 1000, .dbfs = -6};
	int32_t *b = must(sizeof(int32_t) * 2 * frames);
	sig_fill_s32(&s, b, frames, 2, rate, 0);
	neutral();
	peq_one(0, PEQ_TYPE_PEAK, 1000, -30, 100);
	run_s32(b, change, 2, rate);
	peq_one(0, PEQ_TYPE_PEAK, 1000, 30, 100);
	run_s32(b + change * 2, frames - change, 2, rate);

	// Eighth-order Butterworth high-pass at 8 kHz: the 1 kHz tone falls ~145 dB,
	// a click does not.
	const double qs[4] = {0.50979558, 0.60134489, 0.89997622, 2.56291545};
	dbq_t hp[4];
	for (int k = 0; k < 4; k++) {
		hp[k] = rbj(R_HIGHPASS, 8000, 0, qs[k], rate);
	}
	double steady = 0, burst = 0;
	for (long i = 0; i < frames; i++) {
		double v = b[i * 2] / FS32;
		for (int k = 0; k < 4; k++) {
			v = dbq_run(&hp[k], v);
		}
		if (i > rate * 4 / 10 && i < change) {
			steady = fmax(steady, fabs(v));
		} else if (i >= change && i < change + rate / 20) {
			burst = fmax(burst, fabs(v));
		}
	}
	out("    sobre 8 kHz: %.1f dBFS en estado estable, %.1f dBFS en los 50 ms tras el cambio\n", db(steady), db(burst));
	check("A16.clic", "pico sobre 8 kHz tras mover la banda", db(burst), "dBFS", -100, true);
	free(b);
}

// ---------------------------------------------------------------------------
// DSD to PCM: A10 (gain and clamp) and A4 (droop)
// ---------------------------------------------------------------------------

static void put32(unsigned char *p, uint32_t v) {
	for (int i = 0; i < 4; i++) {
		p[i] = (unsigned char)(v >> (8 * i));
	}
}
static void put64(unsigned char *p, uint64_t v) {
	put32(p, (uint32_t)v);
	put32(p + 4, (uint32_t)(v >> 32));
}

// A stereo .dsf of one tone through a second-order sigma-delta modulator.
// `modulation` is of the stream's range: SACD's 0 dB is 0.5.
static void write_dsf(const char *path, uint32_t rate, double seconds, double hz, double modulation) {
	const uint64_t block = 4096;
	uint64_t bits = (uint64_t)(rate * seconds) / 8 * 8;
	uint64_t bytes = bits / 8;
	uint64_t blocks = (bytes + block - 1) / block;
	uint64_t data = blocks * block * 2;

	unsigned char head[92] = {0};
	memcpy(head, "DSD ", 4);
	put64(head + 4, 28);
	put64(head + 12, 92 + data);
	memcpy(head + 28, "fmt ", 4);
	put64(head + 32, 52);
	put32(head + 40, 1);
	put32(head + 48, 2);
	put32(head + 52, 2);
	put32(head + 56, rate);
	put32(head + 60, 1); // LSB first
	put64(head + 64, bits);
	put32(head + 72, (uint32_t)block);
	memcpy(head + 80, "data", 4);
	put64(head + 84, 12 + data);

	unsigned char *ch = must((size_t)(blocks * block));
	double i1 = 0, i2 = 0, y = 0;
	for (uint64_t n = 0; n < bits; n++) {
		double x = modulation * sin(2 * M_PI * hz * (double)n / rate);
		i1 += x - y;
		i2 += i1 - y;
		y = i2 >= 0 ? 1.0 : -1.0;
		if (y > 0) {
			ch[n / 8] |= (unsigned char)(1u << (n % 8));
		}
	}
	FILE *f = fopen(path, "wb");
	if (!f) {
		fprintf(rep, "bench: cannot write %s\n", path);
		exit(2);
	}
	fwrite(head, 1, sizeof(head), f);
	for (uint64_t b = 0; b < blocks; b++) {
		for (int c = 0; c < 2; c++) { // the same stream on both channels
			fwrite(ch + b * block, 1, block, f);
		}
	}
	fclose(f);
	free(ch);
}

typedef struct {
	double amp;	  // fitted, of full scale
	double peak;  // largest sample, of full scale
	long clipped; // samples at the clamp
} dsd_result_t;

static dsd_result_t dsd_measure(const char *dir, int multiple, double hz, double modulation) {
	char path[600];
	snprintf(path, sizeof(path), "%s/audiobench.dsf", dir);
	write_dsf(path, 44100u * (uint32_t)multiple, 0.3, hz, modulation);
	dsd_file_t *d = dsd_open(path);
	dsd_result_t r = {0};
	if (!d || !dsd_to_pcm(d)) {
		fprintf(rep, "bench: dsd_open/dsd_to_pcm failed\n");
		exit(2);
	}
	uint64_t total = dsd_total_frames(d);
	int32_t *pcm = must(sizeof(int32_t) * 2 * (size_t)total);
	uint64_t got = dsd_read(d, total, pcm);
	dsd_close(d);
	unlink(path);
	double *y = must(sizeof(double) * (size_t)got);
	chan_s32(pcm, (long)got, 2, 0, y);
	long from = (long)got / 5;
	r.amp = fit_sine(y, from, (long)got, hz, 176400).amp;
	int32_t top = 0;
	for (long i = from; i < (long)got; i++) {
		int32_t v = pcm[i * 2] < 0 ? -pcm[i * 2] : pcm[i * 2];
		top = v > top ? v : top;
	}
	r.peak = top / FS32;
	// The clamp sits at full scale less the step of the filter's sums: a peak
	// that close to full scale is the clamp, and every sample at it was cut.
	if (top > (int32_t)(FS32 - 65536.0 - 1)) {
		for (long i = from; i < (long)got; i++) {
			r.clipped += (pcm[i * 2] == top || pcm[i * 2] == -top);
		}
	}
	free(pcm), free(y);
	return r;
}

static void test_dsd(const char *dir) {
	out("\nA10 — DSD a PCM: margen sobre el 0 dB de SACD (50 %% de modulación), DSD64, 1 kHz\n");
	dsd_result_t full = dsd_measure(dir, 64, 1000, 0.5);
	out("    0 dB SACD: seno a %.2f dBFS, pico %.2f dBFS, %ld muestras en el tope\n", db(full.amp), db(full.peak),
		full.clipped);
	check("A10.margen", "margen sobre el 0 dB de SACD antes del tope", -db(full.amp), "dB", 3.0, false);
	dsd_result_t over = dsd_measure(dir, 64, 1000, 0.6);
	out("    +1.6 dB SACD: seno a %.2f dBFS, %ld muestras en el tope\n", db(over.amp), over.clipped);
	check("A10.recortes", "muestras recortadas con +1.6 dB sobre el 0 dB de SACD", (double)over.clipped, "muestras", 0,
		  true);

	out("\nA4 — DSD512 a PCM por los jacks: caída a 20 kHz contra 1 kHz (25 %% de modulación)\n");
	dsd_result_t k1 = dsd_measure(dir, 512, 1000, 0.25);
	dsd_result_t k20 = dsd_measure(dir, 512, 20000, 0.25);
	double droop = db(k20.amp / k1.amp);
	out("    1 kHz %.2f dBFS, 20 kHz %.2f dBFS\n", db(k1.amp), db(k20.amp));
	check("A4.caida20k", "caída a 20 kHz", fabs(droop), "dB", 0.1, true);
}

// ---------------------------------------------------------------------------
// The known failures
// ---------------------------------------------------------------------------

#define MAX_KNOWN 64
static char known[MAX_KNOWN][40];
static int nknown;

static void load_known(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[256];
	while (fgets(line, sizeof(line), f) && nknown < MAX_KNOWN) {
		char *p = line;
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '#' || *p == '\n' || *p == 0) {
			continue;
		}
		size_t n = strcspn(p, " \t\n#");
		if (n >= sizeof(known[0])) {
			n = sizeof(known[0]) - 1;
		}
		memcpy(known[nknown], p, n);
		known[nknown][n] = 0;
		nknown++;
	}
	fclose(f);
}

static bool is_known(const char *id) {
	for (int i = 0; i < nknown; i++) {
		if (strcmp(known[i], id) == 0) {
			return true;
		}
	}
	return false;
}

// ---------------------------------------------------------------------------
// --senales: the signals as WAV files, to listen to or to play in the simulator
// ---------------------------------------------------------------------------

static void wav_header(FILE *f, int rate, int bits, uint32_t data_bytes) {
	unsigned char h[44] = {0};
	memcpy(h, "RIFF", 4);
	put32(h + 4, 36 + data_bytes);
	memcpy(h + 8, "WAVEfmt ", 8);
	put32(h + 16, 16);
	h[20] = 1;
	h[22] = 2;
	put32(h + 24, (uint32_t)rate);
	put32(h + 28, (uint32_t)(rate * 2 * bits / 8));
	h[32] = (unsigned char)(2 * bits / 8);
	h[34] = (unsigned char)bits;
	memcpy(h + 36, "data", 4);
	put32(h + 40, data_bytes);
	fwrite(h, 1, sizeof(h), f);
}

static int write_signals(const char *dir) {
	struct {
		const char *name;
		sig_t s;
	} list[] = {
		{"seno997-0dB", {.kind = SIG_SINE, .hz = 997, .dbfs = 0}},
		{"seno997-20dB", {.kind = SIG_SINE, .hz = 997, .dbfs = -20}},
		{"seno997-60dB", {.kind = SIG_SINE, .hz = 997, .dbfs = -60}},
		{"multitono", {.kind = SIG_MULTITONE, .dbfs = -1}},
		{"barrido", {.kind = SIG_SWEEP, .dbfs = -6, .seconds = 5.0}},
		{"ruido", {.kind = SIG_NOISE, .dbfs = -12, .right = SIG_RIGHT_NOISE}},
		{"silencio", {.kind = SIG_SILENCE}},
		{"picos-entre-muestras", {.kind = SIG_ISP, .dbfs = -0.1}},
	};
	for (size_t k = 0; k < sizeof(list) / sizeof(list[0]); k++) {
		for (int r = 0; r < NRATES; r++) {
			for (int bits = 16; bits <= 24; bits += 8) {
				char path[700];
				snprintf(path, sizeof(path), "%s/%s-%dk-%dbit.wav", dir, list[k].name, RATES[r] / 1000, bits);
				FILE *f = fopen(path, "wb");
				if (!f) {
					fprintf(stderr, "no se pudo escribir %s\n", path);
					return 1;
				}
				long frames = 5L * RATES[r];
				wav_header(f, RATES[r], bits, (uint32_t)(frames * 2 * bits / 8));
				for (long i = 0; i < frames; i++) {
					for (int c = 0; c < 2; c++) {
						double v = sig_value(&list[k].s, c, i, RATES[r]);
						if (bits == 16) {
							int16_t x = sig_to_s16(v);
							fwrite(&x, 2, 1, f);
						} else {
							int32_t x = sig_to_s24_in_32(v) / 256;
							unsigned char p[3] = {(unsigned char)x, (unsigned char)(x >> 8), (unsigned char)(x >> 16)};
							fwrite(p, 1, 3, f);
						}
					}
				}
				fclose(f);
			}
		}
	}
	printf("señales escritas en %s\n", dir);
	return 0;
}

// ---------------------------------------------------------------------------

int main(int argc, char **argv) {
	if (argc == 3 && strcmp(argv[1], "--senales") == 0) {
		return write_signals(argv[2]);
	}
	const char *dir = argc > 1 ? argv[1] : "build_test";
	const char *known_path = argc > 2 ? argv[2] : "tools/audiobench-conocidos.txt";

	// The modules talk on stdout and stderr (ReplayGain, eq rebuilds, the fade
	// switch); the report keeps the real stdout and the chatter goes to a log.
	char path[600];
	rep = fdopen(dup(1), "w");
	snprintf(path, sizeof(path), "%s/audiobench-modulos.log", dir);
	if (!freopen(path, "w", stdout) || !freopen(path, "a", stderr)) {
		fprintf(rep, "bench: cannot write %s\n", path);
		return 2;
	}
	snprintf(path, sizeof(path), "%s/audiobench.txt", dir);
	rep_file = fopen(path, "w");
	load_known(known_path);

	snprintf(path, sizeof(path), "%s/audiobench.ini", dir);
	unlink(path);
	config_init(path);
	eq_init();

	out("Banco de audio — código real de dsp.c (con eq.c y replaygain.c) y dsd.c\n");
	test_bitperfect();
	test_eq_noise();
	test_16bit_requant();
	test_eq_response();
	test_dc();
	test_fade_steps();
	test_crossfeed_centre();
	test_replaygain_levels();
	test_float_decode();
	test_downmix();
	test_speed();
	test_resample();
	test_external();
	test_clipping();
	test_eq_click();
	test_dsd(dir);

	int pass = 0, known_fail = 0, new_fail = 0, fixed = 0;
	for (int i = 0; i < nresults; i++) {
		bool k = is_known(results[i].id);
		if (results[i].pass) {
			pass++;
			fixed += k;
		} else {
			k ? known_fail++ : new_fail++;
		}
	}
	out("\n%d pruebas: %d pasan, %d fallan y ya se sabía.\n", nresults, pass, known_fail);
	for (int i = 0; i < nresults; i++) {
		bool k = is_known(results[i].id);
		if (!results[i].pass && !k) {
			out("FALLO NUEVO: %s (%s)\n", results[i].id, results[i].what);
		}
		if (results[i].pass && k) {
			out("ARREGLADO: %s ya pasa; quítalo de %s\n", results[i].id, known_path);
		}
	}
	for (int i = 0; i < nknown; i++) {
		bool seen = false;
		for (int j = 0; j < nresults; j++) {
			seen |= strcmp(known[i], results[j].id) == 0;
		}
		if (!seen) {
			out("AVISO: %s está en %s pero no hay prueba con ese nombre\n", known[i], known_path);
		}
	}
	snprintf(path, sizeof(path), "%s/audiobench.ini", dir);
	unlink(path);
	if (rep_file) {
		fclose(rep_file);
	}
	fflush(rep);
	return (new_fail || fixed) ? 1 : 0;
}
