#ifndef CB_CONFIG_UI_H
#define CB_CONFIG_UI_H

#include "prefs.h"
#include <cairo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

struct cb_config_ui {
    bool active;
    char filter[256];
    size_t filter_cursor;
    bool filter_focus;
    bool modified_only;
    char category[32];

    size_t indices[CB_PREF_MAX_TOTAL];
    size_t count;
    size_t selected;
    size_t scroll;
    bool follow_selection;

    bool editing;
    char edit_key[CB_PREF_KEY_MAX];
    char edit_buf[CB_PREF_VAL_MAX];
    size_t edit_cursor;
    bool edit_select_all;

    bool adding;
    unsigned add_field; /* 0 = key, 1 = type, 2 = value */
    enum cb_pref_type add_type;
    char add_key[CB_PREF_KEY_MAX];
    char add_val[CB_PREF_VAL_MAX];
    size_t add_cursor;

    char message[256];
    bool message_error;
};

void cb_config_ui_open(struct cb_config_ui *ui, const struct cb_prefs *prefs);
void cb_config_ui_close(struct cb_config_ui *ui);
void cb_config_ui_refresh(struct cb_config_ui *ui, const struct cb_prefs *prefs);

void cb_config_ui_draw(struct cb_config_ui *ui, const struct cb_prefs *prefs,
                       cairo_t *c, double x, double y, double w, double h,
                       double scale, bool dark, bool strong_contrast);

/* Returns: 0 = no pref change, 1 = prefs changed, 2 = reload from disk requested,
 * 3 = reset all requested, 4 = copy active field text, 5 = paste requested. */
int cb_config_ui_key(struct cb_config_ui *ui, struct cb_prefs *prefs,
                     xkb_keysym_t sym, const char *utf8,
                     bool ctrl, bool shift, bool alt,
                     char *copy_out, size_t copy_cap);

/* Returns: 0 = no change, 1 = prefs changed, 2 = reload requested, 3 = reset all requested. */
int cb_config_ui_click(struct cb_config_ui *ui, struct cb_prefs *prefs,
                       double rx, double ry, double w, double h, double scale);

void cb_config_ui_scroll(struct cb_config_ui *ui, double amount, double h, double scale);
void cb_config_ui_paste(struct cb_config_ui *ui, const struct cb_prefs *prefs, const char *text);

#endif
