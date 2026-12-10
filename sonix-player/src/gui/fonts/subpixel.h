#ifndef SUBPIXEL_H
#define SUBPIXEL_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

// Sharper text on a panel with few pixels to the inch.
//
// Two things, each with its own setting:
//
//  - Subpixels: every pixel of an LCD is three stripes side by side, red,
//    green and blue. Drawing a glyph's edges on the stripes rather than on
//    whole pixels gives text three times the horizontal resolution, which is
//    where a 320 px wide panel loses most of it: the vertical strokes of the
//    letters. Needs the order of the stripes, which is the panel's; turned
//    through 180 degrees it reads the other way round, and the blend follows
//    (display_set_rotated() draws the whole screen again).
//
//  - Contrast: a curve on each glyph's coverage that steepens its edges, so
//    small text reads less grey and less soft.
//
// Both are applied when a glyph is rendered and kept with it, so a frame costs
// what it did; the stripes cost one blend per colour instead of one per pixel.
// Off, and contrast at 0, every glyph is LVGL's own and drawn as before.

typedef enum {
	SUBPIXEL_OFF = 0,
	SUBPIXEL_RGB = 1, // red on the left, as seen with the picture upright and not turned
	SUBPIXEL_BGR = 2,
} subpixel_order_t;

#define SUBPIXEL_CONTRAST_MAX 2

// Reads [screen] text_subpixel and text_contrast, the defaults coming from the
// model (sysinfo). Before any face is adopted.
void subpixel_init(void);

// Takes over the glyphs of a face fonts.c or the e-book reader just created
// with lv_freetype_font_create(..., BITMAP, ..., NORMAL). A face of any other
// kind is left alone.
void subpixel_adopt(lv_font_t *font);

// glyphwarm.c: renders ahead the bitmap the label drawer will ask for. false
// when the glyph is LVGL's to warm.
bool subpixel_warm(lv_font_glyph_dsc_t *g);

subpixel_order_t subpixel_order(void);
int subpixel_contrast(void);

// Apply at once: the screen is drawn again. Not saved; the caller does that.
void subpixel_set_order(subpixel_order_t order);
void subpixel_set_contrast(int level);

#endif /* SUBPIXEL_H */
