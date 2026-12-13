#include "replaygain.h"

#include "src/system/core/config.h"
#include "src/system/playback/playlist.h"

#include <math.h>
#include <stdio.h>

// See replaygain.h for what this is and why nothing is analysed here.

// Bounds on the correction. A tag asking for more than +12 dB is either wrong
// or a very quiet recording; either way that much boost is dangerous once the
// next, untagged track starts.
#define GAIN_MAX_DB 12.0
#define GAIN_MIN_DB (-30.0)

// The gain, in Q15: 32768 is untouched. Read on the audio thread, written on
// the interface thread at each track change -- a single aligned int, and the
// worst a torn read could do is apply the previous track's gain to one block.
static volatile int gain_q15 = 32768;
static volatile double gain_factor = 1.0; // the same gain, as dsp.c multiplies by it
static volatile int active;
static volatile int bypass; // Direct (eq.h): the correction is known and not applied
static volatile double current_db;

replaygain_mode_t replaygain_mode(void) {
	long value = config_get_int("audio", "replaygain", REPLAYGAIN_OFF);
	if (value != REPLAYGAIN_TRACK && value != REPLAYGAIN_ALBUM && value != REPLAYGAIN_TRACK_WHEN_SHUFFLED) {
		return REPLAYGAIN_OFF;
	}
	return (replaygain_mode_t)value;
}

void replaygain_set_mode(replaygain_mode_t mode) {
	config_set_int("audio", "replaygain", (long)mode);
	config_save();
}

static int clamp_level(int tenths, int min, int max) {
	if (tenths < min) {
		tenths = min;
	}
	if (tenths > max) {
		tenths = max;
	}
	int step = REPLAYGAIN_LEVEL_STEP;
	return ((tenths < 0 ? tenths - step / 2 : tenths + step / 2) / step) * step;
}

int replaygain_preamp_tenths(void) {
	return clamp_level((int)config_get_int("audio", "replaygain_preamp", 0), REPLAYGAIN_PREAMP_MIN,
					   REPLAYGAIN_PREAMP_MAX);
}

void replaygain_set_preamp_tenths(int tenths) {
	config_set_int("audio", "replaygain_preamp", clamp_level(tenths, REPLAYGAIN_PREAMP_MIN, REPLAYGAIN_PREAMP_MAX));
	config_save();
}

int replaygain_untagged_tenths(void) {
	return clamp_level((int)config_get_int("audio", "replaygain_untagged", 0), REPLAYGAIN_UNTAGGED_MIN,
					   REPLAYGAIN_UNTAGGED_MAX);
}

void replaygain_set_untagged_tenths(int tenths) {
	config_set_int("audio", "replaygain_untagged",
				   clamp_level(tenths, REPLAYGAIN_UNTAGGED_MIN, REPLAYGAIN_UNTAGGED_MAX));
	config_save();
}

void replaygain_load(const song_metadata_t *meta) {
	replaygain_mode_t mode = replaygain_mode();

	gain_q15 = 32768;
	gain_factor = 1.0;
	active = 0;
	current_db = 0;

	if (!meta || mode == REPLAYGAIN_OFF) {
		return;
	}

	if (mode == REPLAYGAIN_TRACK_WHEN_SHUFFLED) {
		playback_mode_t playback_mode = (playback_mode_t)config_get_int("player", "playback_mode", 0);
		if ( playback_mode == PLAYBACK_MODE_SHUFFLE || playback_mode == PLAYBACK_MODE_SHUFFLE_REPEAT ) {
			mode = REPLAYGAIN_TRACK;
		} else {
			mode = REPLAYGAIN_ALBUM;
		}
	}

	double db;
	double peak;
	if (mode == REPLAYGAIN_ALBUM && meta->has_album_gain) {
		db = meta->album_gain_db;
		peak = meta->album_peak;
	} else if (meta->has_track_gain) {
		// Album mode falls back to the track figure rather than to nothing: a
		// file tagged by a track-only tagger is still better corrected than
		// left alone, and it is what every other player does.
		db = meta->track_gain_db;
		peak = meta->track_peak;
	} else if (meta->has_album_gain) {
		db = meta->album_gain_db;
		peak = meta->album_peak;
	} else {
		// No tags: the gain set for untagged files, with no peak to go by
		// (the chain's soft limiter is the guard then), or nothing at 0 dB.
		db = replaygain_untagged_tenths() / 10.0;
		peak = 0.0;
		if (db == 0.0) {
			return;
		}
	}
	if (meta->has_track_gain || meta->has_album_gain) {
		db += replaygain_preamp_tenths() / 10.0;
	}

	if (db > GAIN_MAX_DB) {
		db = GAIN_MAX_DB;
	}
	if (db < GAIN_MIN_DB) {
		db = GAIN_MIN_DB;
	}

	double factor = pow(10.0, db / 20.0);

	// The peak keeps the correction from clipping: a track measured at 0.95
	// full scale takes a few tenths of a decibel before its loudest sample
	// reaches the ceiling, and going past it is more audible than the loudness
	// difference. The ceiling is -0.5 dBFS, where the chain's soft limiter
	// starts (src/system/dsp/dsp.c), so a corrected track never reaches it.
	const double ceiling = 0.94406087628592339; // -0.5 dBFS
	if (peak > 0.0 && factor * peak > ceiling) {
		factor = ceiling / peak;
		db = 20.0 * log10(factor);
	}

	int q = (int)(factor * 32768.0 + 0.5);
	if (q < 1) {
		q = 1;
	}
	if (q > 32768 * 4) {
		q = 32768 * 4; // +12 dB, the ceiling above, expressed in the same units
	}

	gain_q15 = q;
	gain_factor = factor;
	current_db = db;
	active = (q != 32768);

	printf("replaygain: %s %+.2f dB (peak %.4f)\n",
		   !meta->has_track_gain && !meta->has_album_gain ? "untagged"
		   : mode == REPLAYGAIN_ALBUM					   ? "album"
														   : "track",
		   db, peak);
}

bool replaygain_active(void) { return active != 0 && !bypass; }

void replaygain_set_bypass(bool on) { bypass = on ? 1 : 0; }
double replaygain_current_db(void) { return current_db; }

double replaygain_gain(void) {
	if (!active || bypass) {
		return 1.0;
	}
	return gain_factor;
}
