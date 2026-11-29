#define _POSIX_C_SOURCE 200809L
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <time.h>

#include "bar.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

/* Tray menus. Most apps (Electron, libappindicator, Qt) describe their menu
 * over D-Bus with com.canonical.dbusmenu and leave drawing it to the tray.
 * We fetch the whole layout when it opens and show it as xdg popups off the
 * bar: one per level, submenus opening on hover. The popup grab means a
 * click anywhere else closes it. */

#define DBUSMENU_IFACE "com.canonical.dbusmenu"
#define MENU_FONT "JetBrainsMono Nerd Font 10"
#define ROW_HEIGHT 26
#define SEPARATOR_HEIGHT 9
#define MENU_PAD 6   /* above the first row and below the last */
#define TEXT_PAD 12  /* left and right of the label */
#define MARK_SIZE 8  /* the check/radio square */
#define MAX_LEVELS 6

struct menu_node {
	int id;
	char *label;
	bool enabled, visible, separator, submenu;
	enum { TOGGLE_NONE, TOGGLE_CHECK, TOGGLE_RADIO } toggle;
	bool checked;
	struct menu_node *children;
	int nchildren;
};

struct menu_row {
	int y, height;
	struct menu_node *node;
};

struct menu_level {
	struct menu_node *node; /* whose children this level lists */
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_popup *popup;
	struct buffer buffers[2];
	int width, height;
	bool configured;
	struct menu_row rows[64];
	int nrows;
	int hover; /* row index, or -1 */
};

static struct {
	bool open;
	struct tray_item *item; /* which item it belongs to */
	char *bus_name, *path;
	struct menu_node root;
	struct bar_output *output;
	int anchor_x;
	uint32_t serial;
	struct menu_level levels[MAX_LEVELS];
	int nlevels;
	struct menu_level *pointer; /* level under the pointer */
	sd_bus_slot *layout_slot;
} menu;

static PangoFontDescription *font;

/* ---- the layout from D-Bus ---- */

static void node_free(struct menu_node *n) {
	for (int i = 0; i < n->nchildren; i++)
		node_free(&n->children[i]);
	free(n->children);
	free(n->label);
	*n = (struct menu_node){0};
}

/* Read a variant if it holds `type`, else skip it */
static bool variant(sd_bus_message *m, const char *type) {
	char t;
	const char *contents;
	if (sd_bus_message_peek_type(m, &t, &contents) <= 0 || t != 'v')
		return false;
	if (strcmp(contents, type)) {
		sd_bus_message_skip(m, "v");
		return false;
	}
	return sd_bus_message_enter_container(m, 'v', type) > 0;
}

/* "_File" shows as "File"; "__" is a literal underscore */
static char *strip_mnemonic(const char *s) {
	char *out = malloc(strlen(s) + 1), *o = out;
	if (!out)
		return NULL;
	for (; *s; s++) {
		if (*s == '_' && s[1] == '_')
			*o++ = *s++;
		else if (*s != '_')
			*o++ = *s;
	}
	*o = '\0';
	return out;
}

static int parse_node(sd_bus_message *m, struct menu_node *n) {
	*n = (struct menu_node){.enabled = true, .visible = true};
	if (sd_bus_message_enter_container(m, 'r', "ia{sv}av") <= 0 ||
			sd_bus_message_read(m, "i", &n->id) < 0 ||
			sd_bus_message_enter_container(m, 'a', "{sv}") <= 0)
		return -1;
	while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
		const char *key, *s;
		int b, i;
		if (sd_bus_message_read(m, "s", &key) < 0)
			return -1;
		if (!strcmp(key, "label") && variant(m, "s")) {
			sd_bus_message_read(m, "s", &s);
			free(n->label);
			n->label = strip_mnemonic(s);
			sd_bus_message_exit_container(m);
		} else if ((!strcmp(key, "enabled") || !strcmp(key, "visible")) && variant(m, "b")) {
			sd_bus_message_read(m, "b", &b);
			if (key[0] == 'e')
				n->enabled = b;
			else
				n->visible = b;
			sd_bus_message_exit_container(m);
		} else if (!strcmp(key, "type") && variant(m, "s")) {
			sd_bus_message_read(m, "s", &s);
			n->separator = !strcmp(s, "separator");
			sd_bus_message_exit_container(m);
		} else if (!strcmp(key, "toggle-type") && variant(m, "s")) {
			sd_bus_message_read(m, "s", &s);
			n->toggle = !strcmp(s, "checkmark") ? TOGGLE_CHECK :
				!strcmp(s, "radio") ? TOGGLE_RADIO : TOGGLE_NONE;
			sd_bus_message_exit_container(m);
		} else if (!strcmp(key, "toggle-state") && variant(m, "i")) {
			sd_bus_message_read(m, "i", &i);
			n->checked = i == 1;
			sd_bus_message_exit_container(m);
		} else if (!strcmp(key, "children-display") && variant(m, "s")) {
			sd_bus_message_read(m, "s", &s);
			n->submenu = !strcmp(s, "submenu");
			sd_bus_message_exit_container(m);
		} else {
			/* variant() already skipped a mismatched type; skip the rest */
			char t;
			if (sd_bus_message_peek_type(m, &t, NULL) > 0 && t == 'v')
				sd_bus_message_skip(m, "v");
		}
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);

	if (sd_bus_message_enter_container(m, 'a', "v") <= 0)
		return -1;
	while (sd_bus_message_enter_container(m, 'v', "(ia{sv}av)") > 0) {
		struct menu_node *grown = realloc(n->children, (n->nchildren + 1) * sizeof(*grown));
		if (!grown)
			return -1;
		n->children = grown;
		if (parse_node(m, &n->children[n->nchildren]) < 0)
			return -1;
		n->nchildren++;
		sd_bus_message_exit_container(m);
	}
	sd_bus_message_exit_container(m);
	sd_bus_message_exit_container(m);
	/* Some apps don't say children-display; having children is enough */
	if (n->nchildren > 0)
		n->submenu = true;
	return 0;
}

/* ---- popups ---- */

static void level_render(struct menu_level *lv);

static void level_destroy(struct menu_level *lv) {
	for (int i = 0; i < 2; i++)
		buffer_destroy(&lv->buffers[i]);
	if (lv->popup)
		xdg_popup_destroy(lv->popup);
	if (lv->xdg_surface)
		xdg_surface_destroy(lv->xdg_surface);
	if (lv->surface)
		wl_surface_destroy(lv->surface);
	*lv = (struct menu_level){0};
}

/* Close levels from `from` up (deepest first, as xdg-shell requires) */
static void close_from(int from) {
	for (int i = menu.nlevels - 1; i >= from; i--) {
		if (menu.pointer == &menu.levels[i])
			menu.pointer = NULL;
		level_destroy(&menu.levels[i]);
	}
	if (menu.nlevels > from)
		menu.nlevels = from;
}

void menu_close(void) {
	if (!menu.open)
		return;
	close_from(0);
	sd_bus_slot_unref(menu.layout_slot);
	menu.layout_slot = NULL;
	node_free(&menu.root);
	free(menu.bus_name);
	free(menu.path);
	menu.bus_name = menu.path = NULL;
	menu.open = false;
	menu.item = NULL;
	wl_display_flush(bar.display);
}

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
	struct menu_level *lv = data;
	xdg_surface_ack_configure(xdg_surface, serial);
	lv->configured = true;
	level_render(lv);
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void popup_configure(void *data, struct xdg_popup *popup, int32_t x, int32_t y,
		int32_t width, int32_t height) {}

static void popup_done(void *data, struct xdg_popup *popup) {
	/* Clicked elsewhere, or the compositor took it away */
	menu_close();
}

static void popup_repositioned(void *data, struct xdg_popup *popup, uint32_t token) {}

static const struct xdg_popup_listener popup_listener = {
	.configure = popup_configure,
	.popup_done = popup_done,
	.repositioned = popup_repositioned,
};

static int text_width(cairo_t *cr, const char *s) {
	PangoLayout *layout = pango_cairo_create_layout(cr);
	pango_layout_set_font_description(layout, font);
	pango_layout_set_text(layout, s, -1);
	int w;
	pango_layout_get_pixel_size(layout, &w, NULL);
	g_object_unref(layout);
	return w;
}

/* Lay the rows out and size the level */
static void level_layout(struct menu_level *lv) {
	cairo_surface_t *scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	cairo_t *cr = cairo_create(scratch);
	int y = MENU_PAD, width = 120;
	bool any_mark = false;
	lv->nrows = 0;
	for (int i = 0; i < lv->node->nchildren && lv->nrows < 64; i++) {
		struct menu_node *n = &lv->node->children[i];
		if (!n->visible)
			continue;
		if (n->toggle != TOGGLE_NONE)
			any_mark = true;
		int h = n->separator ? SEPARATOR_HEIGHT : ROW_HEIGHT;
		lv->rows[lv->nrows++] = (struct menu_row){y, h, n};
		y += h;
		if (!n->separator && n->label) {
			int w = TEXT_PAD + text_width(cr, n->label) + TEXT_PAD + (n->submenu ? 16 : 0);
			if (w > width)
				width = w;
		}
	}
	/* Room for check squares, if any row has one */
	lv->width = width + (any_mark ? MARK_SIZE + 8 : 0);
	lv->height = y + MENU_PAD;
	cairo_destroy(cr);
	cairo_surface_destroy(scratch);
}

static bool level_has_marks(struct menu_level *lv) {
	for (int i = 0; i < lv->nrows; i++)
		if (lv->rows[i].node->toggle != TOGGLE_NONE)
			return true;
	return false;
}

static void set_color(cairo_t *cr, struct color c) {
	cairo_set_source_rgb(cr, c.r, c.g, c.b);
}

static void level_draw(struct menu_level *lv, cairo_t *cr) {
	struct theme *th = &bar.theme;
	set_color(cr, th->bg);
	cairo_paint(cr);
	/* Square, with a border in the inactive-border colour */
	set_color(cr, th->border);
	cairo_set_line_width(cr, 1);
	cairo_rectangle(cr, 0.5, 0.5, lv->width - 1, lv->height - 1);
	cairo_stroke(cr);

	int mark_room = level_has_marks(lv) ? MARK_SIZE + 8 : 0;
	for (int i = 0; i < lv->nrows; i++) {
		struct menu_row *r = &lv->rows[i];
		struct menu_node *n = r->node;
		if (n->separator) {
			set_color(cr, th->border);
			cairo_rectangle(cr, TEXT_PAD / 2, r->y + r->height / 2, lv->width - TEXT_PAD, 1);
			cairo_fill(cr);
			continue;
		}
		/* Rows with an open submenu stay lit, like the hovered one */
		bool lit = n->enabled && (lv->hover == i ||
			(lv + 1 < menu.levels + menu.nlevels && (lv + 1)->node == n));
		struct color fg = !n->enabled ? th->muted : lit ? th->bg : th->text;
		if (lit) {
			set_color(cr, th->accent);
			cairo_rectangle(cr, 1, r->y, lv->width - 2, r->height);
			cairo_fill(cr);
		}
		if (n->toggle != TOGGLE_NONE) {
			double mx = TEXT_PAD, my = r->y + (r->height - MARK_SIZE) / 2.0;
			set_color(cr, fg);
			cairo_rectangle(cr, mx + 0.5, my + 0.5, MARK_SIZE - 1, MARK_SIZE - 1);
			cairo_stroke(cr);
			if (n->checked) {
				cairo_rectangle(cr, mx + 2, my + 2, MARK_SIZE - 4, MARK_SIZE - 4);
				cairo_fill(cr);
			}
		}
		if (n->label) {
			PangoLayout *layout = pango_cairo_create_layout(cr);
			pango_layout_set_font_description(layout, font);
			pango_layout_set_text(layout, n->label, -1);
			int tw, th_;
			pango_layout_get_pixel_size(layout, &tw, &th_);
			set_color(cr, fg);
			cairo_move_to(cr, TEXT_PAD + mark_room, r->y + (r->height - th_) / 2.0);
			pango_cairo_show_layout(cr, layout);
			g_object_unref(layout);
		}
		if (n->submenu) {
			/* A small square arrowhead */
			double ax = lv->width - TEXT_PAD - 4, ay = r->y + r->height / 2.0;
			set_color(cr, fg);
			cairo_move_to(cr, ax, ay - 4);
			cairo_line_to(cr, ax + 4, ay);
			cairo_line_to(cr, ax, ay + 4);
			cairo_close_path(cr);
			cairo_fill(cr);
		}
	}
}

static void level_render(struct menu_level *lv) {
	if (!lv->configured || !menu.output)
		return;
	int scale = menu.output->scale;
	struct buffer *b = buffer_pick(bar.shm, lv->buffers, lv->width * scale, lv->height * scale);
	if (!b)
		return;
	cairo_t *cr = cairo_create(b->cairo);
	cairo_scale(cr, scale, scale);
	level_draw(lv, cr);
	cairo_destroy(cr);
	cairo_surface_flush(b->cairo);
	wl_surface_set_buffer_scale(lv->surface, scale);
	wl_surface_attach(lv->surface, b->wl_buffer, 0, 0);
	wl_surface_damage_buffer(lv->surface, 0, 0, b->width, b->height);
	wl_surface_commit(lv->surface);
	b->busy = true;
}

/* Open a level listing node's children. Level 0 hangs off the bar under
 * the tray icon; deeper ones beside the row that opened them. */
static void level_open(struct menu_node *node, struct menu_row *from) {
	if (menu.nlevels == MAX_LEVELS || !bar.wm_base)
		return;
	int index = menu.nlevels;
	struct menu_level *lv = &menu.levels[index];
	*lv = (struct menu_level){.node = node, .hover = -1};
	level_layout(lv);
	if (lv->nrows == 0)
		return;
	menu.nlevels++;

	lv->surface = wl_compositor_create_surface(bar.compositor);
	lv->xdg_surface = xdg_wm_base_get_xdg_surface(bar.wm_base, lv->surface);
	xdg_surface_add_listener(lv->xdg_surface, &xdg_surface_listener, lv);

	struct xdg_positioner *pos = xdg_wm_base_create_positioner(bar.wm_base);
	xdg_positioner_set_size(pos, lv->width, lv->height);
	if (index == 0) {
		xdg_positioner_set_anchor_rect(pos, menu.anchor_x, 0, BAR_HEIGHT, BAR_HEIGHT);
		xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
		xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
		xdg_positioner_set_constraint_adjustment(pos,
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y);
	} else {
		/* Overlap the parent's border so the two read as one */
		xdg_positioner_set_anchor_rect(pos, 0, from->y - MENU_PAD,
			menu.levels[index - 1].width - 1, from->height);
		xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_RIGHT);
		xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
		xdg_positioner_set_constraint_adjustment(pos,
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
			XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
	}

	struct xdg_surface *parent = index == 0 ? NULL : menu.levels[index - 1].xdg_surface;
	lv->popup = xdg_surface_get_popup(lv->xdg_surface, parent, pos);
	xdg_positioner_destroy(pos);
	xdg_popup_add_listener(lv->popup, &popup_listener, lv);
	if (index == 0)
		zwlr_layer_surface_v1_get_popup(menu.output->layer, lv->popup);
	xdg_popup_grab(lv->popup, bar.seat, menu.serial);
	wl_surface_commit(lv->surface);
	wl_display_flush(bar.display);
}

static int layout_reply(sd_bus_message *m, void *data, sd_bus_error *ret) {
	menu.layout_slot = sd_bus_slot_unref(menu.layout_slot);
	uint32_t revision;
	if (sd_bus_message_is_method_error(m, NULL) ||
			sd_bus_message_read(m, "u", &revision) < 0 ||
			parse_node(m, &menu.root) < 0) {
		menu_close();
		return 0;
	}
	level_open(&menu.root, NULL);
	if (menu.nlevels == 0)
		menu_close(); /* nothing to show */
	return 0;
}

bool menu_open(struct tray_item *it, struct bar_output *o, int anchor_x, uint32_t serial) {
	if (!it->menu_path || !o || !o->layer)
		return false;
	menu_close();
	panel_close();
	if (!font)
		font = pango_font_description_from_string(MENU_FONT);
	menu.open = true;
	menu.item = it;
	menu.bus_name = strdup(it->bus_name);
	menu.path = strdup(it->menu_path);
	menu.output = o;
	menu.anchor_x = anchor_x;
	menu.serial = serial;
	/* Let the app refresh it first (it may build the menu lazily) */
	sd_bus *bus = tray_bus();
	sd_bus_call_method_async(bus, NULL, menu.bus_name, menu.path, DBUSMENU_IFACE,
		"AboutToShow", NULL, NULL, "i", 0);
	sd_bus_call_method_async(bus, &menu.layout_slot, menu.bus_name, menu.path,
		DBUSMENU_IFACE, "GetLayout", layout_reply, NULL, "iias", 0, -1, 0);
	sd_bus_flush(bus);
	return true;
}

bool menu_is_open_for(struct tray_item *it) {
	return menu.open && menu.item == it;
}

/* The tray item went away or moved in the array */
void menu_item_gone(struct tray_item *it) {
	if (menu.item == it)
		menu_close();
}

/* ---- pointer ---- */

bool menu_owns(struct wl_surface *surface) {
	for (int i = 0; i < menu.nlevels; i++)
		if (menu.levels[i].surface == surface)
			return true;
	return false;
}

static void hover_at(struct menu_level *lv, double y) {
	int hover = -1;
	for (int i = 0; i < lv->nrows; i++)
		if (y >= lv->rows[i].y && y < lv->rows[i].y + lv->rows[i].height &&
				!lv->rows[i].node->separator && lv->rows[i].node->enabled)
			hover = i;
	if (hover == lv->hover)
		return;
	lv->hover = hover;
	int index = lv - menu.levels;
	/* Moving within a level closes what it had open, unless the pointer
	 * is on the row that opened it */
	struct menu_node *open_child = index + 1 < menu.nlevels ? menu.levels[index + 1].node : NULL;
	struct menu_node *target = hover >= 0 ? lv->rows[hover].node : NULL;
	if (open_child && open_child != target)
		close_from(index + 1);
	if (target && target->submenu && index + 1 >= menu.nlevels)
		level_open(target, &lv->rows[hover]);
	level_render(lv);
}

void menu_pointer_enter(struct wl_surface *surface, double x, double y) {
	menu.pointer = NULL;
	for (int i = 0; i < menu.nlevels; i++)
		if (menu.levels[i].surface == surface)
			menu.pointer = &menu.levels[i];
	if (menu.pointer)
		hover_at(menu.pointer, y);
}

void menu_pointer_motion(double x, double y) {
	if (menu.pointer)
		hover_at(menu.pointer, y);
}

void menu_pointer_leave(void) {
	struct menu_level *lv = menu.pointer;
	menu.pointer = NULL;
	/* Keep the row that opened a submenu lit; drop a plain hover */
	if (lv && lv->hover >= 0 && !lv->rows[lv->hover].node->submenu) {
		lv->hover = -1;
		level_render(lv);
	}
}

/* Act on release, so the press that opened the menu doesn't pick from it */
void menu_pointer_button(uint32_t button, uint32_t state) {
	struct menu_level *lv = menu.pointer;
	if (state != WL_POINTER_BUTTON_STATE_RELEASED || !lv || lv->hover < 0)
		return;
	struct menu_node *n = lv->rows[lv->hover].node;
	if (n->submenu)
		return; /* hovering opened it already */
	sd_bus *bus = tray_bus();
	sd_bus_call_method_async(bus, NULL, menu.bus_name, menu.path, DBUSMENU_IFACE,
		"Event", NULL, NULL, "isvu", n->id, "clicked", "i", 0, (uint32_t)time(NULL));
	sd_bus_flush(bus);
	menu_close();
}

#ifdef BLISSBAR_TEST
/* Test builds only: drive the menu without a pointer. Hover row `row` of
 * level `level`, then (if click) release on it. */
void menu_test_pointer(int level, int row, bool click) {
	if (level >= menu.nlevels || row >= menu.levels[level].nrows)
		return;
	struct menu_level *lv = &menu.levels[level];
	menu.pointer = lv;
	struct menu_row *r = &lv->rows[row];
	hover_at(lv, r->y + r->height / 2.0);
	if (click)
		menu_pointer_button(0x110, WL_POINTER_BUTTON_STATE_RELEASED);
}
#endif
