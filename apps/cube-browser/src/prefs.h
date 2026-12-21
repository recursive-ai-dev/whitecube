#ifndef CB_PREFS_H
#define CB_PREFS_H

#include "storage.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CB_PREF_KEY_MAX 128
#define CB_PREF_VAL_MAX 4096
#define CB_PREF_MAX_CUSTOM 256
#define CB_PREF_MAX_TOTAL 384

enum cb_pref_type {
    CB_PREF_BOOL = 0,
    CB_PREF_INT,
    CB_PREF_FLOAT,
    CB_PREF_STRING
};

struct cb_pref {
    char key[CB_PREF_KEY_MAX];
    char legacy_key[64];
    enum cb_pref_type type;
    bool modified;
    bool custom;
    bool b;
    int64_t i;
    double f;
    char s[CB_PREF_VAL_MAX];
    bool def_b;
    int64_t def_i;
    double def_f;
    char def_s[256];
    int64_t min_i, max_i;
    double min_f, max_f;
    const char *category;
    const char *description;
    const char *enum_values; /* Pipe-separated allowed values, or NULL. */
};

struct cb_prefs {
    struct cb_pref items[CB_PREF_MAX_TOTAL];
    size_t count;
    size_t builtin_count;
};

void cb_prefs_defaults(struct cb_prefs *prefs);
size_t cb_prefs_count(const struct cb_prefs *prefs);
const struct cb_pref *cb_prefs_at(const struct cb_prefs *prefs, size_t index);
const struct cb_pref *cb_prefs_find(const struct cb_prefs *prefs, const char *key);
bool cb_prefs_key_valid(const char *key);

bool cb_prefs_get_bool(const struct cb_prefs *prefs, const char *key, bool fallback);
int64_t cb_prefs_get_int(const struct cb_prefs *prefs, const char *key, int64_t fallback);
double cb_prefs_get_float(const struct cb_prefs *prefs, const char *key, double fallback);
const char *cb_prefs_get_string(const struct cb_prefs *prefs, const char *key, const char *fallback);

int cb_prefs_format_value(const struct cb_pref *pref, char *out, size_t capacity);
int cb_prefs_format_default(const struct cb_pref *pref, char *out, size_t capacity);
const char *cb_prefs_type_name(enum cb_pref_type type);

int cb_prefs_set_from_string(struct cb_prefs *prefs, const char *key, const char *value,
                             char *error, size_t error_size);
int cb_prefs_add_custom(struct cb_prefs *prefs, const char *key, enum cb_pref_type type,
                        const char *value, char *error, size_t error_size);
int cb_prefs_toggle(struct cb_prefs *prefs, const char *key, char *error, size_t error_size);
int cb_prefs_reset(struct cb_prefs *prefs, const char *key);
void cb_prefs_reset_all(struct cb_prefs *prefs);

/* Sync with legacy struct cb_config. */
void cb_prefs_sync_to_config(const struct cb_prefs *prefs, struct cb_config *config);
void cb_prefs_sync_from_config(struct cb_prefs *prefs, const struct cb_config *config);

/* Private owner-only persistence in $XDG_CONFIG_HOME/cube-browser/config. */
int cb_prefs_load(struct cb_prefs *prefs, char *error, size_t error_size);
int cb_prefs_save(const struct cb_prefs *prefs, char *error, size_t error_size);

/* Caller frees returned HTML document for headless --dump/--render about:config. */
char *cb_prefs_html(const struct cb_prefs *prefs, const char *filter, bool modified_only);

#endif
