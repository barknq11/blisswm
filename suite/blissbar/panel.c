#define _POSIX_C_SOURCE 200809L
#include <pango/pangocairo.h>
#include <string.h>

#include "bar.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

/* Panels: the calendar, the notification history, the power menu, the
 * media player, the sound panel and the network panel. Each
 * is one xdg popup hanging under the module that opened it, its right edge
 * on the module's, drawn like the tray menus: square, bar colours, a
 * hairline border. The popup grab closes it when you click elsewhere;
 * clicking the module again closes it too. */

static const struct panel_kind *kinds[] = {
	[PANEL_CALENDAR] = &calendar_panel,
	[PANEL_HISTORY] = &history_panel,
	[PANEL_POWER] = &power_panel,
	[PANEL_MEDIA] = &media_panel,
	[PANEL_SOUND] = &sound_panel,
	[PANEL_NETWORK] = &network_panel,
};

static struct panel_state {
	enum panel_id id;
	const struct panel_kind *kind;
	struct bar_output *output;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_popup *popup;
	struct buffer buffers[2];
	int width, height;
	bool configured;
	bool pointer_inside;
	double pointer_x, pointer_y;
	bool held; /* a button is down: motion is a drag */
} panel;

/* ---- text ---- */

static PangoFontDescription *fonts[PF_COUNT];

static PangoFontDescription *font(enum panel_font f) {
	static const char *const names[PF_COUNT] = {
		[PF_TEXT] = "JetBrainsMono Nerd Font 10",
		[PF_BOLD] = "JetBrainsMono Nerd Font Bold 10",
		[PF_SMALL] = "JetBrainsMono Nerd Font 9",
		[PF_TINY] = "JetBrainsMono Nerd Font 7",
		[PF_AR] = "Noto Kufi Arabic, Noto Naskh Arabic, DejaVu Sans 9",
		[PF_AR_BOLD] = "Noto Kufi Arabic, Noto Naskh Arabic, DejaVu Sans Bold 9",
		[PF_AR_SMALL] = "Noto Kufi Arabic, Noto Naskh Arabic, DejaVu Sans 7.5",
		[PF_TITLE] = "JetBrainsMono Nerd Font Bold 12",
		[PF_ICON] = "Material Symbols Outlined 15",
		[PF_ICON_BIG] = "Material Symbols Outlined 32",
	};
	if (!fonts[f])
		fonts[f] = pango_font_description_from_string(names[f]);
	return fonts[f];
}

static PangoLayout *layout_for(cairo_t *cr, enum panel_font f, const char *s,
		int max_width, int lines, bool markup) {
	PangoLayout *l = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(l, font(f));
	if (!markup || !pango_parse_markup(s, -1, 0, NULL, NULL, NULL, NULL))
		pango_layout_set_text(l, s, -1);
	else
		pango_layout_set_markup(l, s, -1);
	if (max_width > 0) {
		pango_layout_set_width(l, max_width * PANGO_SCALE);
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
		if (lines > 1) {
			pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
			pango_layout_set_height(l, -lines);
		}
	}
	return l;
}

void panel_text_size(cairo_t *cr, enum panel_font f, const char *s, int max_width,
		int lines, bool markup, int *width, int *height) {
	PangoLayout *l = layout_for(cr, f, s, max_width, lines, markup);
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(l, &ink, &logical);
	/* Icons are placed by their ink: their line box is tall and loose */
	bool icon = f == PF_ICON || f == PF_ICON_BIG;
	if (width)
		*width = icon ? ink.width : logical.width;
	if (height)
		*height = icon ? ink.height : logical.height;
	g_object_unref(l);
}

/* Draw with the top-left at x, y; returns the height used */
int panel_text(cairo_t *cr, enum panel_font f, const char *s, double x, double y,
		struct color c, int max_width, int lines, bool markup) {
	PangoLayout *l = layout_for(cr, f, s, max_width, lines, markup);
	PangoRectangle ink, logical;
	pango_layout_get_pixel_extents(l, &ink, &logical);
	bool icon = f == PF_ICON || f == PF_ICON_BIG;
	theme_set_color(cr, c);
	cairo_move_to(cr, icon ? x - ink.x : x, icon ? y - ink.y : y);
	pango_cairo_show_layout(cr, l);
	g_object_unref(l);
	return icon ? ink.height : logical.height;
}

/* Text centred in a box */
void panel_text_centred(cairo_t *cr, enum panel_font f, const char *s,
		double x, double y, double width, double height, struct color c) {
	int w, h;
	panel_text_size(cr, f, s, 0, 0, false, &w, &h);
	panel_text(cr, f, s, x + (width - w) / 2.0, y + (height - h) / 2.0, c, 0, 0, false);
}

void panel_fill(cairo_t *cr, double x, double y, double width, double height, struct color c) {
	theme_set_color(cr, c);
	cairo_rectangle(cr, x, y, width, height);
	cairo_fill(cr);
}

bool panel_inside(double px, double py, double x, double y, double width, double height) {
	return px >= x && px < x + width && py >= y && py < y + height;
}

/* ---- the popup ---- */

static void render(void) {
	if (!panel.configured || !panel.output)
		return;
	int scale = panel.output->scale;
	struct buffer *b = buffer_pick(bar.shm, panel.buffers,
		panel.width * scale, panel.height * scale);
	if (!b)
		return;
	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, scale, scale);
	panel_fill(cr, 0, 0, panel.width, panel.height, bar.theme.bg);
	cairo_save(cr);
	panel.kind->draw(cr, panel.width, panel.height);
	cairo_restore(cr);
	theme_set_color(cr, bar.theme.border);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, 0.5, 0.5, panel.width - 1, panel.height - 1);
	cairo_stroke(cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(panel.surface, scale);
	wl_surface_attach(panel.surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(panel.surface, 0, 0, b->width, b->height);
	wl_surface_commit(panel.surface);
	b->busy = true;
	wl_display_flush(bar.display);
}

void panel_redraw(void) {
	if (panel.id != PANEL_NONE)
		render();
}

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
	xdg_surface_ack_configure(xdg_surface, serial);
	panel.configured = true;
	render();
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void popup_configure(void *data, struct xdg_popup *popup, int32_t x, int32_t y,
		int32_t width, int32_t height) {}

static void popup_done(void *data, struct xdg_popup *popup) {
	panel_close();
}

static void popup_repositioned(void *data, struct xdg_popup *popup, uint32_t token) {}

static const struct xdg_popup_listener popup_listener = {
	.configure = popup_configure,
	.popup_done = popup_done,
	.repositioned = popup_repositioned,
};

void panel_close(void) {
	if (panel.id == PANEL_NONE)
		return;
	if (panel.kind->close)
		panel.kind->close();
	for (int i = 0; i < 2; i++)
		buffer_destroy(&panel.buffers[i]);
	if (panel.popup)
		xdg_popup_destroy(panel.popup);
	if (panel.xdg_surface)
		xdg_surface_destroy(panel.xdg_surface);
	if (panel.surface)
		wl_surface_destroy(panel.surface);
	panel = (struct panel_state){0};
	bar.pointer_in_panel = false;
	wl_display_flush(bar.display);
	bar_redraw(); /* the module that opened it stops being lit */
}

enum panel_id panel_open_id(void) {
	return panel.id;
}

/* Open a panel under the module at anchor_x..+anchor_width, or close it if
 * it's the one already open */
void panel_toggle(enum panel_id id, struct bar_output *o, int anchor_x, int anchor_width,
		uint32_t serial) {
	bool was = panel.id == id;
	panel_close();
	if (was || !o || !o->layer || !bar.wm_base)
		return;
	menu_close();
	panel.id = id;
	panel.kind = kinds[id];
	panel.output = o;
	if (panel.kind->open)
		panel.kind->open();
	panel.kind->size(&panel.width, &panel.height);

	panel.surface = wl_compositor_create_surface(bar.compositor);
	panel.xdg_surface = xdg_wm_base_get_xdg_surface(bar.wm_base, panel.surface);
	xdg_surface_add_listener(panel.xdg_surface, &xdg_surface_listener, NULL);
	struct xdg_positioner *pos = xdg_wm_base_create_positioner(bar.wm_base);
	xdg_positioner_set_size(pos, panel.width, panel.height);
	xdg_positioner_set_anchor_rect(pos, anchor_x, 0, anchor_width, BAR_HEIGHT);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_LEFT);
	xdg_positioner_set_constraint_adjustment(pos,
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y);
	panel.popup = xdg_surface_get_popup(panel.xdg_surface, NULL, pos);
	xdg_positioner_destroy(pos);
	xdg_popup_add_listener(panel.popup, &popup_listener, NULL);
	zwlr_layer_surface_v1_get_popup(o->layer, panel.popup);
	xdg_popup_grab(panel.popup, bar.seat, serial);
	wl_surface_commit(panel.surface);
	wl_display_flush(bar.display);
	bar_redraw();
}

/* The output it hangs off went away */
void panel_output_gone(struct bar_output *o) {
	if (panel.output == o)
		panel_close();
}

/* ---- pointer ---- */

bool panel_owns(struct wl_surface *surface) {
	return panel.surface && panel.surface == surface;
}

void panel_pointer_motion(double x, double y) {
	panel.pointer_inside = true;
	panel.pointer_x = x;
	panel.pointer_y = y;
	if (panel.held && panel.kind && panel.kind->drag) {
		panel.kind->drag(x, y);
		render();
		return;
	}
	if (panel.kind && panel.kind->motion && panel.kind->motion(x, y))
		render();
}

void panel_pointer_leave(void) {
	panel.pointer_inside = false;
	if (panel.kind && panel.kind->motion && panel.kind->motion(-1, -1))
		render();
}

/* Act on release, like the menus; a press may start a drag */
void panel_pointer_button(uint32_t button, uint32_t state) {
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		if (!panel.pointer_inside || !panel.kind)
			return;
		panel.held = true;
		if (panel.kind->down) {
			panel.kind->down(panel.pointer_x, panel.pointer_y, button);
			render();
		}
		return;
	}
	bool dragged = panel.held;
	panel.held = false;
	if ((!panel.pointer_inside && !dragged) || !panel.kind)
		return;
	panel.kind->press(panel.pointer_x, panel.pointer_y, button);
	/* It may have closed the panel */
	if (panel.id != PANEL_NONE)
		render();
}

void panel_pointer_scroll(int steps) {
	if (panel.kind && panel.kind->scroll) {
		panel.kind->scroll(steps);
		/* What's under the pointer moved */
		if (panel.pointer_inside && panel.kind->motion)
			panel.kind->motion(panel.pointer_x, panel.pointer_y);
		render();
	}
}

#ifdef BLISSBAR_TEST
/* Test builds: a press at panel coordinates */
void panel_test_click(double x, double y, uint32_t button) {
	panel_pointer_motion(x, y);
	panel_pointer_button(button, WL_POINTER_BUTTON_STATE_RELEASED);
}
#endif
