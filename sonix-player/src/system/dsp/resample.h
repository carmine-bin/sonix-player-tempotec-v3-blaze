#ifndef RESAMPLE_H
#define RESAMPLE_H

// Sample-rate conversion of the player's own, for the two places where alsa
// would otherwise do it with a straight line between neighbouring samples:
// Bluetooth headphones that run at another rate than the track (A5), and an
// output that does not take the track's rate at all (A11).
//
// A polyphase windowed sinc at the exact ratio of the two rates (44.1 to 48
// kHz is 160/147: 160 phases, each output computed from the one it needs, no
// interpolation between phases). Kaiser window for ~100 dB of rejection; flat
// to 20 kHz (or to 0.45 of the lower rate, below 44.1 kHz), the transition
// mirrored about that rate's Nyquist so that whatever folds over lands above
// 20 kHz. The length follows from that: 70-80 input samples a output frame at
// 44.1 / 48 kHz, more when going down from a high rate.
//
// Interleaved S32 in and out, 1 or 2 channels, any pair of rates from 8 to
// 768 kHz whose ratio needs no more than RESAMPLE_MAX_PHASES phases. Linear
// phase: the output lags by half the filter, under a millisecond.

#include <stdbool.h>
#include <stdint.h>

#define RESAMPLE_MAX_PHASES 2048

typedef struct resampler resampler_t;

// NULL when the rates or channels are out of range, the ratio needs too many
// phases, or memory ran out.
resampler_t *resample_open(int channels, int in_rate, int out_rate);
void resample_close(resampler_t *r);

// Forgets the history: after a seek, a pause that rewound, a new track.
void resample_reset(resampler_t *r);

// How many output frames `in_frames` input frames can make at most.
int resample_max_out(const resampler_t *r, int in_frames);

// Converts `in_frames` frames from `in` into `out`, which must hold
// resample_max_out(in_frames) frames; returns how many it wrote. `in` and
// `out` may not overlap.
int resample_s32(resampler_t *r, const int32_t *in, int in_frames, int32_t *out);

// For the self-check and the log: the filter's length in input samples and
// its phase count.
int resample_taps(const resampler_t *r);
int resample_phases(const resampler_t *r);

#endif // RESAMPLE_H
