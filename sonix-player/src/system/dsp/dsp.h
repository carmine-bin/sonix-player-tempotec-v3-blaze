#ifndef DSP_H
#define DSP_H

// Every sample the player changes is changed here, once.
//
// A block comes in as the output takes it -- S16, S32 (24-bit sources
// left-justified) or S24_3LE -- and goes out in the same format and the same
// buffer. In between it is double on [-1, 1), and runs through:
//
//     ReplayGain -> MSEB, graphic EQ, parametric -> soundfield -> crossfeed
//                -> mono -> balance -> fade
//
// and then one reduction to the output's depth: rounded at 32 and 24 bits,
// TPDF-dithered at 16. Up to 1.3.0.7 every effect converted and truncated on
// its own, and the 16-bit path requantised up to five times without dither.
//
// When nothing in that list would change the block -- every effect off, flat,
// or behind Direct, no ReplayGain correction, no fade -- the block is left
// exactly as it came: bit-perfect, not a round trip through double.
//
// The settings stay where they were (eq.h, replaygain.h, audio_set_fade());
// the per-sample halves of the effects are in src/system/audio/effects.h.
//
// Audio thread only. The effects keep one state (the filters' memory, the
// crossfeed line), so two streams must not run through here at once; the
// decode loop and an external source never play together.

#include <stdbool.h>
#include <stdint.h>

typedef struct {
	int rate;	   // the rate the block plays at (after any decimation)
	int channels;
	bool replaygain; // the track's correction applies: local tracks, not external sources
	// The fade's gain at the block's first frame and just past its last, ramped
	// in between frame by frame. 1.0 and 1.0 when there is no fade.
	double fade_from;
	double fade_to;
} dsp_block_t;

// A new track, a seek, a new external stream: what the effects remember of
// the previous position (the crossfeed's delay line) is cleared.
void dsp_reset(void);

// Whether the chain would change this block. False means a process call
// would return it untouched.
bool dsp_alters(const dsp_block_t *block);

// The depth a source of `source_bits` should be played at: 32 when it has
// more than 16 bits, and also when an effect or ReplayGain will change it --
// the effects' result has more than 16 bits in it, and taking it back to 16
// throws the difference away as noise.
int dsp_output_bits(int source_bits, bool replaygain);

void dsp_process_s16(int16_t *frames, int frame_count, const dsp_block_t *block);
void dsp_process_s32(int32_t *frames, int frame_count, const dsp_block_t *block);
void dsp_process_s24_3le(unsigned char *frames, int frame_count, const dsp_block_t *block);

// From a decoder's floats (full scale at 1.0, peaks over it kept) to S32, the
// chain in between: what goes over full scale is brought down by ReplayGain or
// an equaliser before the one reduction, not clipped on the way in (A6). With
// nothing in the chain the floats are only rounded and clamped. `in` and `out`
// may not overlap.
void dsp_process_f32_to_s32(const float *in, int32_t *out, int frame_count, const dsp_block_t *block);

// The fade between tracks: the first `seconds` of a track rise out of silence
// and the last ones fall into it. The gain for a position in a track, 1.0
// everywhere but the two ends (and everywhere when off).
void dsp_fade_set(bool enabled, int seconds);
bool dsp_fade_enabled(void);
double dsp_fade_gain(double pos_secs, double total_secs);

#endif // DSP_H
