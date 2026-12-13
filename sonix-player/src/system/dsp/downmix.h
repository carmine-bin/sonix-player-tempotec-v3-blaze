#ifndef DOWNMIX_H
#define DOWNMIX_H

// Files with more than two channels, folded into stereo by the player (A12).
//
// The output here is a stereo DAC, so a 5.1 FLAC has to be mixed down
// somewhere. Up to 1.3.0.7 that was alsa's plug, whose default table sends the
// third channel and the fifth to the left and the fourth and sixth to the
// right: in 5.1 order that is the centre only on the left and the LFE only on
// the right, each averaged with the rest.
//
// The mix is ITU-R BS.775's: centre and surrounds at -3 dB into both sides of
// their own, a back centre at -6 dB into both, the LFE left out (headphones
// have the bass already, and summed it is the first thing to clip). Then
// normalised by the sum of one side's coefficients, so a mix of channels all
// at full scale still fits: 5.1 plays 7.7 dB under its front channels.
//
// Channel order is the one FLAC, WavPack and a WAV without a channel mask all
// use (SMPTE): FL FR FC LFE BL BR for 5.1, FL FR FC LFE BC SL SR for 6.1, FL
// FR FC LFE BL BR SL SR for 7.1. Three channels are FL FR FC, four FL FR BL
// BR, five FL FR FC BL BR.
//
// In place: `frames` frames of `channels` interleaved samples become `frames`
// stereo frames at the start of the same buffer. Nothing for one or two
// channels. Up to eight.

#include <stdbool.h>
#include <stdint.h>

#define DOWNMIX_MAX_CHANNELS 8

bool downmix_needed(int channels);

// The gain of source channel `c` of `channels` into the left (side 0) or the
// right (side 1), normalisation included. For the self-check.
double downmix_gain(int channels, int c, int side);

void downmix_s16(int16_t *buf, int frames, int channels);
void downmix_s32(int32_t *buf, int frames, int channels);
void downmix_f32(float *buf, int frames, int channels);

#endif // DOWNMIX_H
