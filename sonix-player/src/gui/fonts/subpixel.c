// Sharper text on a panel with few pixels to the inch: see subpixel.h for what
// and why. This file is the how.
//
// Glyphs. An adopted face keeps LVGL's metrics -- advance, kerning, the box --
// and gets its bitmaps from here: the outline FreeType hinted, rasterised by
// FreeType's own smooth renderer either at the pixel grid (grey, A8) or three
// times as wide (the stripes), filtered across the stripes with FreeType's
// default LCD weights, and put through the contrast curve. The filter spreads
// an edge over two neighbouring stripes, so with the stripes on the box grows
// by a pixel each side and starts one further left. They are kept in an LRU of
// their own, bounded in bytes.
//
// Drawing. LVGL draws text through lv_draw_sw_label() and lv_draw_sw_letter(),
// whose per-glyph callback is static. Both are taken at the linker (--wrap,
// LVGL_FAST_WRAP in the Makefile) as lvglfast.c does, so no LVGL source is
// touched, and replaced by the same code with one more case: a striped glyph
// on an opaque RGB565, RGB888 or XRGB8888 layer, or an ARGB8888 one where the
// layer is already opaque, is blended one colour at a time. Anywhere else --
// a rotated label, a layer with see-through pixels, a canvas of another format
// -- the glyph is drawn grey from the same box, as LVGL would have drawn it.
//
// With the stripes off the wrapped functions are LVGL's own; with the contrast
// at 0 as well the bitmaps are too.

#include "subpixel.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

#include "lvgl/lvgl.h"
#include "lvgl/src/draw/lv_draw_label_private.h"
#include "lvgl/src/draw/lv_draw_private.h"
#include "lvgl/src/draw/sw/blend/lv_draw_sw_blend_private.h"
#include "lvgl/src/draw/sw/lv_draw_sw.h"
#include "lvgl/src/font/freetype/lv_freetype_private.h"
#include "lvgl/src/font/lv_font_private.h"
#include "lvgl/src/misc/lv_area_private.h"

#include "src/system/core/config.h"
#include "src/system/device/power.h"
#include "src/system/device/sysinfo.h"

static subpixel_order_t order;
static int contrast;
static uint8_t lut[256];

// ---------------------------------------------------------------------------
// The contrast curve
//
// Level 1 and 2 first lift the coverage a little (x^0.9, x^0.8), which gives
// back the weight a thin stroke loses when it is blended in the panel's gamma
// rather than in light, then pull it towards a smoothstep around one half, so
// an edge pixel is nearer to all or nothing. 0, one half and 1 stay where they
// are before the lift: text keeps its weight and its shapes, and loses grey.
// ---------------------------------------------------------------------------

static void build_lut(int level) {
	for (int i = 0; i < 256; i++) {
		if (level <= 0) {
			lut[i] = (uint8_t)i;
			continue;
		}
		float lift = level == 1 ? 0.9f : 0.8f;
		float pull = level == 1 ? 0.5f : 1.0f;
		float x = powf((float)i / 255.0f, lift);
		float s = x * x * (3.0f - 2.0f * x);
		float v = x + pull * (s - x);
		int out = (int)lrintf(v * 255.0f);
		lut[i] = (uint8_t)(out < 0 ? 0 : out > 255 ? 255 : out);
	}
}

// ---------------------------------------------------------------------------
// Adopted faces
// ---------------------------------------------------------------------------

// LVGL's callbacks, the same for every FreeType bitmap face.
static bool (*lvgl_glyph_dsc)(const lv_font_t *, lv_font_glyph_dsc_t *, uint32_t, uint32_t);
static const void *(*lvgl_glyph_bitmap)(lv_font_glyph_dsc_t *, lv_draw_buf_t *);

static const void *adopted_glyph_bitmap(lv_font_glyph_dsc_t *g, lv_draw_buf_t *draw_buf);

static bool is_adopted(const lv_font_t *font) { return font && font->get_glyph_bitmap == adopted_glyph_bitmap; }

// With the stripes on, an outline glyph's box is a pixel wider each side for
// the filter's spread, whoever draws it, so that the grey bitmap and the
// striped one fill the same box.
static bool adopted_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *g, uint32_t letter, uint32_t letter_next) {
	if (!lvgl_glyph_dsc(font, g, letter, letter_next)) {
		return false;
	}
	if (order != SUBPIXEL_OFF && g->format == LV_FONT_GLYPH_FORMAT_A8 && g->box_w > 0 && g->box_h > 0) {
		g->box_w += 2;
		g->ofs_x -= 1;
	}
	return true;
}

void subpixel_adopt(lv_font_t *font) {
	if (!font || !font->dsc) {
		return;
	}
	const lv_freetype_font_dsc_t *dsc = (const lv_freetype_font_dsc_t *)font->dsc;
	if (!LV_FREETYPE_FONT_DSC_HAS_MAGIC_NUM(dsc) || dsc->render_mode != LV_FREETYPE_FONT_RENDER_MODE_BITMAP ||
		dsc->style != LV_FREETYPE_FONT_STYLE_NORMAL) {
		return;
	}
	if (is_adopted(font)) {
		return;
	}
	lvgl_glyph_dsc = font->get_glyph_dsc;
	lvgl_glyph_bitmap = font->get_glyph_bitmap;
	font->get_glyph_dsc = adopted_glyph_dsc;
	font->get_glyph_bitmap = adopted_glyph_bitmap;
}

// ---------------------------------------------------------------------------
// The glyph cache
//
// Keyed by the face's descriptor (one per face and size: the copies fonts.c
// makes of a face share it), the glyph and the kind of bitmap. A descriptor is
// freed only through lv_freetype_font_delete(), wrapped below to drop its
// glyphs first, so a key never outlives its face. One thread draws: no lock.
// ---------------------------------------------------------------------------

typedef enum {
	KIND_GREY = 0,		// A8, LVGL's box
	KIND_GREY_WIDE = 1, // A8, the box a pixel wider each side
	KIND_STRIPES = 2,	// three coverages a pixel, left to right, wide box
} kind_t;

typedef struct entry {
	const void *dsc;
	uint32_t glyph;
	uint8_t kind;
	lv_draw_buf_t *buf;
	uint32_t bytes;
	struct entry *hnext;
	struct entry *older, *newer;
} entry_t;

#define BUCKETS 1024
// With the stripes on, LVGL's own bitmap cache of an adopted face stays empty:
// this takes its place rather than adding to it. The Blaze has some 40 MB free
// once the player is up.
#define BUDGET_BYTES (2048u * 1024u)

static entry_t *buckets[BUCKETS];
static entry_t *newest, *oldest;
static uint32_t cached_bytes;

static uint32_t bucket_of(const void *dsc, uint32_t glyph, uint8_t kind) {
	uintptr_t h = (uintptr_t)dsc;
	h ^= h >> 7;
	h += glyph * 2654435761u + kind * 40503u;
	h ^= h >> 13;
	return (uint32_t)h & (BUCKETS - 1);
}

static void lru_unlink(entry_t *e) {
	if (e->older) {
		e->older->newer = e->newer;
	} else {
		oldest = e->newer;
	}
	if (e->newer) {
		e->newer->older = e->older;
	} else {
		newest = e->older;
	}
	e->older = e->newer = NULL;
}

static void lru_push_newest(entry_t *e) {
	e->older = newest;
	e->newer = NULL;
	if (newest) {
		newest->newer = e;
	}
	newest = e;
	if (!oldest) {
		oldest = e;
	}
}

static void entry_free(entry_t *e) {
	uint32_t b = bucket_of(e->dsc, e->glyph, e->kind);
	for (entry_t **p = &buckets[b]; *p; p = &(*p)->hnext) {
		if (*p == e) {
			*p = e->hnext;
			break;
		}
	}
	lru_unlink(e);
	cached_bytes -= e->bytes;
	lv_draw_buf_destroy(e->buf);
	free(e);
}

static void cache_drop_where(const void *dsc) {
	entry_t *e = oldest;
	while (e) {
		entry_t *next = e->newer;
		if (!dsc || e->dsc == dsc) {
			entry_free(e);
		}
		e = next;
	}
}

// LVGL frees the descriptor here; its glyphs go first.
void __real_lv_freetype_font_delete(lv_font_t *font);

void __wrap_lv_freetype_font_delete(lv_font_t *font) {
	if (font && is_adopted(font)) {
		cache_drop_where(font->dsc);
	}
	__real_lv_freetype_font_delete(font);
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

// FreeType's FT_LCD_FILTER_DEFAULT: an edge spread over five stripes, the
// weights summing to 256, so a stroke keeps its weight and its colour stays
// near grey.
static const uint8_t FIR[5] = {0x08, 0x4D, 0x56, 0x4D, 0x08};

static lv_draw_buf_t *render(const lv_freetype_font_dsc_t *dsc, uint32_t glyph, kind_t kind) {
	lv_freetype_cache_node_t *node = dsc->cache_node;
	lv_draw_buf_t *out = NULL;
	uint8_t *raster = NULL;

	lv_mutex_lock(&node->face_lock);
	FT_Face face = node->face;
	// The same size and load flags as LVGL's metrics and bitmaps
	// (lv_freetype_glyph.c, lv_freetype_image.c), so the same hinted outline
	// and the same box.
	if (FT_Set_Pixel_Sizes(face, 0, dsc->size) != 0 || FT_Load_Glyph(face, glyph, FT_LOAD_NO_AUTOHINT) != 0 ||
		face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
		goto done;
	}
	FT_GlyphSlot slot = face->glyph;
	// FT_Load_Glyph presets the bitmap's box (FreeType 2.10 and later): what
	// LVGL took as box_w, box_h, ofs_x and ofs_y.
	int left = slot->bitmap_left;
	int top = slot->bitmap_top;
	int w = (int)slot->bitmap.width;
	int h = (int)slot->bitmap.rows;
	if (w <= 0 || h <= 0) {
		goto done;
	}
	int pad = kind == KIND_GREY ? 0 : 1;
	int out_w = w + 2 * pad;
	int scale = kind == KIND_STRIPES ? 3 : 1;
	int rw = out_w * scale;

	// The box's bottom-left corner to the origin, then the stripes' width.
	FT_Outline_Translate(&slot->outline, -(FT_Pos)(left - pad) * 64, -(FT_Pos)(top - h) * 64);
	if (scale != 1) {
		FT_Matrix m = {(FT_Fixed)scale << 16, 0, 0, 1 << 16};
		FT_Outline_Transform(&slot->outline, &m);
	}
	raster = calloc((size_t)rw * (size_t)h, 1);
	if (!raster) {
		goto done;
	}
	FT_Bitmap bm;
	memset(&bm, 0, sizeof(bm));
	bm.rows = (unsigned)h;
	bm.width = (unsigned)rw;
	bm.pitch = rw;
	bm.buffer = raster;
	bm.num_grays = 256;
	bm.pixel_mode = FT_PIXEL_MODE_GRAY;
	if (FT_Outline_Get_Bitmap(dsc->context->library, &slot->outline, &bm) != 0) {
		goto done;
	}

	out = lv_draw_buf_create((uint32_t)out_w, (uint32_t)h,
							 kind == KIND_STRIPES ? LV_COLOR_FORMAT_RGB888 : LV_COLOR_FORMAT_A8, LV_STRIDE_AUTO);
	if (!out) {
		goto done;
	}
	uint32_t stride = out->header.stride;
	uint8_t *dst = out->data;
	for (int y = 0; y < h; y++) {
		const uint8_t *in = raster + (size_t)y * (size_t)rw;
		uint8_t *row = dst + (size_t)y * stride;
		if (kind != KIND_STRIPES) {
			for (int x = 0; x < out_w; x++) {
				row[x] = lut[in[x]];
			}
			continue;
		}
		for (int s = 0; s < rw; s++) {
			uint32_t acc = 0;
			for (int k = 0; k < 5; k++) {
				int i = s + k - 2;
				if (i >= 0 && i < rw) {
					acc += (uint32_t)FIR[k] * in[i];
				}
			}
			row[s] = lut[(acc + 128) >> 8];
		}
	}

done:
	lv_mutex_unlock(&node->face_lock);
	free(raster);
	return out;
}

static lv_draw_buf_t *glyph_get(const lv_freetype_font_dsc_t *dsc, uint32_t glyph, kind_t kind) {
	uint32_t b = bucket_of(dsc, glyph, (uint8_t)kind);
	for (entry_t *e = buckets[b]; e; e = e->hnext) {
		if (e->dsc == dsc && e->glyph == glyph && e->kind == kind) {
			lru_unlink(e);
			lru_push_newest(e);
			return e->buf;
		}
	}
	lv_draw_buf_t *buf = render(dsc, glyph, kind);
	if (!buf) {
		return NULL;
	}
	entry_t *e = calloc(1, sizeof(*e));
	if (!e) {
		lv_draw_buf_destroy(buf);
		return NULL;
	}
	e->dsc = dsc;
	e->glyph = glyph;
	e->kind = (uint8_t)kind;
	e->buf = buf;
	e->bytes = buf->header.stride * buf->header.h + (uint32_t)sizeof(*e);
	// Room first. The glyph being asked for is not in the list yet, so it
	// cannot be the one that goes; nothing else holds a bitmap across a call.
	while (oldest && cached_bytes + e->bytes > BUDGET_BYTES) {
		entry_free(oldest);
	}
	e->hnext = buckets[b];
	buckets[b] = e;
	lru_push_newest(e);
	cached_bytes += e->bytes;
	return buf;
}

static const void *adopted_glyph_bitmap(lv_font_glyph_dsc_t *g, lv_draw_buf_t *draw_buf) {
	if ((order == SUBPIXEL_OFF && contrast == 0) || g->format != LV_FONT_GLYPH_FORMAT_A8) {
		return lvgl_glyph_bitmap(g, draw_buf);
	}
	const lv_freetype_font_dsc_t *dsc = (const lv_freetype_font_dsc_t *)g->resolved_font->dsc;
	lv_draw_buf_t *buf = glyph_get(dsc, g->gid.index, order != SUBPIXEL_OFF ? KIND_GREY_WIDE : KIND_GREY);
	g->entry = NULL; // ours, held by the cache: nothing for LVGL to release
	return buf;
}

bool subpixel_warm(lv_font_glyph_dsc_t *g) {
	if (order == SUBPIXEL_OFF || !is_adopted(g->resolved_font) || g->format != LV_FONT_GLYPH_FORMAT_A8) {
		return false;
	}
	glyph_get((const lv_freetype_font_dsc_t *)g->resolved_font->dsc, g->gid.index, KIND_STRIPES);
	return true;
}

// ---------------------------------------------------------------------------
// Blending the stripes
// ---------------------------------------------------------------------------

static inline uint32_t div255(uint32_t x) { return (x + 1 + (x >> 8)) >> 8; }

// Coverage of the red, green and blue stripes of one pixel, with the opacity.
typedef struct {
	uint32_t r, g, b;
} cover_t;

static inline cover_t cover_at(const uint8_t *p, bool bgr, uint32_t opa) {
	cover_t c;
	c.r = p[bgr ? 2 : 0];
	c.g = p[1];
	c.b = p[bgr ? 0 : 2];
	if (opa < 255) {
		c.r = div255(c.r * opa);
		c.g = div255(c.g * opa);
		c.b = div255(c.b * opa);
	}
	return c;
}

static inline uint32_t mix(uint32_t fg, uint32_t bg, uint32_t a) { return div255(fg * a + bg * (255 - a)); }

// false: this layer cannot take stripes; draw the glyph grey.
static bool blend_stripes(lv_draw_task_t *t, const lv_draw_glyph_dsc_t *gd, const lv_draw_buf_t *buf) {
	lv_layer_t *layer = t->target_layer;
	lv_color_format_t cf = layer->color_format;
	if (cf != LV_COLOR_FORMAT_RGB565 && cf != LV_COLOR_FORMAT_RGB888 && cf != LV_COLOR_FORMAT_XRGB8888 &&
		cf != LV_COLOR_FORMAT_ARGB8888) {
		return false;
	}
	const lv_area_t *box = gd->letter_coords;
	if (lv_area_get_width(box) != (int32_t)buf->header.w || lv_area_get_height(box) != (int32_t)buf->header.h) {
		return false;
	}
	lv_area_t area;
	if (!lv_area_intersect(&area, box, &t->clip_area)) {
		return true;
	}
	bool bgr = (order == SUBPIXEL_BGR) != display_get_rotated();
	uint32_t opa = gd->opa >= LV_OPA_MAX ? 255 : gd->opa;
	lv_color_t col = gd->color;
	int32_t w = lv_area_get_width(&area);
	int32_t h = lv_area_get_height(&area);
	uint32_t src_stride = buf->header.stride;
	const uint8_t *src = buf->data + (size_t)(area.y1 - box->y1) * src_stride + (size_t)(area.x1 - box->x1) * 3;
	uint32_t dst_stride = layer->draw_buf->header.stride;
	uint8_t *dst = lv_draw_layer_go_to_xy(layer, area.x1 - layer->buf_area.x1, area.y1 - layer->buf_area.y1);

	if (cf == LV_COLOR_FORMAT_RGB565) {
		uint32_t fr = col.red >> 3, fg = col.green >> 2, fb = col.blue >> 3;
		for (int32_t y = 0; y < h; y++) {
			const uint8_t *s = src + (size_t)y * src_stride;
			uint16_t *d = (uint16_t *)(dst + (size_t)y * dst_stride);
			for (int32_t x = 0; x < w; x++, s += 3) {
				if ((s[0] | s[1] | s[2]) == 0) {
					continue;
				}
				cover_t c = cover_at(s, bgr, opa);
				uint32_t px = d[x];
				uint32_t r = mix(fr, px >> 11, c.r);
				uint32_t g = mix(fg, (px >> 5) & 63, c.g);
				uint32_t b = mix(fb, px & 31, c.b);
				d[x] = (uint16_t)((r << 11) | (g << 5) | b);
			}
		}
		return true;
	}

	uint32_t bpp = cf == LV_COLOR_FORMAT_RGB888 ? 3 : 4;
	for (int32_t y = 0; y < h; y++) {
		const uint8_t *s = src + (size_t)y * src_stride;
		uint8_t *d = dst + (size_t)y * dst_stride;
		for (int32_t x = 0; x < w; x++, s += 3, d += bpp) {
			if ((s[0] | s[1] | s[2]) == 0) {
				continue;
			}
			cover_t c = cover_at(s, bgr, opa);
			// Memory order blue, green, red(, alpha) in all three formats.
			if (cf != LV_COLOR_FORMAT_ARGB8888 || d[3] == 255) {
				d[0] = (uint8_t)mix(col.blue, d[0], c.b);
				d[1] = (uint8_t)mix(col.green, d[1], c.g);
				d[2] = (uint8_t)mix(col.red, d[2], c.r);
				continue;
			}
			// A see-through pixel of an ARGB8888 layer has no colour under it
			// to tint per stripe: there the glyph goes over it grey, straight
			// alpha, as LVGL's own blend does.
			uint32_t a = (c.r + c.g + c.b + 1) / 3;
			uint32_t da = d[3];
			uint32_t out_a = a + div255(da * (255 - a));
			if (out_a == 0) {
				continue;
			}
			uint32_t keep = div255(da * (255 - a));
			d[0] = (uint8_t)((col.blue * a + d[0] * keep + out_a / 2) / out_a);
			d[1] = (uint8_t)((col.green * a + d[1] * keep + out_a / 2) / out_a);
			d[2] = (uint8_t)((col.red * a + d[2] * keep + out_a / 2) / out_a);
			d[3] = (uint8_t)out_a;
		}
	}
	return true;
}

// ---------------------------------------------------------------------------
// LVGL's text drawing, with the stripes
//
// draw_letter_cb() is LVGL 9.6's (src/draw/sw/lv_draw_sw_letter.c), MIT
// licensed, with the striped case added in front of the grey one and the
// outline-font case left out (no ThorVG in this build).
// ---------------------------------------------------------------------------

static void draw_letter_cb(lv_draw_task_t *t, lv_draw_glyph_dsc_t *glyph_draw_dsc, lv_draw_fill_dsc_t *fill_draw_dsc,
						   const lv_area_t *fill_area) {
	if (glyph_draw_dsc) {
		switch (glyph_draw_dsc->format) {
		case LV_FONT_GLYPH_FORMAT_NONE: {
#if LV_USE_FONT_PLACEHOLDER
			if (glyph_draw_dsc->bg_coords == NULL) {
				break;
			}
			lv_draw_border_dsc_t border_draw_dsc;
			lv_draw_border_dsc_init(&border_draw_dsc);
			border_draw_dsc.opa = glyph_draw_dsc->opa;
			border_draw_dsc.color = glyph_draw_dsc->color;
			border_draw_dsc.width = 1;
			lv_draw_sw_border(t, &border_draw_dsc, glyph_draw_dsc->bg_coords);
#endif
		} break;
		case LV_FONT_GLYPH_FORMAT_A1:
		case LV_FONT_GLYPH_FORMAT_A2:
		case LV_FONT_GLYPH_FORMAT_A3:
		case LV_FONT_GLYPH_FORMAT_A4:
		case LV_FONT_GLYPH_FORMAT_A8:
		case LV_FONT_GLYPH_FORMAT_IMAGE: {
			if (glyph_draw_dsc->rotation % 3600 == 0 && glyph_draw_dsc->format != LV_FONT_GLYPH_FORMAT_IMAGE) {
				lv_font_glyph_dsc_t *g = glyph_draw_dsc->g;
				if (order != SUBPIXEL_OFF && glyph_draw_dsc->format == LV_FONT_GLYPH_FORMAT_A8 &&
					is_adopted(g->resolved_font)) {
					const lv_freetype_font_dsc_t *dsc = (const lv_freetype_font_dsc_t *)g->resolved_font->dsc;
					lv_draw_buf_t *buf = glyph_get(dsc, g->gid.index, KIND_STRIPES);
					if (buf && blend_stripes(t, glyph_draw_dsc, buf)) {
						break;
					}
				}
				lv_area_t mask_area = *glyph_draw_dsc->letter_coords;
				if (lv_font_has_static_bitmap_internal(g->resolved_font) && g->format == LV_FONT_GLYPH_FORMAT_A8) {
					g->req_raw_bitmap = 1;
					const void *bitmap = lv_font_get_glyph_static_bitmap_internal(g);
					lv_draw_sw_blend_dsc_t blend_dsc;
					lv_memzero(&blend_dsc, sizeof(blend_dsc));
					blend_dsc.color = glyph_draw_dsc->color;
					blend_dsc.opa = glyph_draw_dsc->opa;
					blend_dsc.mask_buf = bitmap;
					blend_dsc.mask_area = &mask_area;
					blend_dsc.mask_stride = g->stride;
					blend_dsc.blend_area = glyph_draw_dsc->letter_coords;
					blend_dsc.mask_res = LV_DRAW_SW_MASK_RES_CHANGED;
					lv_draw_sw_blend(t, &blend_dsc);
				} else {
					glyph_draw_dsc->glyph_data = lv_font_get_glyph_bitmap_internal(g, glyph_draw_dsc->_draw_buf);
					if (glyph_draw_dsc->glyph_data == NULL) {
						LV_LOG_WARN("Couldn't get the bitmap of a glyph");
						break;
					}
					mask_area.x2 =
						mask_area.x1 +
						lv_draw_buf_width_to_stride(lv_area_get_width(&mask_area), LV_COLOR_FORMAT_A8) - 1;
					lv_draw_sw_blend_dsc_t blend_dsc;
					lv_memzero(&blend_dsc, sizeof(blend_dsc));
					blend_dsc.color = glyph_draw_dsc->color;
					blend_dsc.opa = glyph_draw_dsc->opa;
					const lv_draw_buf_t *draw_buf = glyph_draw_dsc->glyph_data;
					blend_dsc.mask_buf = draw_buf->data;
					blend_dsc.mask_area = &mask_area;
					blend_dsc.mask_stride = draw_buf->header.stride;
					blend_dsc.blend_area = glyph_draw_dsc->letter_coords;
					blend_dsc.mask_res = LV_DRAW_SW_MASK_RES_CHANGED;
					lv_draw_sw_blend(t, &blend_dsc);
				}
			} else {
				glyph_draw_dsc->glyph_data =
					lv_font_get_glyph_bitmap_internal(glyph_draw_dsc->g, glyph_draw_dsc->_draw_buf);
				lv_draw_image_dsc_t img_dsc;
				lv_draw_image_dsc_init(&img_dsc);
				img_dsc.rotation = glyph_draw_dsc->rotation;
				img_dsc.scale_x = LV_SCALE_NONE;
				img_dsc.scale_y = LV_SCALE_NONE;
				img_dsc.opa = glyph_draw_dsc->opa;
				img_dsc.src = glyph_draw_dsc->glyph_data;
				img_dsc.recolor = glyph_draw_dsc->color;
				img_dsc.pivot = (lv_point_t){.x = glyph_draw_dsc->pivot.x - glyph_draw_dsc->g->ofs_x,
											 .y = glyph_draw_dsc->g->box_h + glyph_draw_dsc->g->ofs_y};
				lv_draw_sw_image(t, &img_dsc, glyph_draw_dsc->letter_coords);
			}
			break;
		}
		default:
			break;
		}
	}

	if (fill_draw_dsc && fill_area) {
		lv_draw_sw_fill(t, fill_draw_dsc, fill_area);
	}
}

void __real_lv_draw_sw_letter(lv_draw_task_t *t, const lv_draw_letter_dsc_t *dsc, const lv_area_t *coords);
void __real_lv_draw_sw_label(lv_draw_task_t *t, const lv_draw_label_dsc_t *dsc, const lv_area_t *coords);

void __wrap_lv_draw_sw_letter(lv_draw_task_t *t, const lv_draw_letter_dsc_t *dsc, const lv_area_t *coords) {
	if (order == SUBPIXEL_OFF) {
		__real_lv_draw_sw_letter(t, dsc, coords);
		return;
	}
	if (dsc->opa <= LV_OPA_MIN) {
		return;
	}
	lv_draw_glyph_dsc_t glyph_dsc;
	lv_draw_glyph_dsc_init(&glyph_dsc);
	glyph_dsc.opa = dsc->opa;
	glyph_dsc.bg_coords = NULL;
	glyph_dsc.color = dsc->color;
	glyph_dsc.rotation = dsc->rotation;
	glyph_dsc.pivot = dsc->pivot;
	lv_draw_unit_draw_letter_internal(t, &glyph_dsc, &(lv_point_t){.x = coords->x1, .y = coords->y1}, dsc->font,
									  dsc->unicode, draw_letter_cb);
	if (glyph_dsc._draw_buf) {
		lv_draw_buf_destroy(glyph_dsc._draw_buf);
		glyph_dsc._draw_buf = NULL;
	}
}

void __wrap_lv_draw_sw_label(lv_draw_task_t *t, const lv_draw_label_dsc_t *dsc, const lv_area_t *coords) {
	if (order == SUBPIXEL_OFF) {
		__real_lv_draw_sw_label(t, dsc, coords);
		return;
	}
	if (dsc->opa <= LV_OPA_MIN) {
		return;
	}
	lv_draw_label_iterate_characters(t, dsc, coords, draw_letter_cb);
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

static void redraw_all(void) {
	lv_display_t *disp = lv_display_get_default();
	if (!disp) {
		return;
	}
	lv_obj_invalidate(lv_display_get_screen_active(disp));
	lv_obj_invalidate(lv_display_get_layer_top(disp));
	lv_obj_invalidate(lv_display_get_layer_sys(disp));
}

void subpixel_init(void) {
	const sysinfo_model_t *model = sysinfo_model();
	int default_order = model ? model->subpixel_order : SUBPIXEL_OFF;
	int default_contrast = model ? model->text_contrast : 0;
	int o = config_get_int("screen", "text_subpixel", default_order);
	int c = config_get_int("screen", "text_contrast", default_contrast);
	order = (o == SUBPIXEL_RGB || o == SUBPIXEL_BGR) ? (subpixel_order_t)o : SUBPIXEL_OFF;
	contrast = c < 0 ? 0 : c > SUBPIXEL_CONTRAST_MAX ? SUBPIXEL_CONTRAST_MAX : c;
	build_lut(contrast);
	static const char *const names[] = {"off", "RGB", "BGR"};
	printf("text: subpixels %s, contrast %d\n", names[order], contrast);
}

subpixel_order_t subpixel_order(void) { return order; }

int subpixel_contrast(void) { return contrast; }

void subpixel_set_order(subpixel_order_t o) {
	if (o == order) {
		return;
	}
	order = o;
	redraw_all();
}

void subpixel_set_contrast(int level) {
	level = level < 0 ? 0 : level > SUBPIXEL_CONTRAST_MAX ? SUBPIXEL_CONTRAST_MAX : level;
	if (level == contrast) {
		return;
	}
	contrast = level;
	build_lut(contrast);
	cache_drop_where(NULL);
	redraw_all();
}
