#define _POSIX_C_SOURCE 200809L
#include "prefs.h"
#include "policy.h"
#include "version.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define CB_PATH_MAX 4096

static int errorf(char *error, size_t size, const char *message)
{
    if (error && size) snprintf(error, size, "%s", message);
    return -1;
}

static bool valid_utf8_clean(const char *text, size_t max_len, bool allow_empty)
{
    if (!text) return false;
    size_t len = strnlen(text, max_len);
    if (len == max_len) return false;
    if (!allow_empty && !len) return false;
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        uint32_t code = *p++;
        if (code < 32 || code == 127) return false;
        if (code < 0x80) continue;
        unsigned count;
        uint32_t minimum;
        if (code >= 0xc2 && code <= 0xdf) { count = 1; minimum = 0x80; code &= 0x1f; }
        else if (code >= 0xe0 && code <= 0xef) { count = 2; minimum = 0x800; code &= 0x0f; }
        else if (code >= 0xf0 && code <= 0xf4) { count = 3; minimum = 0x10000; code &= 0x07; }
        else return false;
        for (unsigned i = 0; i < count; i++) {
            if ((*p & 0xc0) != 0x80) return false;
            code = (code << 6) | (*p++ & 0x3f);
        }
        if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)) return false;
    }
    return true;
}

bool cb_prefs_key_valid(const char *key)
{
    if (!key || !*key) return false;
    size_t len = strnlen(key, CB_PREF_KEY_MAX);
    if (len == 0 || len >= CB_PREF_KEY_MAX) return false;
    if (!isalnum((unsigned char)key[0])) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)key[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

static bool homepage_valid(const char *url)
{
    if (!valid_utf8_clean(url, CB_PREF_VAL_MAX, false)) return false;
    if (!strcmp(url, "cube:home") || !strcmp(url, "cube:start") ||
        !strcmp(url, "cube:history") || !strcmp(url, "cube:bookmarks") ||
        !strcmp(url, "cube:about") || !strcmp(url, "cube:settings") ||
        !strcmp(url, "cube:shortcuts") || !strcmp(url, "cube:config") ||
        !strcmp(url, "about:blank") || !strcmp(url, "about:home") ||
        !strcmp(url, "about:config") || !strcmp(url, "about:about") ||
        !strcmp(url, "about:settings") || !strcmp(url, "about:history") ||
        !strcmp(url, "about:bookmarks") || !strcmp(url, "about:shortcuts"))
        return true;
    if (url[0] == '/' || !strncmp(url, "file:///", 8)) return !strchr(url, '\\');
    struct cb_http_url parsed;
    return !cb_http_parse(url, &parsed);
}

static bool search_valid(const char *url)
{
    if (!valid_utf8_clean(url, 1024, false)) return false;
    struct cb_http_url parsed;
    if (cb_http_parse(url, &parsed)) return false;
    const char *slot = strstr(url, "%s");
    return slot && !strstr(slot + 2, "%s");
}

static bool download_dir_valid(const char *path)
{
    if (!path) return false;
    if (!*path) return true;
    return path[0] == '/' && valid_utf8_clean(path, CB_PREF_VAL_MAX, false);
}

static bool proxy_valid(const char *value)
{
    if (!value || !*value) return true;
    if (!valid_utf8_clean(value, 280, false)) return false;
    const char *colon = strrchr(value, ':');
    if (!colon || colon == value || !colon[1]) return false;
    char *end = NULL;
    unsigned long port = strtoul(colon + 1, &end, 10);
    if (!end || *end || port < 1 || port > 65535) return false;
    for (const char *p = value; p < colon; p++) {
        unsigned char c = (unsigned char)*p;
        if (!isalnum(c) && c != '.' && c != '-') return false;
    }
    return true;
}

static bool ipv4_or_empty(const char *value)
{
    if (!value || !*value) return true;
    struct in_addr addr;
    return inet_pton(AF_INET, value, &addr) == 1;
}

static bool enum_matches(const char *allowed, const char *value)
{
    if (!allowed) return true;
    size_t vlen = strlen(value);
    const char *p = allowed;
    while (*p) {
        const char *bar = strchr(p, '|');
        size_t len = bar ? (size_t)(bar - p) : strlen(p);
        if (len == vlen && !strncmp(p, value, len)) return true;
        if (!bar) break;
        p = bar + 1;
    }
    return false;
}

static void add_bool(struct cb_prefs *p, const char *key, const char *legacy,
                     bool def, const char *cat, const char *desc)
{
    if (p->count >= CB_PREF_MAX_TOTAL) return;
    struct cb_pref *e = &p->items[p->count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->key, sizeof(e->key), "%s", key);
    if (legacy) snprintf(e->legacy_key, sizeof(e->legacy_key), "%s", legacy);
    e->type = CB_PREF_BOOL;
    e->b = e->def_b = def;
    e->category = cat;
    e->description = desc;
}

static void add_int(struct cb_prefs *p, const char *key, const char *legacy,
                    int64_t def, int64_t lo, int64_t hi, const char *cat, const char *desc)
{
    if (p->count >= CB_PREF_MAX_TOTAL) return;
    struct cb_pref *e = &p->items[p->count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->key, sizeof(e->key), "%s", key);
    if (legacy) snprintf(e->legacy_key, sizeof(e->legacy_key), "%s", legacy);
    e->type = CB_PREF_INT;
    e->i = e->def_i = def;
    e->min_i = lo;
    e->max_i = hi;
    e->category = cat;
    e->description = desc;
}

static void add_float(struct cb_prefs *p, const char *key, const char *legacy,
                      double def, double lo, double hi, const char *cat, const char *desc)
{
    if (p->count >= CB_PREF_MAX_TOTAL) return;
    struct cb_pref *e = &p->items[p->count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->key, sizeof(e->key), "%s", key);
    if (legacy) snprintf(e->legacy_key, sizeof(e->legacy_key), "%s", legacy);
    e->type = CB_PREF_FLOAT;
    e->f = e->def_f = def;
    e->min_f = lo;
    e->max_f = hi;
    e->category = cat;
    e->description = desc;
}

static void add_str(struct cb_prefs *p, const char *key, const char *legacy,
                    const char *def, const char *enums, const char *cat, const char *desc)
{
    if (p->count >= CB_PREF_MAX_TOTAL) return;
    struct cb_pref *e = &p->items[p->count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->key, sizeof(e->key), "%s", key);
    if (legacy) snprintf(e->legacy_key, sizeof(e->legacy_key), "%s", legacy);
    e->type = CB_PREF_STRING;
    snprintf(e->s, sizeof(e->s), "%s", def ? def : "");
    snprintf(e->def_s, sizeof(e->def_s), "%s", def ? def : "");
    e->enum_values = enums;
    e->category = cat;
    e->description = desc;
}

void cb_prefs_defaults(struct cb_prefs *p)
{
    memset(p, 0, sizeof(*p));

    /* Browser: startup, search, downloads, tabs, UI */
    add_str(p, "browser.startup.homepage", "homepage", "cube:home", NULL,
            "browser", "Startup and home button URL (HTTP(S), file:///, cube:, or about:).");
    add_bool(p, "browser.startup.restore_session", NULL, false,
             "browser", "Restore open tabs from the previous normal browser session.");
    add_str(p, "browser.search.url", "search_engine", "https://duckduckgo.com/html/?q=%s", NULL,
            "browser", "Search engine URL template with exactly one %s query placeholder.");
    add_bool(p, "browser.search.suggestions", NULL, true,
             "browser", "Show address bar autocomplete suggestions from bookmarks, history, and built-in pages.");
    add_str(p, "browser.downloads.dir", "download_directory", "", NULL,
            "browser", "Absolute download folder path (empty uses XDG_DOWNLOAD_DIR or ~/Downloads).");
    add_int(p, "browser.downloads.max_mb", NULL, 64, 1, 512,
            "browser", "Maximum single download size in MiB.");
    add_bool(p, "browser.downloads.auto_start", NULL, false,
             "browser", "Automatically start downloading files with non-displayable MIME types.");
    add_bool(p, "browser.tabs.in_window", NULL, true,
             "browser", "Open Ctrl+T new tabs inside the current window tab bar instead of a new window.");
    add_int(p, "browser.tabs.max", NULL, 16, 1, 32,
            "browser", "Maximum number of open tabs per browser window.");
    add_bool(p, "browser.tabs.close_window_with_last_tab", NULL, true,
             "browser", "Close the browser window when its last open tab is closed.");
    add_bool(p, "browser.tabs.show_bar", NULL, true,
             "browser", "Show the in-window tab strip in the title bar.");
    add_str(p, "browser.ui.theme", NULL, "light", "light|dark",
            "browser", "Browser chrome color theme (light or dark).");
    add_int(p, "browser.ui.scroll_step", NULL, 48, 8, 400,
            "browser", "Vertical scroll distance in pixels for arrow keys.");
    add_bool(p, "browser.ui.show_bookmarks_bar", NULL, false,
             "browser", "Show the quick-access bookmarks bar below the address bar (Ctrl+Shift+O).");
    add_bool(p, "browser.ui.show_status_bar", NULL, true,
             "browser", "Show the bottom status bar with connection info, zoom, and hovered links.");
    add_int(p, "browser.ui.reader_width_px", NULL, 740, 400, 1600,
            "browser", "Maximum text column width in pixels for Reader Mode (Ctrl+Alt+R).");
    add_bool(p, "browser.ui.hover_url_preview", NULL, true,
             "browser", "Preview hovered link URLs in the status bar.");

    /* Network: HTTP, TLS, proxy, DNS, cache */
    add_str(p, "network.http.useragent", NULL, "", NULL,
            "network", "Custom HTTP User-Agent and navigator.userAgent (empty uses cube-browser/" CB_VERSION_SERIES ").");
    add_str(p, "network.http.accept_language", NULL, "en-US,en;q=0.9", NULL,
            "network", "HTTP Accept-Language header and navigator.language preference.");
    add_bool(p, "network.http.accept_encoding_gzip", NULL, true,
             "network", "Advertise gzip/deflate HTTP compression and decompress responses.");
    add_int(p, "network.http.max_redirects", NULL, 10, 0, 20,
            "network", "Maximum number of HTTP redirects to follow per navigation.");
    add_int(p, "network.http.timeout_ms", NULL, 20000, 1000, 120000,
            "network", "Per-request network connect/read timeout in milliseconds.");
    add_str(p, "network.http.referer_policy", NULL, "no-referrer",
            "no-referrer|origin|same-origin|strict-origin-when-cross-origin",
            "network", "HTTP Referer header policy for page navigations and subresources.");
    add_bool(p, "network.http.send_dnt", NULL, false,
             "network", "Send the DNT: 1 (Do Not Track) HTTP request header.");
    add_bool(p, "network.http.send_gpc", NULL, false,
             "network", "Send the Sec-GPC: 1 (Global Privacy Control) HTTP request header.");
    add_str(p, "network.tls.min_version", NULL, "1.2", "1.2|1.3",
            "network", "Minimum TLS version for HTTPS connections (1.2 for compatibility or 1.3 strict).");
    add_str(p, "network.proxy.http", NULL, "", NULL,
            "network", "Optional HTTP/HTTPS CONNECT proxy as host:port (empty disables proxy).");
    add_str(p, "network.dns.nameserver", NULL, "", NULL,
            "network", "Optional custom IPv4 DNS nameserver (empty uses system resolv.conf).");
    add_bool(p, "network.cache.enabled", "cache", true,
             "network", "Store validated HTTP responses in the in-memory cache.");
    add_int(p, "network.cache.max_mb", NULL, 16, 1, 256,
            "network", "Maximum in-memory HTTP cache size in MiB.");

    /* JavaScript */
    add_bool(p, "javascript.enabled", "javascript", true,
             "javascript", "Execute page JavaScript by default (per-site exceptions override).");
    add_bool(p, "javascript.allow_eval", NULL, true,
             "javascript", "Allow eval() and Function() when not blocked by page CSP.");
    add_int(p, "javascript.memory_limit_mb", NULL, 32, 4, 256,
            "javascript", "Maximum JavaScript heap size per document in MiB.");
    add_int(p, "javascript.turn_timeout_ms", NULL, 100, 20, 5000,
            "javascript", "Maximum wall-clock time in milliseconds per JavaScript turn.");
    add_int(p, "javascript.total_budget_ms", NULL, 2000, 200, 60000,
            "javascript", "Cumulative JavaScript execution time budget per document in milliseconds.");
    add_bool(p, "javascript.inline_handlers", NULL, true,
             "javascript", "Evaluate HTML inline event handler attributes (onclick, onchange, etc.) when CSP permits.");
    add_bool(p, "javascript.dynamic_scripts", NULL, false,
             "javascript", "Execute <script> elements dynamically appended to the DOM by page scripts.");
    add_bool(p, "javascript.allow_navigation", NULL, false,
             "javascript", "Allow location.assign(), location.replace(), and location.reload() from page scripts.");
    add_bool(p, "javascript.cookies.enabled", NULL, true,
             "javascript", "Expose non-HttpOnly cookies through document.cookie.");

    /* Content & Resources */
    add_bool(p, "content.images.enabled", "images", true,
             "content", "Load external images and decode inline/direct images.");
    add_bool(p, "content.images.gif_enabled", NULL, true,
             "content", "Decode static and first-frame GIF images.");
    add_bool(p, "content.images.inline_svg", NULL, true,
             "content", "Rasterize inline <svg> elements embedded in HTML documents.");
    add_int(p, "content.max_resources", NULL, 32, 1, 256,
            "content", "Maximum external CSS, image, and script resource URLs per document.");
    add_int(p, "content.resource_timeout_s", NULL, 20, 2, 120,
            "content", "Deadline in seconds for loading a batch of page subresources.");
    add_int(p, "content.max_document_mb", NULL, 2, 1, 16,
            "content", "Maximum document/resource transfer size in MiB.");

    /* Layout & Typography */
    add_float(p, "layout.default_zoom", "zoom", 1.0, 0.5, 3.0,
              "layout", "Default page zoom ratio (0.5 to 3.0; 1.0 = 100%).");
    add_int(p, "layout.default_font_size", NULL, 16, 8, 48,
            "layout", "Default root body font size in CSS pixels.");
    add_int(p, "layout.min_font_size", NULL, 6, 1, 32,
            "layout", "Minimum rendered font size in CSS pixels.");
    add_str(p, "layout.font.sans", NULL, "sans-serif", NULL,
            "layout", "Default sans-serif font family name.");
    add_str(p, "layout.font.serif", NULL, "serif", NULL,
            "layout", "Default serif font family name.");
    add_str(p, "layout.font.mono", NULL, "monospace", NULL,
            "layout", "Default monospace font family name.");
    add_str(p, "layout.color_scheme", NULL, "light", "light|dark",
            "layout", "Preferred page color scheme reported to prefers-color-scheme media queries.");
    add_bool(p, "layout.forced_colors", NULL, false,
             "layout", "Force high-contrast page palette (overrides accessibility setting when true).");
    add_bool(p, "layout.css.border_radius", NULL, true,
             "layout", "Render CSS border-radius rounded corners.");
    add_bool(p, "layout.css.opacity", NULL, true,
             "layout", "Apply CSS opacity compositing.");

    /* Privacy */
    add_bool(p, "privacy.cookies.enabled", "cookies", true,
             "privacy", "Accept and send first-party HTTP cookies.");
    add_bool(p, "privacy.cookies.third_party", NULL, false,
             "privacy", "Allow third-party subresource cookies (false blocks third-party cookies).");
    add_bool(p, "privacy.site_storage.enabled", "site_storage", true,
             "privacy", "Allow localStorage and sessionStorage for websites.");
    add_bool(p, "privacy.history.enabled", "save_history", true,
             "privacy", "Record visited remote URLs in local browsing history.");
    add_int(p, "privacy.history.retention_days", NULL, 90, 1, 3650,
            "privacy", "Number of days to retain local browsing history entries.");
    add_bool(p, "privacy.clear_on_exit", "clear_on_exit", false,
             "privacy", "Clear history, cookies, site storage, and site script permissions on normal window exit.");
    add_bool(p, "privacy.https_only", "https_only", false,
             "privacy", "Block plain HTTP pages, resources, redirects, fetch requests, and downloads.");

    /* Security */
    add_bool(p, "security.csp.enabled", NULL, true,
             "security", "Enforce HTTP Content-Security-Policy response headers.");
    add_bool(p, "security.cors.enabled", NULL, true,
             "security", "Enforce Cross-Origin Resource Sharing (CORS) checks on cross-origin fetch/XHR.");
    add_bool(p, "security.mixed_content.block", NULL, true,
             "security", "Block HTTP subresources loaded from HTTPS documents.");

    /* DevTools */
    add_int(p, "devtools.console.max_entries", NULL, 128, 16, 1024,
            "devtools", "Maximum retained page console log entries per tab.");
    add_int(p, "devtools.network.max_entries", NULL, 128, 16, 1024,
            "devtools", "Maximum retained network activity entries per tab.");
    add_bool(p, "devtools.console.repl_enabled", NULL, true,
             "devtools", "Enable interactive JavaScript evaluation in the F12 Console panel.");

    p->builtin_count = p->count;
}

size_t cb_prefs_count(const struct cb_prefs *prefs)
{
    return prefs ? prefs->count : 0;
}

const struct cb_pref *cb_prefs_at(const struct cb_prefs *prefs, size_t index)
{
    if (!prefs || index >= prefs->count) return NULL;
    return &prefs->items[index];
}

static struct cb_pref *find_mut(struct cb_prefs *prefs, const char *key)
{
    if (!prefs || !key || !*key) return NULL;
    for (size_t i = 0; i < prefs->count; i++) {
        if (!strcmp(prefs->items[i].key, key)) return &prefs->items[i];
        if (prefs->items[i].legacy_key[0] && !strcmp(prefs->items[i].legacy_key, key))
            return &prefs->items[i];
    }
    return NULL;
}

const struct cb_pref *cb_prefs_find(const struct cb_prefs *prefs, const char *key)
{
    return find_mut((struct cb_prefs *)prefs, key);
}

bool cb_prefs_get_bool(const struct cb_prefs *prefs, const char *key, bool fallback)
{
    const struct cb_pref *e = cb_prefs_find(prefs, key);
    return e && e->type == CB_PREF_BOOL ? e->b : fallback;
}

int64_t cb_prefs_get_int(const struct cb_prefs *prefs, const char *key, int64_t fallback)
{
    const struct cb_pref *e = cb_prefs_find(prefs, key);
    return e && e->type == CB_PREF_INT ? e->i : fallback;
}

double cb_prefs_get_float(const struct cb_prefs *prefs, const char *key, double fallback)
{
    const struct cb_pref *e = cb_prefs_find(prefs, key);
    return e && e->type == CB_PREF_FLOAT ? e->f : fallback;
}

const char *cb_prefs_get_string(const struct cb_prefs *prefs, const char *key, const char *fallback)
{
    const struct cb_pref *e = cb_prefs_find(prefs, key);
    return e && e->type == CB_PREF_STRING ? e->s : fallback;
}

const char *cb_prefs_type_name(enum cb_pref_type type)
{
    switch (type) {
    case CB_PREF_BOOL: return "boolean";
    case CB_PREF_INT: return "integer";
    case CB_PREF_FLOAT: return "float";
    case CB_PREF_STRING: return "string";
    }
    return "string";
}

int cb_prefs_format_value(const struct cb_pref *pref, char *out, size_t capacity)
{
    if (!pref || !out || !capacity) return -1;
    int n = 0;
    switch (pref->type) {
    case CB_PREF_BOOL: n = snprintf(out, capacity, "%s", pref->b ? "true" : "false"); break;
    case CB_PREF_INT: n = snprintf(out, capacity, "%lld", (long long)pref->i); break;
    case CB_PREF_FLOAT: n = snprintf(out, capacity, "%.3f", pref->f); break;
    case CB_PREF_STRING: n = snprintf(out, capacity, "%s", pref->s); break;
    }
    return n < 0 || (size_t)n >= capacity ? -1 : 0;
}

int cb_prefs_format_default(const struct cb_pref *pref, char *out, size_t capacity)
{
    if (!pref || !out || !capacity) return -1;
    int n = 0;
    switch (pref->type) {
    case CB_PREF_BOOL: n = snprintf(out, capacity, "%s", pref->def_b ? "true" : "false"); break;
    case CB_PREF_INT: n = snprintf(out, capacity, "%lld", (long long)pref->def_i); break;
    case CB_PREF_FLOAT: n = snprintf(out, capacity, "%.3f", pref->def_f); break;
    case CB_PREF_STRING: n = snprintf(out, capacity, "%s", pref->def_s); break;
    }
    return n < 0 || (size_t)n >= capacity ? -1 : 0;
}

static void update_modified(struct cb_pref *e)
{
    if (e->custom) {
        e->modified = true;
        return;
    }
    switch (e->type) {
    case CB_PREF_BOOL: e->modified = e->b != e->def_b; break;
    case CB_PREF_INT: e->modified = e->i != e->def_i; break;
    case CB_PREF_FLOAT: e->modified = fabs(e->f - e->def_f) > 1e-9; break;
    case CB_PREF_STRING: e->modified = strcmp(e->s, e->def_s) != 0; break;
    }
}

static int apply_pref_value(struct cb_pref *e, const char *value, char *error, size_t error_size)
{
    if (!value) return errorf(error, error_size, "Missing preference value");
    if (e->type == CB_PREF_BOOL) {
        if (!strcmp(value, "true")) e->b = true;
        else if (!strcmp(value, "false")) e->b = false;
        else return errorf(error, error_size, "Boolean preference expects true or false");
    } else if (e->type == CB_PREF_INT) {
        if (!*value) return errorf(error, error_size, "Integer preference cannot be empty");
        char *end = NULL;
        errno = 0;
        long long v = strtoll(value, &end, 10);
        if (errno || end == value || *end)
            return errorf(error, error_size, "Invalid integer value");
        if (!e->custom && (v < e->min_i || v > e->max_i)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Value must be between %lld and %lld",
                     (long long)e->min_i, (long long)e->max_i);
            return errorf(error, error_size, msg);
        }
        e->i = (int64_t)v;
    } else if (e->type == CB_PREF_FLOAT) {
        if (!*value) return errorf(error, error_size, "Float preference cannot be empty");
        char *end = NULL;
        errno = 0;
        double v = strtod(value, &end);
        if (errno || end == value || *end || !isfinite(v))
            return errorf(error, error_size, "Invalid floating-point value");
        if (!e->custom && (v < e->min_f || v > e->max_f)) {
            char msg[160];
            snprintf(msg, sizeof(msg), "Value must be between %.2f and %.2f", e->min_f, e->max_f);
            return errorf(error, error_size, msg);
        }
        e->f = v;
    } else {
        if (!valid_utf8_clean(value, CB_PREF_VAL_MAX, true))
            return errorf(error, error_size, "String contains control characters, invalid UTF-8, or is too long");
        if (!e->custom) {
            if (!strcmp(e->key, "browser.startup.homepage") && !homepage_valid(value))
                return errorf(error, error_size, "Homepage must be a valid HTTP(S), file:///, cube:, or about: URL");
            if (!strcmp(e->key, "browser.search.url") && !search_valid(value))
                return errorf(error, error_size, "Search engine must be a valid HTTP(S) URL with exactly one %s");
            if (!strcmp(e->key, "browser.downloads.dir") && !download_dir_valid(value))
                return errorf(error, error_size, "Download directory must be empty or an absolute path");
            if (!strcmp(e->key, "network.proxy.http") && !proxy_valid(value))
                return errorf(error, error_size, "Proxy must be empty or host:port");
            if (!strcmp(e->key, "network.dns.nameserver") && !ipv4_or_empty(value))
                return errorf(error, error_size, "DNS nameserver must be empty or a valid IPv4 address");
            if (!strcmp(e->key, "network.http.useragent") && strlen(value) > 255)
                return errorf(error, error_size, "User-Agent is limited to 255 characters");
            if (!strcmp(e->key, "network.http.accept_language") && (!*value || strlen(value) > 127))
                return errorf(error, error_size, "Accept-Language must be 1 to 127 characters");
            if ((!strcmp(e->key, "layout.font.sans") || !strcmp(e->key, "layout.font.serif") ||
                 !strcmp(e->key, "layout.font.mono")) && (!*value || strlen(value) > 127))
                return errorf(error, error_size, "Font family must be 1 to 127 characters");
            if (e->enum_values && !enum_matches(e->enum_values, value)) {
                char msg[256];
                snprintf(msg, sizeof(msg), "Allowed values: %s", e->enum_values);
                return errorf(error, error_size, msg);
            }
        }
        snprintf(e->s, sizeof(e->s), "%s", value);
    }
    update_modified(e);
    return 0;
}

int cb_prefs_set_from_string(struct cb_prefs *prefs, const char *key, const char *value,
                             char *error, size_t error_size)
{
    if (error && error_size) error[0] = '\0';
    if (!prefs || !key) return errorf(error, error_size, "Invalid preference key");
    struct cb_pref *e = find_mut(prefs, key);
    if (!e) return errorf(error, error_size, "Unknown preference key");
    return apply_pref_value(e, value, error, error_size);
}

int cb_prefs_add_custom(struct cb_prefs *prefs, const char *key, enum cb_pref_type type,
                        const char *value, char *error, size_t error_size)
{
    if (error && error_size) error[0] = '\0';
    if (!prefs || !cb_prefs_key_valid(key))
        return errorf(error, error_size, "Preference name must start with a letter/digit and use only A-Z, a-z, 0-9, ., _, -");
    struct cb_pref *existing = find_mut(prefs, key);
    if (existing) {
        if (!existing->custom && existing->type != type)
            return errorf(error, error_size, "Cannot change the type of a built-in preference");
        struct cb_pref backup = *existing;
        if (existing->custom) existing->type = type;
        if (apply_pref_value(existing, value, error, error_size)) {
            *existing = backup;
            return -1;
        }
        return 0;
    }
    if (prefs->count >= CB_PREF_MAX_TOTAL ||
        prefs->count - prefs->builtin_count >= CB_PREF_MAX_CUSTOM)
        return errorf(error, error_size, "Custom preference limit reached (256)");
    struct cb_pref entry;
    memset(&entry, 0, sizeof(entry));
    snprintf(entry.key, sizeof(entry.key), "%s", key);
    entry.type = type;
    entry.custom = true;
    entry.modified = true;
    entry.category = "custom";
    entry.description = "User-defined custom preference.";
    if (apply_pref_value(&entry, value, error, error_size)) return -1;
    prefs->items[prefs->count++] = entry;
    return 0;
}

int cb_prefs_toggle(struct cb_prefs *prefs, const char *key, char *error, size_t error_size)
{
    if (error && error_size) error[0] = '\0';
    struct cb_pref *e = find_mut(prefs, key);
    if (!e) return errorf(error, error_size, "Unknown preference key");
    if (e->type != CB_PREF_BOOL) return errorf(error, error_size, "Only boolean preferences can be toggled");
    e->b = !e->b;
    update_modified(e);
    return 0;
}

int cb_prefs_reset(struct cb_prefs *prefs, const char *key)
{
    if (!prefs || !key) return -1;
    struct cb_pref *e = find_mut(prefs, key);
    if (!e) return -1;
    if (e->custom) {
        size_t idx = (size_t)(e - prefs->items);
        memmove(&prefs->items[idx], &prefs->items[idx + 1],
                (prefs->count - idx - 1) * sizeof(prefs->items[0]));
        prefs->count--;
        return 0;
    }
    e->b = e->def_b;
    e->i = e->def_i;
    e->f = e->def_f;
    snprintf(e->s, sizeof(e->s), "%s", e->def_s);
    e->modified = false;
    return 0;
}

void cb_prefs_reset_all(struct cb_prefs *prefs)
{
    if (!prefs) return;
    cb_prefs_defaults(prefs);
}

void cb_prefs_sync_to_config(const struct cb_prefs *prefs, struct cb_config *config)
{
    cb_config_defaults(config);
    if (!prefs || !config) return;
    snprintf(config->homepage, sizeof(config->homepage), "%s",
             cb_prefs_get_string(prefs, "browser.startup.homepage", "cube:home"));
    snprintf(config->search_engine, sizeof(config->search_engine), "%s",
             cb_prefs_get_string(prefs, "browser.search.url", "https://duckduckgo.com/html/?q=%s"));
    snprintf(config->download_directory, sizeof(config->download_directory), "%s",
             cb_prefs_get_string(prefs, "browser.downloads.dir", ""));
    config->zoom = cb_prefs_get_float(prefs, "layout.default_zoom", 1.0);
    config->javascript = cb_prefs_get_bool(prefs, "javascript.enabled", true);
    config->images = cb_prefs_get_bool(prefs, "content.images.enabled", true);
    config->cookies = cb_prefs_get_bool(prefs, "privacy.cookies.enabled", true);
    config->site_storage = cb_prefs_get_bool(prefs, "privacy.site_storage.enabled", true);
    config->cache = cb_prefs_get_bool(prefs, "network.cache.enabled", true);
    config->save_history = cb_prefs_get_bool(prefs, "privacy.history.enabled", true);
    config->clear_on_exit = cb_prefs_get_bool(prefs, "privacy.clear_on_exit", false);
    config->https_only = cb_prefs_get_bool(prefs, "privacy.https_only", false);
}

void cb_prefs_sync_from_config(struct cb_prefs *prefs, const struct cb_config *config)
{
    if (!prefs || !config) return;
    char err[128];
    cb_prefs_set_from_string(prefs, "browser.startup.homepage", config->homepage, err, sizeof(err));
    cb_prefs_set_from_string(prefs, "browser.search.url", config->search_engine, err, sizeof(err));
    cb_prefs_set_from_string(prefs, "browser.downloads.dir", config->download_directory, err, sizeof(err));
    char zoom[64];
    snprintf(zoom, sizeof(zoom), "%.6f", config->zoom);
    cb_prefs_set_from_string(prefs, "layout.default_zoom", zoom, err, sizeof(err));
    cb_prefs_set_from_string(prefs, "javascript.enabled", config->javascript ? "true" : "false", err, sizeof(err));
    cb_prefs_set_from_string(prefs, "content.images.enabled", config->images ? "true" : "false", err, sizeof(err));
    cb_prefs_set_from_string(prefs, "privacy.cookies.enabled", config->cookies ? "true" : "false", err, sizeof(err));
    cb_prefs_set_from_string(prefs, "privacy.site_storage.enabled", config->site_storage ? "true" : "false", err, sizeof(err));
    cb_prefs_set_from_string(prefs, "network.cache.enabled", config->cache ? "true" : "false", err, sizeof(err));
    cb_prefs_set_from_string(prefs, "privacy.history.enabled", config->save_history ? "true" : "false", err, sizeof(err));
    cb_prefs_set_from_string(prefs, "privacy.clear_on_exit", config->clear_on_exit ? "true" : "false", err, sizeof(err));
    cb_prefs_set_from_string(prefs, "privacy.https_only", config->https_only ? "true" : "false", err, sizeof(err));
}

static int xdg_config_path(char *path, size_t size)
{
    const char *base = getenv("XDG_CONFIG_HOME");
    int n;
    if (base && base[0] == '/')
        n = snprintf(path, size, "%s/cube-browser", base);
    else {
        const char *home = getenv("HOME");
        if (!home || home[0] != '/') return -1;
        n = snprintf(path, size, "%s/.config/cube-browser", home);
    }
    return n < 0 || (size_t)n >= size ? -1 : 0;
}

static int ensure_private_dir(char *path)
{
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        int rc = mkdir(path, 0700);
        *p = '/';
        if (rc < 0 && errno != EEXIST) return -1;
    }
    if (mkdir(path, 0700) < 0 && errno != EEXIST) return -1;
    struct stat st;
    if (lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) return -1;
    return chmod(path, 0700);
}

static char *trim_ws(char *text)
{
    while (isspace((unsigned char)*text)) text++;
    size_t len = strlen(text);
    while (len && isspace((unsigned char)text[len - 1])) text[--len] = '\0';
    return text;
}

static enum cb_pref_type infer_type(const char *value)
{
    if (!strcmp(value, "true") || !strcmp(value, "false")) return CB_PREF_BOOL;
    if (*value) {
        char *end = NULL;
        errno = 0;
        (void)strtoll(value, &end, 10);
        if (!errno && end != value && !*end) return CB_PREF_INT;
        if (strchr(value, '.')) {
            errno = 0;
            double d = strtod(value, &end);
            if (!errno && end != value && !*end && isfinite(d)) return CB_PREF_FLOAT;
        }
    }
    return CB_PREF_STRING;
}

int cb_prefs_load(struct cb_prefs *prefs, char *error, size_t error_size)
{
    cb_prefs_defaults(prefs);
    if (error && error_size) error[0] = '\0';
    char dir[CB_PATH_MAX], path[CB_PATH_MAX];
    if (xdg_config_path(dir, sizeof(dir)))
        return errorf(error, error_size, "Cannot access the private config directory");
    struct stat st;
    if (lstat(dir, &st)) return errno == ENOENT ? 0 : errorf(error, error_size, "Cannot access the private config directory");
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid())
        return errorf(error, error_size, "Cannot access the private config directory");
    if (snprintf(path, sizeof(path), "%s/config", dir) >= (int)sizeof(path))
        return errorf(error, error_size, "Config path is too long");
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 0 : errorf(error, error_size, "Cannot read config file");
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
        st.st_size < 0 || (uintmax_t)st.st_size >= 131072) {
        close(fd);
        return errorf(error, error_size, "Cannot read a regular, bounded config file");
    }
    size_t cap = (size_t)st.st_size + 1;
    char *data = malloc(cap);
    if (!data) { close(fd); return errorf(error, error_size, "Out of memory reading config"); }
    size_t used = 0;
    while (used < (size_t)st.st_size) {
        ssize_t n = read(fd, data + used, (size_t)st.st_size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(data); close(fd); return errorf(error, error_size, "Cannot read config file"); }
        used += (size_t)n;
    }
    close(fd);
    if (memchr(data, '\0', used)) { free(data); return errorf(error, error_size, "Config file contains NUL bytes"); }
    data[used] = '\0';

    struct cb_prefs *parsed = calloc(1, sizeof(*parsed));
    if (!parsed) { free(data); return errorf(error, error_size, "Out of memory"); }
    cb_prefs_defaults(parsed);

    bool have_hint = false;
    enum cb_pref_type hint_type = CB_PREF_STRING;
    char hint_key[CB_PREF_KEY_MAX] = "";

    char *saveptr = NULL;
    for (char *line = strtok_r(data, "\n", &saveptr); line;
         line = strtok_r(NULL, "\n", &saveptr)) {
        line = trim_ws(line);
        if (!*line) continue;
        if (*line == '#') {
            char tkey[CB_PREF_KEY_MAX], tname[16];
            if (sscanf(line, "# @type %127s %15s", tkey, tname) == 2 && cb_prefs_key_valid(tkey)) {
                have_hint = true;
                snprintf(hint_key, sizeof(hint_key), "%s", tkey);
                if (!strcmp(tname, "boolean")) hint_type = CB_PREF_BOOL;
                else if (!strcmp(tname, "integer")) hint_type = CB_PREF_INT;
                else if (!strcmp(tname, "float")) hint_type = CB_PREF_FLOAT;
                else hint_type = CB_PREF_STRING;
            }
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) {
            free(parsed);
            free(data);
            return errorf(error, error_size, "Config expects key=value lines");
        }
        *eq = '\0';
        char *key = trim_ws(line), *val = trim_ws(eq + 1);
        struct cb_pref *found = find_mut(parsed, key);
        if (found) {
            if (apply_pref_value(found, val, error, error_size)) {
                free(parsed);
                free(data);
                return -1;
            }
        } else if (cb_prefs_key_valid(key)) {
            enum cb_pref_type type = (have_hint && !strcmp(hint_key, key)) ? hint_type : infer_type(val);
            if (cb_prefs_add_custom(parsed, key, type, val, error, error_size)) {
                free(parsed);
                free(data);
                return -1;
            }
        }
        have_hint = false;
    }
    free(data);
    *prefs = *parsed;
    free(parsed);
    return 0;
}

int cb_prefs_save(const struct cb_prefs *prefs, char *error, size_t error_size)
{
    if (error && error_size) error[0] = '\0';
    if (!prefs) return errorf(error, error_size, "Invalid preferences");
    struct cb_config legacy;
    cb_prefs_sync_to_config(prefs, &legacy);
    if (cb_config_validate(&legacy, error, error_size)) return -1;

    char dir[CB_PATH_MAX], path[CB_PATH_MAX], tmp[CB_PATH_MAX];
    if (xdg_config_path(dir, sizeof(dir)) || ensure_private_dir(dir))
        return errorf(error, error_size, "Cannot access the private config directory");
    if (snprintf(path, sizeof(path), "%s/config", dir) >= (int)sizeof(path) ||
        snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp))
        return errorf(error, error_size, "Config path is too long");

    int fd = mkstemp(tmp);
    if (fd < 0) return errorf(error, error_size, "Cannot create config file");
    int rc = fchmod(fd, 0600);
    if (rc == 0 && dprintf(fd,
            "# cube-browser\nhomepage=%s\nsearch_engine=%s\nzoom=%.3f\n"
            "javascript=%s\nimages=%s\ncookies=%s\nsite_storage=%s\ncache=%s\n"
            "save_history=%s\nclear_on_exit=%s\nhttps_only=%s\ndownload_directory=%s\n",
            legacy.homepage, legacy.search_engine, legacy.zoom,
            legacy.javascript ? "true" : "false", legacy.images ? "true" : "false",
            legacy.cookies ? "true" : "false", legacy.site_storage ? "true" : "false",
            legacy.cache ? "true" : "false", legacy.save_history ? "true" : "false",
            legacy.clear_on_exit ? "true" : "false", legacy.https_only ? "true" : "false",
            legacy.download_directory) < 0)
        rc = -1;

    for (size_t i = 0; rc == 0 && i < prefs->count; i++) {
        const struct cb_pref *e = &prefs->items[i];
        if (!e->modified && !e->custom) continue;
        if (e->legacy_key[0]) continue; /* Already written above in legacy format. */
        char val[CB_PREF_VAL_MAX];
        if (cb_prefs_format_value(e, val, sizeof(val))) { rc = -1; break; }
        if (e->custom && infer_type(val) != e->type) {
            if (dprintf(fd, "# @type %s %s\n", e->key, cb_prefs_type_name(e->type)) < 0) {
                rc = -1;
                break;
            }
        }
        if (dprintf(fd, "%s=%s\n", e->key, val) < 0) { rc = -1; break; }
    }

    if (rc == 0 && fsync(fd)) rc = -1;
    if (close(fd)) rc = -1;
    if (rc == 0 && rename(tmp, path)) rc = -1;
    if (rc) {
        unlink(tmp);
        return errorf(error, error_size, "Cannot write config file");
    }
    return 0;
}

struct html_buf { char *data; size_t used, cap; };

static int hbuf_append(struct html_buf *b, const char *s)
{
    size_t len = strlen(s);
    if (len > 2 * 1024 * 1024 - b->used) return -1;
    size_t need = b->used + len + 1;
    if (need > b->cap) {
        size_t next_cap = need * 2;
        char *next = realloc(b->data, next_cap);
        if (!next) return -1;
        b->data = next;
        b->cap = next_cap;
    }
    memcpy(b->data + b->used, s, len + 1);
    b->used += len;
    return 0;
}

static int hbuf_escape(struct html_buf *b, const char *s)
{
    for (; *s; s++) {
        const char *rep = NULL;
        switch (*s) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        }
        char ch[2] = {*s, '\0'};
        if (hbuf_append(b, rep ? rep : ch)) return -1;
    }
    return 0;
}

static bool ci_contains(const char *haystack, const char *needle)
{
    if (!needle || !*needle) return true;
    if (!haystack) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return true;
    }
    return false;
}

char *cb_prefs_html(const struct cb_prefs *prefs, const char *filter, bool modified_only)
{
    if (!prefs) return NULL;
    struct html_buf b = {0};
    if (hbuf_append(&b,
        "<!doctype html><html><head><title>about:config — Cube Browser</title>"
        "<style>body{font-family:sans-serif;max-width:1080px;margin:28px auto;padding:24px;color:#18251e;background:#fafbf8;}"
        "h1{font-size:30px;margin:0 0 8px;}p{color:#4a4a4a;line-height:1.4;}"
        "table{width:100%;border-collapse:collapse;margin-top:16px;}"
        "th,td{border:1px solid #cbd5c6;padding:8px 10px;text-align:left;font-size:13px;}"
        "th{background:#edf1e9;font-weight:bold;}"
        ".mod{font-weight:bold;background:#e6f2ec;}.custom{color:#256357;}"
        "code{font-family:monospace;font-size:12px;}</style></head><body>"
        "<h1>about:config — Advanced Preferences</h1>"
        "<p>Edit any browser preference or add custom keys. Changes take effect immediately and persist to "
        "<code>$XDG_CONFIG_HOME/cube-browser/config</code>. "
        "<a href=\"cube:home\">Home</a> · <a href=\"cube:settings\">Settings</a></p>"
        "<table><thead><tr><th>Preference Name</th><th>Type</th><th>Value</th><th>Status</th><th>Description</th></tr></thead><tbody>"))
        goto fail;

    size_t shown = 0;
    for (size_t i = 0; i < prefs->count; i++) {
        const struct cb_pref *e = &prefs->items[i];
        if (modified_only && !e->modified && !e->custom) continue;
        char val[CB_PREF_VAL_MAX];
        if (cb_prefs_format_value(e, val, sizeof(val))) continue;
        if (filter && *filter && !ci_contains(e->key, filter) && !ci_contains(val, filter) &&
            !ci_contains(e->description, filter) && !ci_contains(e->category, filter))
            continue;
        if (hbuf_append(&b, e->modified || e->custom ? "<tr class=\"mod\"><td><code>" : "<tr><td><code>") ||
            hbuf_escape(&b, e->key) ||
            hbuf_append(&b, "</code></td><td>") ||
            hbuf_append(&b, cb_prefs_type_name(e->type)) ||
            hbuf_append(&b, "</td><td><code>") ||
            hbuf_escape(&b, val) ||
            hbuf_append(&b, "</code></td><td>") ||
            hbuf_append(&b, e->custom ? "custom" : e->modified ? "modified" : "default") ||
            hbuf_append(&b, "</td><td>") ||
            hbuf_escape(&b, e->description ? e->description : "") ||
            hbuf_append(&b, "</td></tr>"))
            goto fail;
        shown++;
    }
    if (!shown && hbuf_append(&b, "<tr><td colspan=\"5\">No matching preferences.</td></tr>"))
        goto fail;
    if (hbuf_append(&b, "</tbody></table></body></html>")) goto fail;
    return b.data;
fail:
    free(b.data);
    return NULL;
}
