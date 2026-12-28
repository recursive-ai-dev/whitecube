#define _GNU_SOURCE
#include "config-ui.h"
#include <ctype.h>
#include <glib.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const CATEGORIES[] = {
    "all", "browser", "network", "javascript", "content",
    "layout", "privacy", "security", "devtools", "custom"
};
#define CATEGORY_COUNT (sizeof(CATEGORIES) / sizeof(CATEGORIES[0]))

static void set_color(cairo_t *c, unsigned rgb) {
    cairo_set_source_rgb(c, (rgb >> 16) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0);
}

static void fill_box(cairo_t *c, double x, double y, double w, double h, unsigned rgb) {
    set_color(c, rgb);
    cairo_rectangle(c, x, y, w, h);
    cairo_fill(c);
}

static void stroke_box(cairo_t *c, double x, double y, double w, double h, unsigned rgb, double lw) {
    set_color(c, rgb);
    cairo_set_line_width(c, lw);
    cairo_rectangle(c, x + lw * 0.5, y + lw * 0.5, fmax(0, w - lw), fmax(0, h - lw));
    cairo_stroke(c);
}

static void draw_text(cairo_t *c, double x, double y, const char *t, double size,
                      unsigned rgb, double width, bool bold, bool mono) {
    if (!t) return;
    PangoLayout *l = pango_cairo_create_layout(c);
    PangoFontDescription *f = pango_font_description_new();
    pango_font_description_set_family(f, mono ? "monospace" : "sans-serif");
    pango_font_description_set_absolute_size(f, size * PANGO_SCALE);
    pango_font_description_set_weight(f, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(l, f);
    pango_layout_set_text(l, t, -1);
    if (width > 0) {
        pango_layout_set_width(l, (int)(width * PANGO_SCALE));
        pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    }
    pango_layout_set_single_paragraph_mode(l, TRUE);
    set_color(c, rgb);
    cairo_move_to(c, x, y);
    pango_cairo_show_layout(c, l);
    g_object_unref(l);
    pango_font_description_free(f);
}

static void draw_input(cairo_t *c, double x, double y, double w, double h,
                       const char *value, size_t cursor, bool focused, bool select_all,
                       const char *placeholder, double size, bool mono,
                       unsigned bg, unsigned ink, unsigned muted, unsigned border, unsigned sel_bg) {
    fill_box(c, x, y, w, h, bg);
    stroke_box(c, x, y, w, h, border, focused ? 1.5 : 1.0);
    if (!*value && !focused && placeholder) {
        draw_text(c, x + 8, y + (h - size) * 0.42, placeholder, size, muted, w - 16, false, false);
        return;
    }
    PangoLayout *layout = pango_cairo_create_layout(c);
    PangoFontDescription *font = pango_font_description_new();
    pango_font_description_set_family(font, mono ? "monospace" : "sans-serif");
    pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_layout_set_text(layout, value, -1);
    size_t len = strlen(value);
    if (cursor > len) cursor = len;
    PangoRectangle caret;
    pango_layout_get_cursor_pos(layout, (int)cursor, &caret, NULL);
    double cx = caret.x / (double)PANGO_SCALE;
    double inner_w = fmax(1.0, w - 16.0);
    double offset = focused ? fmax(0.0, cx - (inner_w - 6.0)) : 0.0;
    cairo_save(c);
    cairo_rectangle(c, x + 6, y + 2, inner_w + 4, h - 4);
    cairo_clip(c);
    if (focused && select_all && *value)
        fill_box(c, x + 7, y + 4, inner_w, h - 8, sel_bg);
    set_color(c, ink);
    cairo_move_to(c, x + 8 - offset, y + (h - size) * 0.42);
    pango_cairo_show_layout(c, layout);
    if (focused && !select_all)
        fill_box(c, x + 8 + cx - offset, y + 5, 1.4, h - 10, ink);
    cairo_restore(c);
    pango_font_description_free(font);
    g_object_unref(layout);
}

static bool contains_ci(const char *haystack, const char *needle) {
    if (!needle || !*needle) return true;
    if (!haystack) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen) return true;
    }
    return false;
}

void cb_config_ui_refresh(struct cb_config_ui *ui, const struct cb_prefs *prefs) {
    ui->count = 0;
    size_t total = cb_prefs_count(prefs);
    for (size_t i = 0; i < total; i++) {
        const struct cb_pref *p = cb_prefs_at(prefs, i);
        if (!p) continue;
        if (ui->modified_only && !p->modified && !p->custom) continue;
        if (*ui->category && strcmp(ui->category, "all") != 0) {
            if (!strcmp(ui->category, "custom")) {
                if (!p->custom) continue;
            } else if (!p->category || strcmp(p->category, ui->category) != 0) {
                continue;
            }
        }
        if (*ui->filter) {
            char val[256];
            cb_prefs_format_value(p, val, sizeof val);
            if (!contains_ci(p->key, ui->filter) &&
                !contains_ci(p->legacy_key, ui->filter) &&
                !contains_ci(val, ui->filter) &&
                !contains_ci(p->description, ui->filter))
                continue;
        }
        ui->indices[ui->count++] = i;
    }
    if (ui->count == 0) {
        ui->selected = 0;
        ui->scroll = 0;
    } else {
        if (ui->selected >= ui->count) ui->selected = ui->count - 1;
        if (ui->scroll > ui->selected) ui->scroll = ui->selected;
    }
}

void cb_config_ui_open(struct cb_config_ui *ui, const struct cb_prefs *prefs) {
    bool was_active = ui->active;
    ui->active = true;
    if (!was_active) {
        ui->filter[0] = 0;
        ui->filter_cursor = 0;
        ui->filter_focus = false;
        ui->modified_only = false;
        strcpy(ui->category, "all");
        ui->selected = 0;
        ui->scroll = 0;
        ui->editing = false;
        ui->adding = false;
        ui->message[0] = 0;
        ui->message_error = false;
    }
    cb_config_ui_refresh(ui, prefs);
}

void cb_config_ui_close(struct cb_config_ui *ui) {
    ui->active = false;
    ui->editing = false;
    ui->adding = false;
    ui->filter_focus = false;
}

static double table_top(const struct cb_config_ui *ui, double scale) {
    double y = 114 * scale;
    if (ui->adding) y += 52 * scale;
    if (*ui->message) y += 28 * scale;
    return y + 28 * scale; /* table header height */
}

static double row_height(double scale) { return 48 * scale; }

static size_t visible_rows(const struct cb_config_ui *ui, double h, double scale) {
    double avail = h - table_top(ui, scale) - 28 * scale;
    if (avail < row_height(scale)) return 1;
    return (size_t)floor(avail / row_height(scale));
}

static void ensure_visible(struct cb_config_ui *ui, double h, double scale) {
    size_t vis = visible_rows(ui, h, scale);
    if (ui->selected < ui->scroll) ui->scroll = ui->selected;
    else if (ui->selected >= ui->scroll + vis) ui->scroll = ui->selected - vis + 1;
}

static void set_msg(struct cb_config_ui *ui, const char *msg, bool err) {
    snprintf(ui->message, sizeof ui->message, "%s", msg ? msg : "");
    ui->message_error = err;
}

static bool text_insert(char *buf, size_t cap, size_t *cursor, bool *select_all, const char *utf8) {
    if (!utf8 || !*utf8 || !g_utf8_validate(utf8, -1, NULL)) return false;
    for (const unsigned char *p = (const unsigned char *)utf8; *p; p++)
        if (*p < 32 || *p == 127) return false;
    size_t len = strlen(buf), add = strlen(utf8), pos = *cursor;
    if (select_all && *select_all) { len = pos = 0; }
    if (pos > len) pos = len;
    if (len + add >= cap) return false;
    if (select_all && *select_all) { buf[0] = 0; *select_all = false; }
    memmove(buf + pos + add, buf + pos, len - pos + 1);
    memcpy(buf + pos, utf8, add);
    *cursor = pos + add;
    return true;
}

static bool text_edit_nav(char *buf, size_t *cursor, bool *select_all, xkb_keysym_t sym) {
    size_t len = strlen(buf), pos = *cursor;
    if (pos > len) pos = len;
    if (sym == XKB_KEY_BackSpace) {
        if (select_all && *select_all) { buf[0] = 0; *cursor = 0; *select_all = false; return true; }
        if (!pos) return false;
        size_t prev = pos - 1;
        while (prev && ((unsigned char)buf[prev] & 0xc0) == 0x80) prev--;
        memmove(buf + prev, buf + pos, len - pos + 1);
        *cursor = prev;
        return true;
    }
    if (sym == XKB_KEY_Delete) {
        if (select_all && *select_all) { buf[0] = 0; *cursor = 0; *select_all = false; return true; }
        if (pos >= len) return false;
        size_t next = pos + 1;
        while (next < len && ((unsigned char)buf[next] & 0xc0) == 0x80) next++;
        memmove(buf + pos, buf + next, len - next + 1);
        return true;
    }
    if (sym == XKB_KEY_Home) { if (select_all) *select_all = false; *cursor = 0; return true; }
    if (sym == XKB_KEY_End) { if (select_all) *select_all = false; *cursor = len; return true; }
    if (sym == XKB_KEY_Left) {
        if (select_all) *select_all = false;
        if (pos) { pos--; while (pos && ((unsigned char)buf[pos] & 0xc0) == 0x80) pos--; *cursor = pos; }
        return true;
    }
    if (sym == XKB_KEY_Right) {
        if (select_all) *select_all = false;
        if (pos < len) { pos++; while (pos < len && ((unsigned char)buf[pos] & 0xc0) == 0x80) pos++; *cursor = pos; }
        return true;
    }
    return false;
}

static void start_edit_selected(struct cb_config_ui *ui, const struct cb_prefs *prefs) {
    if (!ui->count || ui->selected >= ui->count) return;
    const struct cb_pref *p = cb_prefs_at(prefs, ui->indices[ui->selected]);
    if (!p) return;
    ui->editing = true;
    ui->adding = false;
    ui->filter_focus = false;
    snprintf(ui->edit_key, sizeof ui->edit_key, "%s", p->key);
    cb_prefs_format_value(p, ui->edit_buf, sizeof ui->edit_buf);
    ui->edit_cursor = strlen(ui->edit_buf);
    ui->edit_select_all = true;
    ui->message[0] = 0;
}

static int activate_selected(struct cb_config_ui *ui, struct cb_prefs *prefs) {
    if (!ui->count || ui->selected >= ui->count) return 0;
    const struct cb_pref *p = cb_prefs_at(prefs, ui->indices[ui->selected]);
    if (!p) return 0;
    if (p->type == CB_PREF_BOOL) {
        char key[CB_PREF_KEY_MAX], err[256];
        snprintf(key, sizeof key, "%s", p->key);
        if (cb_prefs_toggle(prefs, key, err, sizeof err)) {
            set_msg(ui, err, true);
            return 0;
        }
        const struct cb_pref *after = cb_prefs_find(prefs, key);
        char msg[256];
        snprintf(msg, sizeof msg, "Set %s = %s", key, (after && after->b) ? "true" : "false");
        set_msg(ui, msg, false);
        cb_config_ui_refresh(ui, prefs);
        return 1;
    }
    start_edit_selected(ui, prefs);
    return 0;
}

static int commit_edit(struct cb_config_ui *ui, struct cb_prefs *prefs) {
    char err[256];
    if (cb_prefs_set_from_string(prefs, ui->edit_key, ui->edit_buf, err, sizeof err)) {
        set_msg(ui, err, true);
        return 0;
    }
    char msg[256];
    snprintf(msg, sizeof msg, "Updated %s", ui->edit_key);
    set_msg(ui, msg, false);
    ui->editing = false;
    cb_config_ui_refresh(ui, prefs);
    return 1;
}

static int commit_add(struct cb_config_ui *ui, struct cb_prefs *prefs) {
    char err[256];
    if (!*ui->add_key) {
        set_msg(ui, "Enter a preference key (e.g. my.custom.setting).", true);
        return 0;
    }
    const char *val = ui->add_val;
    if (!*val && ui->add_type == CB_PREF_BOOL) val = "true";
    else if (!*val && (ui->add_type == CB_PREF_INT || ui->add_type == CB_PREF_FLOAT)) val = "0";
    if (cb_prefs_add_custom(prefs, ui->add_key, ui->add_type, val, err, sizeof err)) {
        set_msg(ui, err, true);
        return 0;
    }
    char msg[256];
    snprintf(msg, sizeof msg, "Added preference %s", ui->add_key);
    set_msg(ui, msg, false);
    ui->adding = false;
    ui->add_key[0] = 0;
    ui->add_val[0] = 0;
    ui->add_cursor = 0;
    cb_config_ui_refresh(ui, prefs);
    return 1;
}

void cb_config_ui_draw(struct cb_config_ui *ui, const struct cb_prefs *prefs,
                       cairo_t *c, double x, double y, double w, double h,
                       double scale, bool dark, bool strong_contrast) {
    double s = scale;
    unsigned bg      = strong_contrast ? (dark ? 0x000000 : 0xffffff) : (dark ? 0x16191e : 0xfafbf8);
    unsigned panel   = strong_contrast ? (dark ? 0x000000 : 0xffffff) : (dark ? 0x1f242c : 0xf0f3ee);
    unsigned row_alt = dark ? 0x1a1e25 : 0xf4f6f2;
    unsigned row_sel = dark ? 0x243b35 : 0xdbece4;
    unsigned ink     = dark ? 0xedf0f2 : 0x18201b;
    unsigned muted   = dark ? 0x9aa4af : 0x556058;
    unsigned accent  = dark ? 0x54c6a8 : 0x1f6b5c;
    unsigned border  = strong_contrast ? ink : (dark ? 0x343c48 : 0xcdd6cb);
    unsigned input_bg= dark ? 0x101318 : 0xffffff;
    unsigned btn_bg  = dark ? 0x2a313c : 0xe4ebe2;
    unsigned btn_act = dark ? 0x2c564a : 0xc5dfd3;
    unsigned mod_bg  = dark ? 0x3b331d : 0xfbf0cc;
    unsigned mod_ink = dark ? 0xf5d47a : 0x7b5600;
    unsigned cust_bg = dark ? 0x2b2546 : 0xe7e0fa;
    unsigned cust_ink= dark ? 0xc8b8ff : 0x4b3391;
    unsigned err_bg  = dark ? 0x451c22 : 0xfde8ea;
    unsigned err_ink = dark ? 0xff8a96 : 0xb01028;
    unsigned ok_bg   = dark ? 0x1a382c : 0xe0f3e8;
    unsigned ok_ink  = dark ? 0x7ee0b4 : 0x145c3e;

    fill_box(c, x, y, w, h, bg);

    /* Header bar */
    fill_box(c, x, y, w, 50 * s, panel);
    fill_box(c, x, y + 50 * s - 1, w, 1, border);
    draw_text(c, x + 20 * s, y + 10 * s, "about:config", 18 * s, accent, 220 * s, true, true);

    size_t total = cb_prefs_count(prefs), modified = 0, custom = 0;
    for (size_t i = 0; i < total; i++) {
        const struct cb_pref *p = cb_prefs_at(prefs, i);
        if (p && p->modified) modified++;
        if (p && p->custom) custom++;
    }
    char subtitle[160];
    snprintf(subtitle, sizeof subtitle, "%zu shown / %zu total · %zu modified · %zu custom",
             ui->count, total, modified, custom);
    draw_text(c, x + 20 * s, y + 32 * s, subtitle, 11 * s, muted, fmax(120, w - 420 * s), false, false);

    /* Top-right action buttons */
    double bw = 90 * s, bh = 28 * s, by = y + 11 * s, gap = 8 * s;
    double bx4 = x + w - 18 * s - bw;
    double bx3 = bx4 - gap - bw;
    double bx2 = bx3 - gap - (bw + 18 * s);
    double bx1 = bx2 - gap - (bw + 6 * s);

    fill_box(c, bx1, by, bw + 6 * s, bh, ui->adding ? btn_act : btn_bg);
    stroke_box(c, bx1, by, bw + 6 * s, bh, border, 1);
    draw_text(c, bx1 + 10 * s, by + 7 * s, "+ New Pref", 11 * s, ink, bw - 8 * s, true, false);

    fill_box(c, bx2, by, bw + 18 * s, bh, ui->modified_only ? btn_act : btn_bg);
    stroke_box(c, bx2, by, bw + 18 * s, bh, ui->modified_only ? accent : border, 1);
    draw_text(c, bx2 + 10 * s, by + 7 * s, ui->modified_only ? "✓ Modified" : "Modified only", 11 * s, ink, bw + 4 * s, ui->modified_only, false);

    fill_box(c, bx3, by, bw, bh, btn_bg);
    stroke_box(c, bx3, by, bw, bh, border, 1);
    draw_text(c, bx3 + 18 * s, by + 7 * s, "Reload", 11 * s, ink, bw - 20 * s, false, false);

    fill_box(c, bx4, by, bw, bh, btn_bg);
    stroke_box(c, bx4, by, bw, bh, border, 1);
    draw_text(c, bx4 + 12 * s, by + 7 * s, "Reset All", 11 * s, err_ink, bw - 16 * s, true, false);

    /* Search input bar */
    double sy = y + 58 * s;
    draw_input(c, x + 20 * s, sy, fmax(160, w - 40 * s), 28 * s,
               ui->filter, ui->filter_cursor, ui->filter_focus, false,
               "Filter preferences by key, value, or description…  (press / to search)",
               12 * s, false, input_bg, ink, muted, ui->filter_focus ? accent : border, row_sel);

    /* Category filter pills */
    double cy = y + 90 * s, cx = x + 20 * s;
    for (size_t i = 0; i < CATEGORY_COUNT; i++) {
        double cw = (strlen(CATEGORIES[i]) * 7.2 + 18) * s;
        if (cx + cw > x + w - 16 * s) break;
        bool active_cat = (!*ui->category && i == 0) || !strcmp(ui->category, CATEGORIES[i]);
        fill_box(c, cx, cy, cw, 20 * s, active_cat ? btn_act : btn_bg);
        stroke_box(c, cx, cy, cw, 20 * s, active_cat ? accent : border, 1);
        draw_text(c, cx + 8 * s, cy + 4 * s, CATEGORIES[i], 10 * s, active_cat ? accent : ink, cw - 12 * s, active_cat, false);
        cx += cw + 6 * s;
    }

    double cur_y = y + 114 * s;

    /* Optional "+ New Preference" creator bar */
    if (ui->adding) {
        fill_box(c, x + 20 * s, cur_y + 4 * s, fmax(200, w - 40 * s), 44 * s, panel);
        stroke_box(c, x + 20 * s, cur_y + 4 * s, fmax(200, w - 40 * s), 44 * s, accent, 1.2);
        double aw = fmax(200, w - 40 * s);
        double kx = x + 28 * s, kw = aw * 0.36;
        double tx = kx + kw + 8 * s, tw = 74 * s;
        double vx = tx + tw + 8 * s, vw = fmax(80, aw - kw - tw - 170 * s);
        double addx = vx + vw + 8 * s, addw = 64 * s;
        double canx = addx + addw + 6 * s, canw = 64 * s;

        draw_input(c, kx, cur_y + 11 * s, kw, 30 * s, ui->add_key,
                   ui->add_field == 0 ? ui->add_cursor : strlen(ui->add_key),
                   ui->add_field == 0, false, "new.preference.key", 11 * s, true,
                   input_bg, ink, muted, ui->add_field == 0 ? accent : border, row_sel);

        fill_box(c, tx, cur_y + 11 * s, tw, 30 * s, ui->add_field == 1 ? btn_act : btn_bg);
        stroke_box(c, tx, cur_y + 11 * s, tw, 30 * s, ui->add_field == 1 ? accent : border, 1);
        draw_text(c, tx + 10 * s, cur_y + 19 * s, cb_prefs_type_name(ui->add_type), 11 * s, accent, tw - 14 * s, true, true);

        draw_input(c, vx, cur_y + 11 * s, vw, 30 * s, ui->add_val,
                   ui->add_field == 2 ? ui->add_cursor : strlen(ui->add_val),
                   ui->add_field == 2, false, "value", 11 * s, true,
                   input_bg, ink, muted, ui->add_field == 2 ? accent : border, row_sel);

        fill_box(c, addx, cur_y + 11 * s, addw, 30 * s, accent);
        draw_text(c, addx + 18 * s, cur_y + 19 * s, "Add", 11 * s, 0xffffff, addw - 16 * s, true, false);

        fill_box(c, canx, cur_y + 11 * s, canw, 30 * s, btn_bg);
        stroke_box(c, canx, cur_y + 11 * s, canw, 30 * s, border, 1);
        draw_text(c, canx + 12 * s, cur_y + 19 * s, "Cancel", 11 * s, ink, canw - 12 * s, false, false);
        cur_y += 52 * s;
    }

    /* Feedback banner */
    if (*ui->message) {
        fill_box(c, x + 20 * s, cur_y + 2 * s, fmax(160, w - 40 * s), 22 * s, ui->message_error ? err_bg : ok_bg);
        draw_text(c, x + 28 * s, cur_y + 7 * s, ui->message, 11 * s, ui->message_error ? err_ink : ok_ink, fmax(120, w - 56 * s), true, false);
        cur_y += 28 * s;
    }

    /* Table column header */
    double col_key_x = x + 20 * s;
    double col_key_w = fmax(160, (w - 40 * s) * 0.42);
    double col_type_x = col_key_x + col_key_w + 8 * s;
    double col_type_w = 56 * s;
    double col_val_x = col_type_x + col_type_w + 8 * s;
    double col_act_w = 128 * s;
    double col_val_w = fmax(90, x + w - 24 * s - col_act_w - col_val_x);
    double col_act_x = col_val_x + col_val_w + 8 * s;

    fill_box(c, x, cur_y, w, 26 * s, panel);
    fill_box(c, x, cur_y + 26 * s - 1, w, 1, border);
    draw_text(c, col_key_x, cur_y + 7 * s, "Preference Name", 11 * s, muted, col_key_w, true, false);
    draw_text(c, col_type_x, cur_y + 7 * s, "Type", 11 * s, muted, col_type_w, true, false);
    draw_text(c, col_val_x, cur_y + 7 * s, "Value", 11 * s, muted, col_val_w, true, false);
    draw_text(c, col_act_x, cur_y + 7 * s, "Actions", 11 * s, muted, col_act_w, true, false);

    double rows_y = cur_y + 28 * s;
    double rh = row_height(s);
    size_t vis = visible_rows(ui, h, s);
    if (ui->follow_selection) {
        ensure_visible(ui, h, s);
        ui->follow_selection = false;
    }
    if (ui->scroll > ui->count) ui->scroll = 0;

    if (ui->count == 0) {
        draw_text(c, x + 28 * s, rows_y + 20 * s, "No matching preferences. Press N to create a custom preference, or clear the filter.", 13 * s, muted, w - 56 * s, false, false);
    } else {
        for (size_t i = 0; i < vis && ui->scroll + i < ui->count; i++) {
            size_t list_i = ui->scroll + i;
            const struct cb_pref *p = cb_prefs_at(prefs, ui->indices[list_i]);
            if (!p) continue;
            double ry = rows_y + i * rh;
            bool sel = list_i == ui->selected;
            fill_box(c, x, ry, w, rh, sel ? row_sel : (list_i % 2 ? row_alt : bg));
            fill_box(c, x, ry + rh - 1, w, 1, border);

            /* Key name + badges */
            double key_draw_w = col_key_w;
            if (p->custom) {
                double bw_tag = 48 * s;
                fill_box(c, col_key_x + col_key_w - bw_tag, ry + 6 * s, bw_tag, 16 * s, cust_bg);
                draw_text(c, col_key_x + col_key_w - bw_tag + 5 * s, ry + 8 * s, "custom", 9 * s, cust_ink, bw_tag - 6 * s, true, false);
                key_draw_w -= bw_tag + 4 * s;
            } else if (p->modified) {
                double bw_tag = 56 * s;
                fill_box(c, col_key_x + col_key_w - bw_tag, ry + 6 * s, bw_tag, 16 * s, mod_bg);
                draw_text(c, col_key_x + col_key_w - bw_tag + 5 * s, ry + 8 * s, "modified", 9 * s, mod_ink, bw_tag - 6 * s, true, false);
                key_draw_w -= bw_tag + 4 * s;
            }
            draw_text(c, col_key_x, ry + 6 * s, p->key, 12 * s, p->modified || p->custom ? accent : ink, key_draw_w, p->modified || p->custom, true);

            /* Description + default/bounds subtitle */
            char desc[320];
            if (p->custom) {
                snprintf(desc, sizeof desc, "Custom user preference");
            } else {
                char defv[96];
                cb_prefs_format_default(p, defv, sizeof defv);
                if (p->enum_values)
                    snprintf(desc, sizeof desc, "%s (default: %s; options: %s)", p->description ? p->description : "", defv, p->enum_values);
                else if (p->type == CB_PREF_INT && (p->min_i || p->max_i))
                    snprintf(desc, sizeof desc, "%s (default: %s; range: %lld..%lld)", p->description ? p->description : "", defv, (long long)p->min_i, (long long)p->max_i);
                else if (p->type == CB_PREF_FLOAT && (p->min_f || p->max_f))
                    snprintf(desc, sizeof desc, "%s (default: %s; range: %.2g..%.2g)", p->description ? p->description : "", defv, p->min_f, p->max_f);
                else
                    snprintf(desc, sizeof desc, "%s (default: %s)", p->description ? p->description : "", defv);
            }
            draw_text(c, col_key_x, ry + 26 * s, desc, 10 * s, muted, col_key_w + col_type_w + col_val_w, false, false);

            /* Type badge */
            draw_text(c, col_type_x, ry + 7 * s, cb_prefs_type_name(p->type), 11 * s, muted, col_type_w, false, true);

            /* Value or inline editor */
            if (ui->editing && sel && !strcmp(ui->edit_key, p->key)) {
                draw_input(c, col_val_x, ry + 3 * s, col_val_w, 22 * s,
                           ui->edit_buf, ui->edit_cursor, true, ui->edit_select_all,
                           "", 11 * s, true, input_bg, ink, muted, accent, row_sel);
            } else {
                char val[512];
                cb_prefs_format_value(p, val, sizeof val);
                unsigned vink = p->type == CB_PREF_BOOL ? (p->b ? ok_ink : err_ink) : ink;
                draw_text(c, col_val_x, ry + 6 * s, *val ? val : "(empty)", 12 * s, *val ? vink : muted, col_val_w, p->modified || p->type == CB_PREF_BOOL, true);
            }

            /* Action buttons */
            double abw = 56 * s, abh = 22 * s, aby = ry + 4 * s;
            fill_box(c, col_act_x, aby, abw, abh, btn_bg);
            stroke_box(c, col_act_x, aby, abw, abh, border, 1);
            const char *act1 = (ui->editing && sel) ? "Save" : (p->type == CB_PREF_BOOL ? "Toggle" : "Edit");
            draw_text(c, col_act_x + 8 * s, aby + 5 * s, act1, 10 * s, accent, abw - 10 * s, true, false);

            if (p->modified || p->custom) {
                double rx2 = col_act_x + abw + 6 * s;
                fill_box(c, rx2, aby, abw, abh, btn_bg);
                stroke_box(c, rx2, aby, abw, abh, border, 1);
                draw_text(c, rx2 + 10 * s, aby + 5 * s, p->custom ? "Delete" : "Reset", 10 * s, err_ink, abw - 10 * s, false, false);
            }
        }

        /* Scrollbar */
        if (ui->count > vis) {
            double track_h = vis * rh;
            double thumb_h = fmax(24 * s, track_h * (double)vis / (double)ui->count);
            double thumb_y = rows_y + (track_h - thumb_h) * (double)ui->scroll / (double)(ui->count - vis);
            fill_box(c, x + w - 7 * s, thumb_y, 5 * s, thumb_h, muted);
        }
    }

    /* Footer hint */
    fill_box(c, x, y + h - 26 * s, w, 26 * s, panel);
    fill_box(c, x, y + h - 26 * s, w, 1, border);
    draw_text(c, x + 20 * s, y + h - 19 * s,
              ui->editing ? "Enter save · Ctrl+A/C/V edit · Esc cancel"
              : ui->adding ? "Tab next field · Space cycle type · Enter add · Esc cancel"
              : "/ search · ↑↓ navigate · Enter toggle/edit · R reset · N new pref · M modified only · Ctrl+L address",
              10.5 * s, muted, w - 40 * s, false, false);
}

int cb_config_ui_key(struct cb_config_ui *ui, struct cb_prefs *prefs,
                     xkb_keysym_t sym, const char *utf8,
                     bool ctrl, bool shift, bool alt,
                     char *copy_out, size_t copy_cap) {
    (void)alt;
    xkb_keysym_t lower = xkb_keysym_to_lower(sym);

    /* Inline row editing mode */
    if (ui->editing) {
        if (sym == XKB_KEY_Escape) { ui->editing = false; ui->message[0] = 0; return 0; }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) return commit_edit(ui, prefs);
        if (ctrl && lower == XKB_KEY_a) { ui->edit_select_all = true; return 0; }
        if (ctrl && (lower == XKB_KEY_c || lower == XKB_KEY_x)) {
            if (copy_out && copy_cap) snprintf(copy_out, copy_cap, "%s", ui->edit_buf);
            if (lower == XKB_KEY_x) { ui->edit_buf[0] = 0; ui->edit_cursor = 0; ui->edit_select_all = false; }
            return 4;
        }
        if (ctrl && lower == XKB_KEY_v) return 5;
        if (text_edit_nav(ui->edit_buf, &ui->edit_cursor, &ui->edit_select_all, sym)) return 0;
        if (!ctrl && !alt && utf8 && *utf8) text_insert(ui->edit_buf, sizeof ui->edit_buf, &ui->edit_cursor, &ui->edit_select_all, utf8);
        return 0;
    }

    /* "+ New Preference" creator mode */
    if (ui->adding) {
        if (sym == XKB_KEY_Escape) { ui->adding = false; ui->message[0] = 0; return 0; }
        if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
            ui->add_field = (ui->add_field + ((shift || sym == XKB_KEY_ISO_Left_Tab) ? 2 : 1)) % 3;
            ui->add_cursor = ui->add_field == 0 ? strlen(ui->add_key) : strlen(ui->add_val);
            return 0;
        }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (ui->add_field < 2) {
                ui->add_field++;
                ui->add_cursor = ui->add_field == 2 ? strlen(ui->add_val) : 0;
                return 0;
            }
            return commit_add(ui, prefs);
        }
        if (ui->add_field == 1) {
            if (sym == XKB_KEY_space || sym == XKB_KEY_Right || sym == XKB_KEY_Down)
                ui->add_type = (enum cb_pref_type)((ui->add_type + 1) % 4);
            else if (sym == XKB_KEY_Left || sym == XKB_KEY_Up)
                ui->add_type = (enum cb_pref_type)((ui->add_type + 3) % 4);
            return 0;
        }
        char *buf = ui->add_field == 0 ? ui->add_key : ui->add_val;
        size_t cap = ui->add_field == 0 ? sizeof ui->add_key : sizeof ui->add_val;
        if (ctrl && lower == XKB_KEY_v) return 5;
        if (text_edit_nav(buf, &ui->add_cursor, NULL, sym)) return 0;
        if (!ctrl && !alt && utf8 && *utf8) text_insert(buf, cap, &ui->add_cursor, NULL, utf8);
        return 0;
    }

    /* Search filter input mode */
    if (ui->filter_focus) {
        if (sym == XKB_KEY_Escape) {
            if (*ui->filter) { ui->filter[0] = 0; ui->filter_cursor = 0; cb_config_ui_refresh(ui, prefs); }
            ui->filter_focus = false;
            return 0;
        }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_Down) {
            ui->filter_focus = false;
            return 0;
        }
        if (ctrl && lower == XKB_KEY_v) return 5;
        if (text_edit_nav(ui->filter, &ui->filter_cursor, NULL, sym)) {
            cb_config_ui_refresh(ui, prefs);
            return 0;
        }
        if (!ctrl && !alt && utf8 && *utf8) {
            if (text_insert(ui->filter, sizeof ui->filter, &ui->filter_cursor, NULL, utf8))
                cb_config_ui_refresh(ui, prefs);
        }
        return 0;
    }

    /* Table navigation mode */
    if (sym == XKB_KEY_slash || (ctrl && lower == XKB_KEY_f)) {
        ui->filter_focus = true;
        ui->filter_cursor = strlen(ui->filter);
        return 0;
    }
    if (!ctrl && !alt && lower == XKB_KEY_n) {
        ui->adding = true;
        ui->add_field = 0;
        ui->add_type = CB_PREF_STRING;
        ui->add_key[0] = 0;
        ui->add_val[0] = 0;
        ui->add_cursor = 0;
        ui->message[0] = 0;
        return 0;
    }
    if (!ctrl && !alt && lower == XKB_KEY_m) {
        ui->modified_only = !ui->modified_only;
        cb_config_ui_refresh(ui, prefs);
        return 0;
    }
    if (!ctrl && !alt && lower == XKB_KEY_r && ui->count && ui->selected < ui->count) {
        const struct cb_pref *p = cb_prefs_at(prefs, ui->indices[ui->selected]);
        if (p && (p->modified || p->custom)) {
            char key[CB_PREF_KEY_MAX];
            bool was_custom = p->custom;
            snprintf(key, sizeof key, "%s", p->key);
            if (!cb_prefs_reset(prefs, key)) {
                char msg[256];
                snprintf(msg, sizeof msg, "%s %s", was_custom ? "Deleted" : "Reset", key);
                set_msg(ui, msg, false);
                cb_config_ui_refresh(ui, prefs);
                return 1;
            }
        }
        return 0;
    }
    if (sym == XKB_KEY_Down) {
        if (ui->count && ui->selected + 1 < ui->count) { ui->selected++; ui->follow_selection = true; }
        return 0;
    }
    if (sym == XKB_KEY_Up) {
        if (ui->selected > 0) { ui->selected--; ui->follow_selection = true; }
        return 0;
    }
    if (sym == XKB_KEY_Page_Down) {
        if (ui->count) { ui->selected = ui->selected + 10 < ui->count ? ui->selected + 10 : ui->count - 1; ui->follow_selection = true; }
        return 0;
    }
    if (sym == XKB_KEY_Page_Up) {
        ui->selected = ui->selected > 10 ? ui->selected - 10 : 0;
        ui->follow_selection = true;
        return 0;
    }
    if (sym == XKB_KEY_Home) { ui->selected = 0; ui->scroll = 0; ui->follow_selection = true; return 0; }
    if (sym == XKB_KEY_End && ui->count) { ui->selected = ui->count - 1; ui->follow_selection = true; return 0; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) {
        return activate_selected(ui, prefs);
    }
    if (ctrl && lower == XKB_KEY_c && ui->count && ui->selected < ui->count) {
        const struct cb_pref *p = cb_prefs_at(prefs, ui->indices[ui->selected]);
        if (p && copy_out && copy_cap) {
            char val[1024];
            cb_prefs_format_value(p, val, sizeof val);
            snprintf(copy_out, copy_cap, "%s = %s", p->key, val);
            set_msg(ui, "Copied preference to clipboard", false);
            return 4;
        }
    }
    return 0;
}

int cb_config_ui_click(struct cb_config_ui *ui, struct cb_prefs *prefs,
                       double rx, double ry, double w, double h, double scale) {
    double s = scale;
    /* Header action buttons */
    if (ry >= 8 * s && ry <= 44 * s) {
        double bw = 90 * s, gap = 8 * s;
        double bx4 = w - 18 * s - bw;
        double bx3 = bx4 - gap - bw;
        double bx2 = bx3 - gap - (bw + 18 * s);
        double bx1 = bx2 - gap - (bw + 6 * s);
        if (rx >= bx1 && rx <= bx1 + bw + 6 * s) {
            ui->adding = !ui->adding;
            ui->editing = false;
            ui->filter_focus = false;
            ui->add_field = 0;
            ui->add_cursor = strlen(ui->add_key);
            ui->message[0] = 0;
            return 0;
        }
        if (rx >= bx2 && rx <= bx2 + bw + 18 * s) {
            ui->modified_only = !ui->modified_only;
            cb_config_ui_refresh(ui, prefs);
            return 0;
        }
        if (rx >= bx3 && rx <= bx3 + bw) {
            ui->editing = false;
            ui->adding = false;
            set_msg(ui, "Reloaded preferences from disk", false);
            return 2;
        }
        if (rx >= bx4 && rx <= bx4 + bw) {
            ui->editing = false;
            ui->adding = false;
            set_msg(ui, "All preferences reset to defaults", false);
            return 3;
        }
    }

    /* Filter input */
    if (ry >= 54 * s && ry <= 88 * s) {
        ui->filter_focus = true;
        ui->editing = false;
        ui->adding = false;
        ui->filter_cursor = strlen(ui->filter);
        return 0;
    }

    /* Category pills */
    if (ry >= 88 * s && ry <= 112 * s) {
        double cx = 20 * s;
        for (size_t i = 0; i < CATEGORY_COUNT; i++) {
            double cw = (strlen(CATEGORIES[i]) * 7.2 + 18) * s;
            if (rx >= cx && rx <= cx + cw) {
                snprintf(ui->category, sizeof ui->category, "%s", CATEGORIES[i]);
                ui->filter_focus = false;
                ui->selected = 0;
                ui->scroll = 0;
                cb_config_ui_refresh(ui, prefs);
                return 0;
            }
            cx += cw + 6 * s;
        }
    }

    /* "+ New Preference" bar */
    if (ui->adding && ry >= 114 * s && ry < 166 * s) {
        double aw = fmax(200, w - 40 * s);
        double kx = 28 * s, kw = aw * 0.36;
        double tx = kx + kw + 8 * s, tw = 74 * s;
        double vx = tx + tw + 8 * s, vw = fmax(80, aw - kw - tw - 170 * s);
        double addx = vx + vw + 8 * s, addw = 64 * s;
        double canx = addx + addw + 6 * s, canw = 64 * s;
        ui->filter_focus = false;
        if (rx >= kx && rx <= kx + kw) { ui->add_field = 0; ui->add_cursor = strlen(ui->add_key); return 0; }
        if (rx >= tx && rx <= tx + tw) { ui->add_field = 1; ui->add_type = (enum cb_pref_type)((ui->add_type + 1) % 4); return 0; }
        if (rx >= vx && rx <= vx + vw) { ui->add_field = 2; ui->add_cursor = strlen(ui->add_val); return 0; }
        if (rx >= addx && rx <= addx + addw) return commit_add(ui, prefs);
        if (rx >= canx && rx <= canx + canw) { ui->adding = false; ui->message[0] = 0; return 0; }
        return 0;
    }

    /* Table rows */
    double rows_y = table_top(ui, s);
    double rh = row_height(s);
    if (ry >= rows_y && ry < h - 26 * s && ui->count > 0) {
        size_t vis_i = (size_t)((ry - rows_y) / rh);
        size_t list_i = ui->scroll + vis_i;
        if (list_i < ui->count) {
            ui->filter_focus = false;
            bool was_sel = (ui->selected == list_i);
            if (!was_sel && ui->editing) ui->editing = false;
            ui->selected = list_i;
            ensure_visible(ui, h, s);

            double col_key_w = fmax(160, (w - 40 * s) * 0.42);
            double col_type_w = 56 * s;
            double col_act_w = 128 * s;
            double col_val_x = 20 * s + col_key_w + 8 * s + col_type_w + 8 * s;
            double col_val_w = fmax(90, w - 24 * s - col_act_w - col_val_x);
            double col_act_x = col_val_x + col_val_w + 8 * s;
            double abw = 56 * s;

            const struct cb_pref *p = cb_prefs_at(prefs, ui->indices[list_i]);
            if (!p) return 0;

            /* Action 1: Toggle / Edit / Save */
            if (rx >= col_act_x && rx <= col_act_x + abw) {
                if (ui->editing && was_sel) return commit_edit(ui, prefs);
                return activate_selected(ui, prefs);
            }
            /* Action 2: Reset / Delete */
            if ((p->modified || p->custom) && rx >= col_act_x + abw + 6 * s && rx <= col_act_x + abw * 2 + 6 * s) {
                char key[CB_PREF_KEY_MAX];
                bool was_custom = p->custom;
                snprintf(key, sizeof key, "%s", p->key);
                ui->editing = false;
                if (!cb_prefs_reset(prefs, key)) {
                    char msg[256];
                    snprintf(msg, sizeof msg, "%s %s", was_custom ? "Deleted" : "Reset", key);
                    set_msg(ui, msg, false);
                    cb_config_ui_refresh(ui, prefs);
                    return 1;
                }
                return 0;
            }
            /* Clicking on the value column toggles bool or starts editing */
            if (rx >= col_val_x && rx < col_act_x) {
                if (ui->editing && was_sel) return 0;
                return activate_selected(ui, prefs);
            }
        }
    }
    return 0;
}

void cb_config_ui_scroll(struct cb_config_ui *ui, double amount, double h, double scale) {
    size_t vis = visible_rows(ui, h, scale);
    if (ui->count <= vis) { ui->scroll = 0; return; }
    size_t max_scroll = ui->count - vis;
    int delta = amount > 0 ? 3 : -3;
    if (delta < 0 && ui->scroll < (size_t)(-delta)) ui->scroll = 0;
    else ui->scroll += (size_t)delta;
    if (ui->scroll > max_scroll) ui->scroll = max_scroll;
}

void cb_config_ui_paste(struct cb_config_ui *ui, const struct cb_prefs *prefs, const char *text) {
    if (!text || !*text) return;
    if (ui->editing) {
        text_insert(ui->edit_buf, sizeof ui->edit_buf, &ui->edit_cursor, &ui->edit_select_all, text);
    } else if (ui->adding) {
        if (ui->add_field == 0) text_insert(ui->add_key, sizeof ui->add_key, &ui->add_cursor, NULL, text);
        else if (ui->add_field == 2) text_insert(ui->add_val, sizeof ui->add_val, &ui->add_cursor, NULL, text);
    } else if (ui->filter_focus) {
        if (text_insert(ui->filter, sizeof ui->filter, &ui->filter_cursor, NULL, text))
            cb_config_ui_refresh(ui, prefs);
    }
}
