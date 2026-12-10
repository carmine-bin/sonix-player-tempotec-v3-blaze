#include "appearance.h"

#include <stdint.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/fonts/subpixel.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/bootlogopage.h"
#include "src/gui/shell/corners.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/topbar.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/gui/shell/uiscale.h"

lv_obj_t *appearance_screen;

static lv_obj_t *btn_theme[3]; // indexed by theme_mode_t
static lv_obj_t *btn_clock[4]; // left / centre / right / hidden
static lv_obj_t *btn_accent[THEME_ACCENT_COUNT]; // the coloured circles
static lv_obj_t *tint_toggle;
static lv_obj_t *battery_percent_toggle;
static lv_obj_t *statusbar_always_toggle;
static lv_obj_t *rounded_corners_toggle;
static lv_obj_t *text_size_pill[2]; // normal / large
static lv_obj_t *contrast_pill[SUBPIXEL_CONTRAST_MAX + 1];
static lv_obj_t *sharpen_pill[COVER_SHARPEN_MAX + 1];
// The status bar draws the battery either way; this setting is only about the
// number beside it, and is on by default.
static void battery_percent_cb(lv_event_t *e) {
	(void)e;
	bool shown = lv_obj_has_state(battery_percent_toggle, LV_STATE_CHECKED);
	topbar_set_battery_percent(shown);
	config_set_int("screen", "battery_percent", shown ? 1 : 0);
	config_save();
}

static void statusbar_always_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(statusbar_always_toggle, LV_STATE_CHECKED);
	player_set_statusbar_always(on);
	config_set_int("screen", "statusbar_always", on ? 1 : 0);
	config_save();
}

static void rounded_corners_cb(lv_event_t *e) {
	(void)e;
	corners_set_enabled(lv_obj_has_state(rounded_corners_toggle, LV_STATE_CHECKED));
}

// The accent's hue spread over the backgrounds and cards. theme_set_dynamic_tint
// repaints the interface itself, including this page.
static void dynamic_tint_cb(lv_event_t *e) {
	(void)e;
	theme_set_dynamic_tint(lv_obj_has_state(tint_toggle, LV_STATE_CHECKED));
}

static void refresh_text_size_pills(void) {
	int active = fonts_large_text() ? FONTS_TEXT_LARGE : FONTS_TEXT_NORMAL;
	for (int i = 0; i < 2; i++) {
		settingsrow_pill_active(text_size_pill[i], i == active);
	}
}

// Applied at once, on every page: see fonts_set_large_text().
static void text_size_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int size = (int)(intptr_t)lv_event_get_user_data(e);
	if (!fonts_set_large_text(size == FONTS_TEXT_LARGE)) {
		return;
	}
	config_set_int("ui", "text_size", size);
	config_save();
	refresh_text_size_pills();
}

static void refresh_sharpness_pills(void) {
	for (int i = 0; i <= SUBPIXEL_CONTRAST_MAX; i++) {
		settingsrow_pill_active(contrast_pill[i], i == subpixel_contrast());
	}
	for (int i = 0; i <= COVER_SHARPEN_MAX; i++) {
		settingsrow_pill_active(sharpen_pill[i], i == cover_sharpen());
	}
}

// How firmly the glyphs are drawn (subpixel.c): every label is redrawn at once.
static void contrast_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int level = (int)(intptr_t)lv_event_get_user_data(e);
	subpixel_set_contrast(level);
	config_set_int("screen", "text_contrast", level);
	config_save();
	refresh_sharpness_pills();
}

// Covers (cover.c, make_scaled): the one on show is made again at once, the
// rest as they are next loaded -- each level has cache entries of its own.
static void sharpen_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int level = (int)(intptr_t)lv_event_get_user_data(e);
	if (level == cover_sharpen()) {
		return;
	}
	cover_set_sharpen(level);
	config_set_int("screen", "image_sharpen", level);
	config_save();
	player_cover_reprocess();
	refresh_sharpness_pills();
}

// Paints the choices: the active one is the filled accent button, the others
// a quiet neutral, like libadwaita's suggested-action beside regular buttons.
static void refresh_buttons(void) {
	theme_mode_t active_mode = theme_get_mode();
	for (int i = 0; i < 3; i++) {
		if (!btn_theme[i]) {
			continue;
		}
		if (i == (int)active_mode) {
			lv_obj_set_style_bg_color(btn_theme[i], theme()->accent, 0);
			lv_obj_set_style_text_color(lv_obj_get_child(btn_theme[i], 0), lv_color_white(), 0);
		} else {
			lv_obj_set_style_bg_color(btn_theme[i], theme()->surface_pressed, 0);
			lv_obj_set_style_text_color(lv_obj_get_child(btn_theme[i], 0), theme()->text_primary, 0);
		}
	}
}

// The active circle wears a ring in the text colour; the rest sit flat.
static void refresh_accent_buttons(void) {
	int active_accent = theme_get_accent();
	for (int i = 0; i < THEME_ACCENT_COUNT; i++) {
		if (!btn_accent[i]) {
			continue;
		}
		lv_obj_set_style_bg_color(btn_accent[i], theme_accent_preset(i), 0);
		if (i == active_accent) {
			lv_obj_set_style_border_width(btn_accent[i], ui_px(3), 0);
			lv_obj_set_style_border_color(btn_accent[i], theme()->text_primary, 0);
			lv_obj_set_style_border_opa(btn_accent[i], LV_OPA_COVER, 0);
		} else {
			lv_obj_set_style_border_width(btn_accent[i], 0, 0);
		}
	}
}

static void accent_pick_cb(lv_event_t *e) {
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	theme_set_accent(index);
	refresh_accent_buttons();
}

static lv_obj_t *make_accent_circle(lv_obj_t *parent, int index) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, ui_px(48), ui_px(48));
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_bg_color(btn, theme_accent_preset(index), 0);
	lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
	lv_obj_add_event_cb(btn, accent_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);
	return btn;
}

// Paints the clock-position pills the same way: accent on the active one.
static void refresh_clock_buttons(void) {
	int active = (int)config_get_int("screen", "clock_pos", TOPBAR_CLOCK_CENTER);
	for (int i = 0; i < 4; i++) {
		if (!btn_clock[i]) {
			continue;
		}
		if (i == active) {
			lv_obj_set_style_bg_color(btn_clock[i], theme()->accent, 0);
			lv_obj_set_style_text_color(lv_obj_get_child(btn_clock[i], 0), lv_color_white(), 0);
		} else {
			lv_obj_set_style_bg_color(btn_clock[i], theme()->surface_pressed, 0);
			lv_obj_set_style_text_color(lv_obj_get_child(btn_clock[i], 0), theme()->text_primary, 0);
		}
	}
}

static void clock_pos_cb(lv_event_t *e) {
	int pos = (int)(intptr_t)lv_event_get_user_data(e);
	config_set_int("screen", "clock_pos", pos);
	config_save();
	topbar_set_clock_position(pos);
	refresh_clock_buttons();
}

static lv_obj_t *make_clock_choice(lv_obj_t *parent, const char *text, int pos) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, LV_SIZE_CONTENT, ui_px(64));
	lv_obj_set_style_pad_hor(btn, ui_px(14), 0);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0); // Adwaita pill button
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_add_event_cb(btn, clock_pos_cb, LV_EVENT_CLICKED, (void *)(intptr_t)pos);

	lv_obj_t *label = lv_label_create(btn);
	lv_label_set_text(label, tr(text));
	lv_obj_set_style_text_font(label, &font_ui_24, 0);
	lv_obj_center(label);

	return btn;
}

static void pick_cb(lv_event_t *e) {
	theme_mode_t m = (theme_mode_t)(uintptr_t)lv_event_get_user_data(e);
	theme_set_mode(m);
	refresh_buttons();
}

static lv_obj_t *make_choice(lv_obj_t *parent, const char *text, theme_mode_t m) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, LV_SIZE_CONTENT, ui_px(64));
	lv_obj_set_style_pad_hor(btn, ui_px(24), 0);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0); // Adwaita pill button
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_add_event_cb(btn, pick_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)m);

	lv_obj_t *label = lv_label_create(btn);
	lv_label_set_text(label, tr(text));
	lv_obj_set_style_text_font(label, &font_ui_24, 0);
	lv_obj_center(label);

	return btn;
}

void appearance_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(appearance_screen, cfg, "appearance");

	// One tall card: the option's name on top, the three choices under it.
	lv_obj_t *card = lv_obj_create(container);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, ui_px(12), 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, ui_px(20), 0);
	lv_obj_set_style_pad_gap(card, ui_px(18), 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *name = lv_label_create(card);
	lv_label_set_text(name, tr("appearance_theme"));
	lv_obj_add_style(name, &theme_style_text, 0);
	lv_obj_set_style_text_font(name, &font_ui_24, 0);

	lv_obj_t *row = lv_obj_create(card);
	lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(row, 0, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_pad_all(row, 0, 0);
	lv_obj_set_style_pad_gap(row, ui_px(14), 0);
	lv_obj_set_scrollable(row, false);
	// Wrapped for the same reason as the clock pills below: three translated
	// words do not fit across the panel in every language.
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);

	btn_theme[THEME_MODE_DARK] = make_choice(row, "appearance_dark", THEME_MODE_DARK);
	btn_theme[THEME_MODE_AMOLED] = make_choice(row, "appearance_amoled", THEME_MODE_AMOLED);
	btn_theme[THEME_MODE_LIGHT] = make_choice(row, "appearance_light", THEME_MODE_LIGHT);

	// A second card: where the clock sits in the status bar.
	lv_obj_t *clock_card = lv_obj_create(container);
	lv_obj_set_width(clock_card, lv_pct(100));
	lv_obj_set_height(clock_card, LV_SIZE_CONTENT);
	lv_obj_add_style(clock_card, &theme_style_card, 0);
	lv_obj_set_style_radius(clock_card, ui_px(12), 0);
	lv_obj_set_style_border_width(clock_card, 0, 0);
	lv_obj_set_style_shadow_width(clock_card, 0, 0);
	lv_obj_set_style_pad_all(clock_card, ui_px(20), 0);
	lv_obj_set_style_pad_gap(clock_card, ui_px(18), 0);
	lv_obj_set_scrollable(clock_card, false);
	lv_obj_set_event_bubble(clock_card, true);
	lv_obj_set_flex_flow(clock_card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(clock_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *clock_name = lv_label_create(clock_card);
	lv_label_set_text(clock_name, tr("appearance_clock_position"));
	lv_obj_add_style(clock_name, &theme_style_text, 0);
	lv_obj_set_style_text_font(clock_name, &font_ui_24, 0);

	lv_obj_t *clock_row = lv_obj_create(clock_card);
	lv_obj_set_size(clock_row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(clock_row, 0, 0);
	lv_obj_set_style_border_width(clock_row, 0, 0);
	lv_obj_set_style_pad_all(clock_row, 0, 0);
	lv_obj_set_style_pad_gap(clock_row, ui_px(10), 0);
	lv_obj_set_scrollable(clock_row, false);
	// Wrapped, not a single line: four pills of translated words do not fit
	// across 480 pixels in every language, and one that does not fit is drawn
	// off the card rather than shrunk.
	lv_obj_set_flex_flow(clock_row, LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(clock_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);

	btn_clock[TOPBAR_CLOCK_LEFT] = make_clock_choice(clock_row, "left", TOPBAR_CLOCK_LEFT);
	btn_clock[TOPBAR_CLOCK_CENTER] = make_clock_choice(clock_row, "centre", TOPBAR_CLOCK_CENTER);
	btn_clock[TOPBAR_CLOCK_RIGHT] = make_clock_choice(clock_row, "right", TOPBAR_CLOCK_RIGHT);
	btn_clock[TOPBAR_CLOCK_HIDDEN] = make_clock_choice(clock_row, "hide", TOPBAR_CLOCK_HIDDEN);

	// A third card: the accent colour, as a row of coloured circles.
	lv_obj_t *accent_card = lv_obj_create(container);
	lv_obj_set_width(accent_card, lv_pct(100));
	lv_obj_set_height(accent_card, LV_SIZE_CONTENT);
	lv_obj_add_style(accent_card, &theme_style_card, 0);
	lv_obj_set_style_radius(accent_card, ui_px(12), 0);
	lv_obj_set_style_border_width(accent_card, 0, 0);
	lv_obj_set_style_shadow_width(accent_card, 0, 0);
	lv_obj_set_style_pad_all(accent_card, ui_px(20), 0);
	lv_obj_set_style_pad_gap(accent_card, ui_px(18), 0);
	lv_obj_set_scrollable(accent_card, false);
	lv_obj_set_event_bubble(accent_card, true);
	lv_obj_set_flex_flow(accent_card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(accent_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *accent_name = lv_label_create(accent_card);
	lv_label_set_text(accent_name, tr("appearance_accent_colour"));
	lv_obj_add_style(accent_name, &theme_style_text, 0);
	lv_obj_set_style_text_font(accent_name, &font_ui_24, 0);

	lv_obj_t *accent_row = lv_obj_create(accent_card);
	lv_obj_set_size(accent_row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(accent_row, 0, 0);
	lv_obj_set_style_border_width(accent_row, 0, 0);
	lv_obj_set_style_pad_all(accent_row, 0, 0);
	lv_obj_set_style_pad_gap(accent_row, ui_px(14), 0);
	lv_obj_set_scrollable(accent_row, false);
	lv_obj_set_flex_flow(accent_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(accent_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	for (int i = 0; i < THEME_ACCENT_COUNT; i++) {
		btn_accent[i] = make_accent_circle(accent_row, i);
	}

	// Straight under the accent, because it is what the tint is made from: the
	// same hue carried across the backgrounds, the cards and the status bar.
	settingsrow_toggle(container, "appearance_dynamic_tint", &tint_toggle, dynamic_tint_cb);
	if (theme_dynamic_tint()) {
		lv_obj_add_state(tint_toggle, LV_STATE_CHECKED);
	}

	lv_obj_t *tint_note = lv_label_create(container);
	lv_label_set_long_mode(tint_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(tint_note, lv_pct(100));
	lv_obj_add_style(tint_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(tint_note, &font_ui_22, 0);
	lv_label_set_text(tint_note, tr("appearance_dynamic_tint_note"));

	// The picture shown while the player boots, which follows the theme and
	// the accent unless one of the user's own is chosen. On a player with a
	// single boot logo (the Blaze) the default is that logo, and the user's
	// own is drawn by the player in place of the boot animation.
	settingsrow_add(container, "bootlogo", NULL, switch_screen_cb, bootlogopage_screen);

	// How big the small text on every page is: the secondary lines, notes,
	// clocks and counters. See fonts.c for which sizes grow and by how much.
	lv_obj_t *text_size_pills;
	settingsrow_pills(container, "appearance_text_size", &text_size_pills);
	text_size_pill[FONTS_TEXT_NORMAL] =
		settingsrow_pill(text_size_pills, "appearance_text_normal", FONTS_TEXT_NORMAL, text_size_cb);
	text_size_pill[FONTS_TEXT_LARGE] =
		settingsrow_pill(text_size_pills, "appearance_text_large", FONTS_TEXT_LARGE, text_size_cb);

	// Two touches of sharpness for a screen with few pixels to the inch: the
	// weight of the letters' thin strokes, and covers sharpened as they shrink.
	static const char *const contrast_tags[SUBPIXEL_CONTRAST_MAX + 1] = {
		"appearance_contrast_normal", "appearance_contrast_medium", "appearance_contrast_high"};
	lv_obj_t *contrast_pills;
	settingsrow_pills(container, "appearance_text_contrast", &contrast_pills);
	for (int i = 0; i <= SUBPIXEL_CONTRAST_MAX; i++) {
		contrast_pill[i] = settingsrow_pill(contrast_pills, contrast_tags[i], i, contrast_cb);
	}

	static const char *const sharpen_tags[COVER_SHARPEN_MAX + 1] = {
		"appearance_sharpen_off", "appearance_sharpen_medium", "appearance_sharpen_high"};
	lv_obj_t *sharpen_pills;
	settingsrow_pills(container, "appearance_cover_sharpen", &sharpen_pills);
	for (int i = 0; i <= COVER_SHARPEN_MAX; i++) {
		sharpen_pill[i] = settingsrow_pill(sharpen_pills, sharpen_tags[i], i, sharpen_cb);
	}
	lv_obj_t *sharpen_note = lv_label_create(container);
	lv_label_set_long_mode(sharpen_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(sharpen_note, lv_pct(100));
	lv_obj_add_style(sharpen_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(sharpen_note, &font_ui_22, 0);
	lv_label_set_text(sharpen_note, tr("appearance_cover_sharpen_note"));

	// A fifth card, and a plain switch: whether the status
	// bar prints the charge as a number as well as drawing it.
	settingsrow_toggle(container, "appearance_battery_percentage", &battery_percent_toggle, battery_percent_cb);
	if (config_get_int("screen", "battery_percent", 1) != 0) {
		lv_obj_add_state(battery_percent_toggle, LV_STATE_CHECKED);
	}

	// The bar up in the player too, where it otherwise steps aside for the
	// artwork.
	settingsrow_toggle(container, "appearance_statusbar_always", &statusbar_always_toggle, statusbar_always_cb);
	if (player_statusbar_always()) {
		lv_obj_add_state(statusbar_always_toggle, LV_STATE_CHECKED);
	}
	lv_obj_t *statusbar_note = lv_label_create(container);
	lv_label_set_long_mode(statusbar_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(statusbar_note, lv_pct(100));
	lv_obj_add_style(statusbar_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(statusbar_note, &font_ui_22, 0);
	lv_label_set_text(statusbar_note, tr("appearance_statusbar_always_note"));

	// Rounds off the four corners of the screen, over every page and overlay.
	settingsrow_toggle(container, "appearance_rounded_corners", &rounded_corners_toggle, rounded_corners_cb);
	if (corners_enabled()) {
		lv_obj_add_state(rounded_corners_toggle, LV_STATE_CHECKED);
	}

	refresh_buttons();
	refresh_clock_buttons();
	refresh_accent_buttons();
	refresh_text_size_pills();
	refresh_sharpness_pills();
	theme_register_refresh(refresh_buttons);
	theme_register_refresh(refresh_text_size_pills);
	theme_register_refresh(refresh_sharpness_pills);
	theme_register_refresh(refresh_clock_buttons);
	theme_register_refresh(refresh_accent_buttons);
}
