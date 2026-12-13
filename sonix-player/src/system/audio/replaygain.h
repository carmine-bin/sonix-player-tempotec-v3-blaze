#ifndef REPLAYGAIN_H
#define REPLAYGAIN_H

#include <stdbool.h>
#include <stdint.h>

#include "src/system/library/metadata.h"

// ReplayGain: playing a whole card at one loudness.
//
// Whoever tagged the file worked out its loudness once and wrote the
// correction into the tags; the player applies it. Nothing is analysed here --
// an analysis pass over a card of music is minutes of work this device should
// not be doing.
//
// Four states, the same three the stock player offers and an extra option
// (`settings_replaygain_vg_off` / `_track` / `_album` in its binary): off, per
// track, per album, track when shuffled. Track and album are not degrees of 
// strictness: correcting each track of a record separately flattens a movement 
// the producer meant to be quiet, so an album is corrected by one figure and a 
// shuffle by each track's own.
// 'Track when shuffled' uses track gain if shuffle mode is on, album gain 
// otherwise.

typedef enum {
	REPLAYGAIN_OFF = 0,
	REPLAYGAIN_TRACK = 1,
	REPLAYGAIN_ALBUM = 2,
	REPLAYGAIN_TRACK_WHEN_SHUFFLED = 3,
} replaygain_mode_t;

replaygain_mode_t replaygain_mode(void);
void replaygain_set_mode(replaygain_mode_t mode);

// Called at each track change with what the tags said. Works out the gain once
// and hands it to the audio thread: the tag's figure plus the preamp, or, for a
// file with no ReplayGain tags, the gain set for untagged files (0 dB, which
// leaves it untouched, unless set otherwise). Opus files' R128 tags count as
// ReplayGain (metadata.c converts them).
void replaygain_load(const song_metadata_t *meta);

// The two levels around the tags (A7), in tenths of a dB, saved to the config.
// Rockbox, foobar2000 and Poweramp offer the same two; 0 dB is their default
// and this one's. The preamp moves every tagged track by the same amount, to
// taste or to sit beside other players' levels. The untagged gain is what a
// file with no tags gets instead of nothing: mixed with tagged tracks, which
// typically come down 6-9 dB, an untagged one otherwise plays several dB
// louder than the rest. Neither applies with ReplayGain off.
#define REPLAYGAIN_PREAMP_MIN (-60)
#define REPLAYGAIN_PREAMP_MAX 60
#define REPLAYGAIN_UNTAGGED_MIN (-150)
#define REPLAYGAIN_UNTAGGED_MAX 0
#define REPLAYGAIN_LEVEL_STEP 5
int replaygain_preamp_tenths(void);
void replaygain_set_preamp_tenths(int tenths); // clamped and snapped to the step
int replaygain_untagged_tenths(void);
void replaygain_set_untagged_tenths(int tenths);

// What is being applied right now, in dB, and whether anything is. For the
// interface to be able to say so.
bool replaygain_active(void);

// Direct (eq.h): the correction stays loaded for each track and is not applied
// while this is on, and replaygain_active() answers no.
void replaygain_set_bypass(bool on);
double replaygain_current_db(void);

// The gain to multiply the samples by, 1.0 when nothing is applied (off, no
// usable tag, or Direct). Read by src/system/dsp/dsp.c on the audio thread.
double replaygain_gain(void);

#endif /* REPLAYGAIN_H */
