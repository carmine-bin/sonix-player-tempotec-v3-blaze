#ifndef EFFECTS_H
#define EFFECTS_H

// The per-sample half of the effects whose settings live in eq.h and
// replaygain.h. Only src/system/dsp/dsp.c calls these: it converts a block to
// double once, runs it through them in order, and converts it back once.
//
// Every buffer is interleaved double on samples scaled to [-1, 1), at most
// FX_PASS_FRAMES frames. Audio thread only. Each *_active() says whether its
// effect would change a block of that many channels right now; the runs
// assume it said yes.

#include <stdbool.h>

#define FX_PASS_FRAMES 256

// The graphic equaliser, the parametric and MSEB. The prepare rebuilds the
// coefficients when a setting or the rate changed, so call it at the start of
// every block, before the run.
bool eq_dsp_prepare(int channels, int sample_rate);
void eq_dsp_run(double *buf, int n, int channels, int sample_rate);

// The rest are stereo only.
bool soundfield_dsp_active(int channels);
void soundfield_dsp_run(double *buf, int n);

bool crossfeed_dsp_active(int channels);
void crossfeed_dsp_run(double *buf, int n, int sample_rate);

bool mono_dsp_active(int channels);
void mono_dsp_run(double *buf, int n);

bool balance_dsp_active(int channels);
void balance_dsp_run(double *buf, int n);

// Whether any of the above is switched on at a setting that changes the sound,
// from the settings alone (no rate needed): for choosing an output depth
// before a stream opens. Direct on answers no.
bool effects_settings_alter(void);

#endif // EFFECTS_H
