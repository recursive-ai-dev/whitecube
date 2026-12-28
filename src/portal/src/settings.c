/* SPDX-License-Identifier: MIT
 *
 * settings.c - org.freedesktop.portal.Settings (version 2).
 *
 * Implements Read (v1), ReadOne (v2), ReadAll, and live sync against Whitecube
 * preferences (~/.config/whitecube/config, ~/.local/state/whitecube/accessibility.json).
 */
#include "whitecube_portal.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NS_APPEARANCE "org.freedesktop.appearance"

typedef enum {
    KEY_COLOR_SCHEME = 0,
    KEY_ACCENT_COLOR,
    KEY_CONTRAST,
    KEY_UNKNOWN
} setting_key;

static setting_key key_lookup(const char *ns, const char *key)
{
    if (!ns || !key || strcmp(ns, NS_APPEARANCE) != 0)
        return KEY_UNKNOWN;
    if (!strcmp(key, "color-scheme"))
        return KEY_COLOR_SCHEME;
    if (!strcmp(key, "accent-color"))
        return KEY_ACCENT_COLOR;
    if (!strcmp(key, "contrast"))
        return KEY_CONTRAST;
    return KEY_UNKNOWN;
}

static bool read_safe_file(const char *path, char *buf, size_t cap, bool allow_root)
{
    int fd;
    struct stat st;
    ssize_t n, total = 0;

    if (!path || !*path)
        return false;
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        (st.st_uid != getuid() && !(allow_root && st.st_uid == 0)) ||
        st.st_size < 0 || (size_t)st.st_size >= cap) {
        close(fd);
        return false;
    }
    while (total < (ssize_t)cap - 1) {
        n = read(fd, buf + total, cap - 1 - (size_t)total);
        if (n <= 0)
            break;
        total += n;
    }
    close(fd);
    buf[total] = 0;
    return total > 0;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex6(const char *s, unsigned *r, unsigned *g, unsigned *b)
{
    int v[6];
    size_t i;

    if (!s)
        return false;
    if (*s == '#')
        s++;
    for (i = 0; i < 6; i++) {
        v[i] = hex_val(s[i]);
        if (v[i] < 0)
            return false;
    }
    *r = (unsigned)((v[0] << 4) | v[1]);
    *g = (unsigned)((v[2] << 4) | v[3]);
    *b = (unsigned)((v[4] << 4) | v[5]);
    return true;
}

struct portal_stat_stamp {
    bool exists;
    char path[PATH_MAX];
    dev_t dev; ino_t ino; off_t size;
    struct timespec mtim;
};

struct portal_file_cache {
    bool valid;
    struct portal_stat_stamp a;
    struct portal_stat_stamp b;
    uint32_t value;
};

static bool stamp_same(const struct portal_stat_stamp *x,
                       const struct portal_stat_stamp *y)
{
    if (x->exists != y->exists) return false;
    if (!x->exists) return true;
    return !strcmp(x->path, y->path) &&
           x->dev == y->dev && x->ino == y->ino && x->size == y->size &&
           x->mtim.tv_sec == y->mtim.tv_sec &&
           x->mtim.tv_nsec == y->mtim.tv_nsec;
}

static void stamp_from_stat(struct portal_stat_stamp *out, const char *path,
                            bool exists, const struct stat *st)
{
    out->exists = exists;
    snprintf(out->path, sizeof out->path, "%s", path ? path : "");
    if (exists && st) {
        out->dev = st->st_dev; out->ino = st->st_ino;
        out->size = st->st_size; out->mtim = st->st_mtim;
    } else {
        out->dev = 0; out->ino = 0; out->size = 0;
        out->mtim.tv_sec = 0; out->mtim.tv_nsec = 0;
    }
}

static bool resolve_user_config_path(wc_portal *p, char *out, size_t cap, struct stat *st_out)
{
    const char *xdg_cfg = getenv("XDG_CONFIG_HOME");
    if (xdg_cfg && wc_is_absolute_path(xdg_cfg) &&
        wc_fmt(out, cap, "%s/whitecube/config", xdg_cfg) && stat(out, st_out) == 0) {
        return true;
    }
    if (p->home[0] && wc_fmt(out, cap, "%s/.config/whitecube/config", p->home) && stat(out, st_out) == 0) {
        return true;
    }
    out[0] = 0;
    return false;
}

static void parse_color_config_file(const char *path, bool allow_root, uint32_t *result)
{
    char buf[16384];
    char *line, *save = NULL;
    bool has_explicit = false;
    uint32_t explicit_val = 0;
    bool has_bg = false;
    uint32_t bg_val = 0;

    if (!read_safe_file(path, buf, sizeof buf, allow_root))
        return;
    for (line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        char *eq, *k, *v, *end;
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        k = line;
        v = eq + 1;
        end = eq;
        while (end > k && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        while (*v == ' ' || *v == '\t') v++;
        end = v + strlen(v);
        while (end > v && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!strcmp(k, "color_scheme")) {
            if (!strcmp(v, "dark") || !strcmp(v, "1")) { explicit_val = 1; has_explicit = true; }
            else if (!strcmp(v, "light") || !strcmp(v, "2")) { explicit_val = 2; has_explicit = true; }
            else if (!strcmp(v, "none") || !strcmp(v, "0")) { explicit_val = 0; has_explicit = true; }
        } else if (!strcmp(k, "bg")) {
            unsigned r, g, b;
            if (parse_hex6(v, &r, &g, &b)) {
                double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                bg_val = (lum >= 128.0) ? 2u : 1u;
                has_bg = true;
            }
        }
    }
    if (has_explicit) *result = explicit_val;
    else if (has_bg) *result = bg_val;
}

static uint32_t detect_color_scheme(wc_portal *p, uint32_t fallback)
{
    static struct portal_file_cache cache;
    char user_path[PATH_MAX];
    struct stat sys_st, user_st;
    bool sys_exists = (stat("/etc/whitecube/config", &sys_st) == 0);
    bool user_exists = resolve_user_config_path(p, user_path, sizeof user_path, &user_st);
    struct portal_stat_stamp sa, sb;
    stamp_from_stat(&sa, "/etc/whitecube/config", sys_exists, &sys_st);
    stamp_from_stat(&sb, user_path, user_exists, &user_st);

    if (cache.valid && stamp_same(&cache.a, &sa) && stamp_same(&cache.b, &sb))
        return cache.value;

    uint32_t result = fallback;
    if (sys_exists)
        parse_color_config_file("/etc/whitecube/config", true, &result);
    if (user_exists)
        parse_color_config_file(user_path, false, &result);

    cache.valid = true;
    cache.a = sa;
    cache.b = sb;
    cache.value = result;
    return result;
}

static bool resolve_acc_path(wc_portal *p, char *out, size_t cap, struct stat *st_out)
{
    const char *xdg_state = getenv("XDG_STATE_HOME");
    if (xdg_state && wc_is_absolute_path(xdg_state) &&
        wc_fmt(out, cap, "%s/whitecube/accessibility.json", xdg_state) && stat(out, st_out) == 0)
        return true;
    if (p->home[0] && wc_fmt(out, cap, "%s/.local/state/whitecube/accessibility.json", p->home) && stat(out, st_out) == 0)
        return true;
    out[0] = 0;
    return false;
}

static uint32_t detect_contrast(wc_portal *p, uint32_t fallback)
{
    static struct portal_file_cache cache;
    char path[PATH_MAX];
    struct stat st;
    bool exists = resolve_acc_path(p, path, sizeof path, &st);
    struct portal_stat_stamp sa;
    stamp_from_stat(&sa, path, exists, &st);
    if (cache.valid && stamp_same(&cache.a, &sa))
        return cache.value;

    char buf[16384];
    uint32_t result = fallback;
    if (exists && read_safe_file(path, buf, sizeof buf, false)) {
        const char *q = strstr(buf, "\"contrast\"");
        bool matched = false;
        if (q) {
            q += 10;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
                if (!strncmp(q, "\"strong\"", 8)) { result = 1; matched = true; }
                else if (!strncmp(q, "\"normal\"", 8)) { result = 0; matched = true; }
            }
        }
        if (!matched) {
            const char *h = strstr(buf, "\"high_contrast\"");
            if (h) {
                h += 15;
                while (*h == ' ' || *h == '\t' || *h == '\r' || *h == '\n') h++;
                if (*h == ':') {
                    h++;
                    while (*h == ' ' || *h == '\t' || *h == '\r' || *h == '\n') h++;
                    if (!strncmp(h, "true", 4)) result = 1;
                    else if (!strncmp(h, "false", 5)) result = 0;
                }
            }
        }
    }
    cache.valid = true;
    cache.a = sa;
    cache.value = result;
    return result;
}

static void write_value(wc_portal *p, wc_writer *w, setting_key k)
{
    switch (k) {
    case KEY_COLOR_SCHEME:
        wc_w_variant(w, "u");
        wc_w_u32(w, p->cfg.color_scheme);
        break;
    case KEY_ACCENT_COLOR:
        wc_w_variant(w, "(ddd)");
        wc_w_struct_begin(w);
        wc_w_double(w, p->cfg.accent[0]);
        wc_w_double(w, p->cfg.accent[1]);
        wc_w_double(w, p->cfg.accent[2]);
        break;
    case KEY_CONTRAST:
        wc_w_variant(w, "u");
        wc_w_u32(w, p->cfg.contrast);
        break;
    default:
        break;
    }
}

static void emit_setting_changed(wc_portal *p, const char *key, setting_key k)
{
    wc_writer w;

    if (p->bus.fd < 0 || p->bus.dead)
        return;
    wc_w_init(&w);
    wc_w_string(&w, NS_APPEARANCE);
    wc_w_string(&w, key);
    write_value(p, &w, k);
    if (wc_w_ok(&w))
        wc_bus_signal(&p->bus, WC_PORTAL_PATH, "org.freedesktop.portal.Settings",
                      "SettingChanged", "ssv", &w, NULL);
    wc_w_free(&w);
}

void wc_settings_sync(wc_portal *p, bool emit_signals)
{
    uint32_t old_cs = p->cfg.color_scheme;
    uint32_t old_ct = p->cfg.contrast;

    if (!p->cfg.color_scheme_set)
        p->cfg.color_scheme = detect_color_scheme(p, 1);
    if (!p->cfg.contrast_set)
        p->cfg.contrast = detect_contrast(p, 0);

    if (emit_signals) {
        if (p->cfg.color_scheme != old_cs)
            emit_setting_changed(p, "color-scheme", KEY_COLOR_SCHEME);
        if (p->cfg.contrast != old_ct)
            emit_setting_changed(p, "contrast", KEY_CONTRAST);
    }
}

/* Settings.Read(in s namespace, in s key) -> (out v value)
 * Note: v1 historical quirk returns a variant wrapping the value variant. */
static void settings_read_impl(wc_portal *p, const wc_msg *m, bool double_wrap)
{
    wc_reader r;
    const char *ns, *key;
    setting_key k;
    wc_writer w;

    wc_settings_sync(p, p->running);
    wc_r_init(&r, m->body, m->body_len, m->big_endian);
    ns = wc_r_string(&r);
    key = wc_r_string(&r);
    if (!wc_r_ok(&r) || !ns || !key) {
        wc_bus_error(&p->bus, m, WC_ERR_INVALID_ARGS, "expected (ss)");
        return;
    }
    k = key_lookup(ns, key);
    if (k == KEY_UNKNOWN) {
        wc_bus_error(&p->bus, m, WC_ERR_NOT_FOUND, "no such setting: %s %s",
                     ns, key);
        return;
    }
    wc_w_init(&w);
    if (double_wrap)
        wc_w_variant(&w, "v");
    write_value(p, &w, k);
    if (wc_w_ok(&w))
        wc_bus_reply(&p->bus, m, "v", &w);
    else
        wc_bus_error(&p->bus, m, WC_ERR_FAILED, "marshal failure");
    wc_w_free(&w);
}

static bool ns_matches_appearance(const char *pat)
{
    size_t len;
    if (!pat || !*pat || !strcmp(pat, "*") || !strcmp(pat, NS_APPEARANCE))
        return true;
    len = strlen(pat);
    if (len >= 2 && pat[len - 1] == '*' && pat[len - 2] == '.') {
        size_t plen = len - 2;
        return !strncmp(NS_APPEARANCE, pat, plen) &&
               (NS_APPEARANCE[plen] == '\0' || NS_APPEARANCE[plen] == '.');
    }
    return false;
}

static bool ns_is_glob(const char *pat)
{
    return !pat || !*pat || strchr(pat, '*') != NULL;
}

static void emit_appearance_ns(wc_portal *p, wc_writer *w)
{
    static const setting_key keys[] = { KEY_COLOR_SCHEME, KEY_ACCENT_COLOR,
                                        KEY_CONTRAST };
    static const char *const names[] = { "color-scheme", "accent-color",
                                         "contrast" };
    wc_array_mark inner;
    size_t j;

    wc_w_struct_begin(w);
    wc_w_string(w, NS_APPEARANCE);
    inner = wc_w_array_begin(w, 8);          /* a{sv} */
    for (j = 0; j < sizeof keys / sizeof keys[0]; j++) {
        wc_w_struct_begin(w);
        wc_w_string(w, names[j]);
        write_value(p, w, keys[j]);
    }
    wc_w_array_end(w, inner);
}

/* Settings.ReadAll(in as namespaces) -> (out a{sa{sv}} values) */
static void settings_read_all(wc_portal *p, const wc_msg *m)
{
    wc_reader r;
    wc_array_iter ns_it;
    wc_array_mark dict, inner;
    wc_writer w;
    const char *namespaces[WC_VALUE_MAX_ITEMS];
    size_t n_ns = 0, i;
    bool emitted_appearance = false;

    wc_settings_sync(p, p->running);
    wc_r_init(&r, m->body, m->body_len, m->big_endian);
    ns_it = wc_r_array_begin(&r, 4);
    while (wc_r_array_more(&r, ns_it)) {
        const char *s = wc_r_string(&r);
        if (!s)
            break;
        if (n_ns < WC_VALUE_MAX_ITEMS)
            namespaces[n_ns++] = s;
    }
    wc_r_array_end(&r, ns_it);
    if (!wc_r_ok(&r)) {
        wc_bus_error(&p->bus, m, WC_ERR_INVALID_ARGS, "expected (as)");
        return;
    }

    wc_w_init(&w);
    dict = wc_w_array_begin(&w, 8);          /* a{sa{sv}} */
    if (n_ns == 0) {
        /* Empty list means "everything we know about". */
        emit_appearance_ns(p, &w);
    } else {
        for (i = 0; i < n_ns; i++) {
            if (ns_matches_appearance(namespaces[i])) {
                if (!emitted_appearance) {
                    emit_appearance_ns(p, &w);
                    emitted_appearance = true;
                }
            } else if (!ns_is_glob(namespaces[i])) {
                bool dup = false;
                for (size_t k = 0; k < i; k++) {
                    if (!strcmp(namespaces[k], namespaces[i])) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    wc_w_struct_begin(&w);
                    wc_w_string(&w, namespaces[i]);
                    inner = wc_w_array_begin(&w, 8); /* a{sv} */
                    wc_w_array_end(&w, inner);
                }
            }
        }
    }
    wc_w_array_end(&w, dict);

    if (wc_w_ok(&w))
        wc_bus_reply(&p->bus, m, "a{sa{sv}}", &w);
    else
        wc_bus_error(&p->bus, m, WC_ERR_FAILED, "marshal failure");
    wc_w_free(&w);
}

void wc_settings_handle(wc_portal *p, const wc_msg *m)
{
    const char *member = m->member ? m->member : "";

    if (!strcmp(member, "Read"))
        settings_read_impl(p, m, true);
    else if (!strcmp(member, "ReadOne"))
        settings_read_impl(p, m, false);
    else if (!strcmp(member, "ReadAll"))
        settings_read_all(p, m);
    else
        wc_bus_error(&p->bus, m, WC_ERR_UNKNOWN_METH,
                     "org.freedesktop.portal.Settings has no method '%s' "
                     "(version 2: Read, ReadOne, ReadAll)", member);
}