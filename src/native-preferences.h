/* Shared, typed dconf overrides. Legacy files remain the inheritance layer. */
#ifndef WC_NATIVE_PREFERENCES_H
#define WC_NATIVE_PREFERENCES_H
#include <fcntl.h>
#include <gio/gio.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef WHITECUBE_VERSION
#define WHITECUBE_VERSION "dev"
#endif
#define WC_PREF_SCHEMA "org.whitecube.desktop"
static GSettings *wc_prefs;
static GSettingsSchema *wc_schema;
static char **wc_pref_keys;

struct wc_dconf_stamp {
    bool exists;
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtim;
    unsigned char flag;
};

static inline bool wc_dconf_stamp_read(const char *path, bool read_flag, struct wc_dconf_stamp *out) {
    struct stat st;
    memset(out, 0, sizeof(*out));
    if (stat(path, &st) != 0) return false;
    out->exists = true;
    out->dev = st.st_dev;
    out->ino = st.st_ino;
    out->size = st.st_size;
    out->mtim = st.st_mtim;
    if (read_flag && S_ISREG(st.st_mode)) {
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0) {
            unsigned char b = 0;
            if (read(fd, &b, 1) == 1) out->flag = b;
            close(fd);
        }
    }
    return true;
}

static inline bool wc_dconf_stamp_eq(const struct wc_dconf_stamp *a, const struct wc_dconf_stamp *b) {
    if (a->exists != b->exists) return false;
    if (!a->exists) return true;
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
           a->mtim.tv_sec == b->mtim.tv_sec && a->mtim.tv_nsec == b->mtim.tv_nsec &&
           a->flag == b->flag;
}

static inline gboolean wc_prefs_dconf_paths(char *cfg_buf, size_t cfg_cap, char *shm_buf, size_t shm_cap) {
    const char *backend = getenv("GSETTINGS_BACKEND");
    if (backend && *backend && strcmp(backend, "dconf") != 0) return FALSE;
    const char *profile = getenv("DCONF_PROFILE");
    if (profile && *profile) return FALSE;
    const char *cfg_dir = g_get_user_config_dir();
    const char *run_dir = g_get_user_runtime_dir();
    if (!cfg_dir || cfg_dir[0] != '/' || !run_dir || run_dir[0] != '/') return FALSE;
    int nc = snprintf(cfg_buf, cfg_cap, "%s/dconf/user", cfg_dir);
    int ns = snprintf(shm_buf, shm_cap, "%s/dconf/user", run_dir);
    return nc > 0 && (size_t)nc < cfg_cap && ns > 0 && (size_t)ns < shm_cap;
}

static inline gboolean wc_prefs_init(void) {
    if (wc_prefs) return TRUE;
    char exe[4096]; ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe)-1);
    if (n < 0) return FALSE;
    exe[n] = 0;
    char *directory = g_path_get_dirname(exe);
    char *paths[] = {
        g_strdup(g_getenv("GSETTINGS_SCHEMA_DIR")),
        g_build_filename(directory, "schemas", NULL),
        g_build_filename(directory, "..", "share", "whitecube", "schemas", NULL),
        g_build_filename(g_get_user_data_dir(), "whitecube", "schemas", NULL)
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(paths); i++) {
        if (!wc_schema && paths[i]) {
            GSettingsSchemaSource *source = g_settings_schema_source_new_from_directory(paths[i], NULL, FALSE, NULL);
            if (source) {
                wc_schema = g_settings_schema_source_lookup(source, WC_PREF_SCHEMA, FALSE);
                g_settings_schema_source_unref(source);
            }
        }
        g_free(paths[i]);
    }
    g_free(directory);
    if (!wc_schema) {
        GSettingsSchemaSource *source = g_settings_schema_source_get_default();
        if (source) wc_schema = g_settings_schema_source_lookup(source, WC_PREF_SCHEMA, TRUE);
    }
    if (!wc_schema) return FALSE;
    wc_prefs = g_settings_new_full(wc_schema, NULL, NULL);
    wc_pref_keys = g_settings_schema_list_keys(wc_schema);
    return TRUE;
}
static inline void wc_pref_name(const char *config, char *key, size_t cap) {
    g_strlcpy(key, config, cap);
    for (char *p = key; *p; p++) if (*p == '_') *p = '-';
}
static inline gboolean wc_pref_known(const char *config) {
    char key[64]; wc_pref_name(config, key, sizeof(key));
    return wc_prefs_init() && g_settings_schema_has_key(wc_schema, key);
}
static inline char *wc_pref_text(GVariant *value) {
    if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) return g_variant_dup_string(value, NULL);
    if (g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) return g_strdup(g_variant_get_boolean(value) ? "1" : "0");
    return g_variant_print(value, FALSE);
}
/* Internal helper for an already-known hyphenated schema key. */
static inline char *wc_pref_override_key(const char *key) {
    GVariant *value = g_settings_get_user_value(wc_prefs, key);
    if (!value) return NULL;
    GSettingsSchemaKey *schema_key = g_settings_schema_get_key(wc_schema, key);
    char *text = g_settings_schema_key_range_check(schema_key, value) ? wc_pref_text(value) : NULL;
    g_settings_schema_key_unref(schema_key); g_variant_unref(value);
    if (text) {
        size_t limit = (!strcmp(key, "terminal") || !strcmp(key, "launcher") || !strcmp(key, "chat-app-id") || !strcmp(key, "scripts-app-id")) ? 127 :
            (!strcmp(key, "xkb-model") || !strcmp(key, "xkb-layout") || !strcmp(key, "xkb-variant")) ? 63 : 255;
        gboolean valid = strlen(text) <= limit && g_utf8_validate(text, -1, NULL);
        for (const unsigned char *p = (const unsigned char *)text; *p; p++) if (*p < 32 || *p == 127) valid = FALSE;
        if (!strcmp(key, "bg") || !strcmp(key, "grid") || !strcmp(key, "tabbar") || !strcmp(key, "border") || !strcmp(key, "unfocused"))
            valid &= strlen(text) == 6 && strspn(text, "0123456789abcdefABCDEF") == 6;
        if (!strcmp(key, "terminal") || !strcmp(key, "launcher") || g_str_has_suffix(key, "-cmd"))
            valid &= strspn(text, " ") != strlen(text);
        if (g_str_has_prefix(key, "xkb-"))
            valid &= strspn(text, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_,:+.-") == strlen(text);
        if (!valid) { g_free(text); text = NULL; }
    }
    return text;
}
/* Return only explicit overrides: resetting restores the user's original file. */
static inline char *wc_pref_override(const char *config) {
    char key[64]; wc_pref_name(config, key, sizeof(key));
    if (!wc_prefs_init() || !g_settings_schema_has_key(wc_schema, key)) return NULL;
    return wc_pref_override_key(key);
}
/* Pump pending GSettings change notifications on the default main context.
 * The bound matters: the host daemons run poll()-driven event loops, not a GLib
 * main loop, so a self-rescheduling source must never spin this drain forever.
 * A change still in flight is picked up by the next periodic wc_prefs_changed(). */
#define WC_PREF_DRAIN_MAX 8
static inline gboolean wc_prefs_drain(void) {
    gboolean dispatched = FALSE;
    for (int i = 0; i < WC_PREF_DRAIN_MAX && g_main_context_iteration(NULL, FALSE); i++)
        dispatched = TRUE;
    return dispatched;
}

typedef void (*wc_pref_visitor)(const char *, const char *, void *);
static inline void wc_prefs_visit(wc_pref_visitor visitor, void *data) {
    if (!wc_prefs_init()) return;
    wc_prefs_drain();
    for (char **key = wc_pref_keys; *key; key++) {
        char *value = wc_pref_override_key(*key);
        if (value) {
            char config[64]; g_strlcpy(config, *key, sizeof(config));
            for (char *p = config; *p; p++) if (*p == '-') *p = '_';
            visitor(config, value, data);
            g_free(value);
        }
    }
}
static inline gboolean wc_prefs_changed(void) {
    static char *previous;
    static bool have_stat;
    static struct wc_dconf_stamp prev_cfg, prev_shm;
    if (!wc_prefs_init()) return FALSE;
    gboolean dispatched = wc_prefs_drain();
    char cfg_path[512], shm_path[512];
    bool use_stat = wc_prefs_dconf_paths(cfg_path, sizeof(cfg_path), shm_path, sizeof(shm_path));
    struct wc_dconf_stamp pre_cfg, pre_shm;
    if (use_stat) {
        wc_dconf_stamp_read(cfg_path, false, &pre_cfg);
        wc_dconf_stamp_read(shm_path, true, &pre_shm);
        if (previous && !dispatched && have_stat &&
            pre_shm.flag == 0 &&
            wc_dconf_stamp_eq(&pre_cfg, &prev_cfg) &&
            wc_dconf_stamp_eq(&pre_shm, &prev_shm)) {
            return FALSE;
        }
    }
    GString *state = NULL;
    bool stable = false;
    struct wc_dconf_stamp post_cfg, post_shm;
    for (int pass = 0; pass < 2; pass++) {
        if (pass > 0 && use_stat) {
            wc_dconf_stamp_read(cfg_path, false, &pre_cfg);
            wc_dconf_stamp_read(shm_path, true, &pre_shm);
        }
        if (state) g_string_truncate(state, 0);
        else state = g_string_new(NULL);
        for (char **key = wc_pref_keys; *key; key++) {
            char *value = wc_pref_override_key(*key);
            g_string_append_printf(state, "%s=%zu:%s\n", *key, value ? strlen(value) : 0, value ? value : "");
            g_free(value);
        }
        if (!use_stat) break;
        wc_dconf_stamp_read(cfg_path, false, &post_cfg);
        wc_dconf_stamp_read(shm_path, true, &post_shm);
        if (post_shm.flag == 0 &&
            wc_dconf_stamp_eq(&pre_cfg, &post_cfg) &&
            wc_dconf_stamp_eq(&pre_shm, &post_shm)) {
            stable = true;
            break;
        }
    }
    if (use_stat) {
        if (stable) {
            have_stat = true;
            prev_cfg = post_cfg;
            prev_shm = post_shm;
        } else {
            have_stat = false;
        }
    }
    gboolean changed = g_strcmp0(previous, state->str) != 0;
    g_free(previous); previous = g_string_free(state, FALSE);
    return changed;
}
/* Opt-in diagnostics for integration checks; nothing is written in normal use. */
static inline void wc_pref_report(GKeyFile *report, const char *component) {
    const char *directory = g_getenv("WHITECUBE_SETTINGS_REPORT");
    if (directory && *directory) {
        g_key_file_set_integer(report, "runtime", "pid", getpid());
        g_key_file_set_string(report, "runtime", "version", WHITECUBE_VERSION);
        char *path = g_build_filename(directory, component, NULL);
        gsize size; char *data = g_key_file_to_data(report, &size, NULL);
        g_file_set_contents_full(path, data, size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
        g_free(path); g_free(data);
    }
    g_key_file_unref(report);
}
#endif
