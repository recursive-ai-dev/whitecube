#include "version.h"
#define _GNU_SOURCE
#include "ipc.h"
#include "platform.h"
#include "storage.h"
#include "prefs.h"
#include "config-ui.h"
#include "url.h"
#include "home.h"
#include "engine.h"
#include "policy.h"
#include "broker.h"
#include "dom.h"
#include "download.h"
#include "net.h"
#include <linux/landlock.h>
#include <sys/syscall.h>
#include <cairo.h>
#include <cairo-pdf.h>
#include <pango/pangocairo.h>
#include <glib.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_TABS 32
#define MAX_CLOSED_TABS 16
#define MAX_SUGGESTIONS 8
#define MAX_DOWNLOAD_HISTORY 16
#define MAX_BOOKMARK_BAR 16

struct worker { int socket; pid_t pid; struct cb_http_job *job; };
enum resource_state { RESOURCE_EMPTY, RESOURCE_QUEUED, RESOURCE_FETCHING,
                      RESOURCE_APPLYING, RESOURCE_DONE, RESOURCE_FAILED };
struct resource {
    enum resource_state state;
    unsigned kind; bool notified;
    double apply_deadline;
    char url[4096];
    struct worker worker;
};
struct web_request {
    struct worker worker;
    unsigned state, id, credentials;
    char method[16], url[4096], content_type[128], extra_headers[1024];
    char *body; size_t body_len;
};
struct suggestion {
    char url[4096];
    char title[256];
    const char *source; /* "page", "bookmark", "history" */
};
struct download_record {
    char path[4096];
    char status[256];
    char url[1024];
    unsigned state; /* 2=done, 3=fail, 4=cancel */
};
struct context_item {
    const char *label;
    int action;
};
enum {
    CTX_BACK = 1, CTX_FORWARD, CTX_RELOAD, CTX_OPEN_LINK_TAB, CTX_COPY_LINK,
    CTX_VIEW_SOURCE, CTX_READER_MODE, CTX_PRINT_PDF, CTX_DOWNLOAD, CTX_INSPECT,
    CTX_ABOUT_CONFIG
};

struct tab {
    struct worker net, render;
    struct resource resources[CB_MAX_RESOURCES_HARD];
    unsigned resource_count;
    size_t resource_bytes;
    bool catalog_pending;
    double resource_deadline;

    struct web_request web[32];
    bool scripts_enabled, script_loading, script_busy, bookmarked;
    double script_settle;
    char console[128][2048]; unsigned console_count;
    char network_log[128][1024]; unsigned network_count;

    char url[4096], address[4096], title[512], status[512], find[256];
    char *trail[128]; int trail_count, trail_at;
    double scroll, desired_scroll, find_y;
    int frame_w, frame_h, layout_w, layout_h; double layout_zoom; uint32_t page_h;
    cairo_surface_t *frame; void *pixels; size_t pixels_size;
    bool busy, layout_pending, relayout, ready, error, history_saved, find_wrapping;
    int http_status;
    unsigned find_index, find_matches;

    unsigned page_focus, interaction_pending;
    unsigned interaction_head; unsigned char interaction_permissions[128];
    bool anchor_needed, anchor_pending;
    bool hover_pending;
    char hover_url[4096];
    double last_hover_query;

    char policy[CB_POLICY_LIMIT]; bool policy_received;

    /* Raw source saved for instant Ctrl+U View Source & Ctrl+Alt+R Reader Mode. */
    char *raw_source; size_t raw_source_len;
    bool reader_mode, view_source_mode;
};

struct browser {
    struct cb_session *session;
    struct cb_window *window;
    struct cb_prefs prefs;
    struct cb_config config;
    struct cb_accessibility acc;
    struct cb_config_ui config_ui;

    struct tab *tabs[MAX_TABS];
    unsigned tab_count, active_tab;
    char closed_tabs[MAX_CLOSED_TABS][4096];
    unsigned closed_tab_count;

    bool print_console, private_mode, headless;
    char executable[PATH_MAX], directory[PATH_MAX];

    bool address_focus, select_all, find_focus, find_visible;
    size_t cursor;
    double zoom, scale, last_preferences;
    int w, h, view_y, view_h, bar_y;

    unsigned panel, panel_selected, panel_scroll; bool network_panel;
    unsigned settings_category; bool settings_editing, settings_select_all;
    char settings_text[4096], settings_error[256]; size_t settings_cursor;

    /* Interactive DevTools Console REPL input */
    char repl_text[1024]; size_t repl_cursor; bool repl_focus;

    /* Downloads */
    struct worker download;
    unsigned download_state, download_received, download_total;
    char download_path[4096], download_status[256], download_url[1024];
    struct download_record download_history[MAX_DOWNLOAD_HISTORY];
    unsigned download_history_count;

    /* Address autocomplete suggestions */
    struct suggestion suggestions[MAX_SUGGESTIONS];
    unsigned suggestion_count;
    int suggestion_selected;

    /* Bookmarks bar cache */
    struct cb_bookmark *bm_items;
    size_t bm_count;
    double bm_loaded_at;

    /* Right-click context menu */
    bool ctx_open;
    double ctx_x, ctx_y;
    struct context_item ctx_items[12];
    unsigned ctx_count;
    char ctx_link[4096];

    char notice[512]; double notice_until;
    char current_cursor[32];
};

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static struct tab *T(struct browser *b) { return b->tabs[b->active_tab]; }
static const struct tab *TC(const struct browser *b) { return b->tabs[b->active_tab]; }
static void panel_open(struct browser *b, unsigned panel);
static void navigate_tab(struct browser *b, struct tab *t, const char *input, bool history, bool from_page, const char *body, bool form);
static void navigate(struct browser *b, const char *input, bool history, bool from_page);
static void request_layout_tab(struct browser *b, struct tab *t);
static void request_layout(struct browser *b);
static void download_start_url(struct browser *b, const char *url);
static void download_start(struct browser *b);
static void refresh_bookmarks_cache(struct browser *b, bool force);

static bool is_dark_ui(const struct browser *b) {
    const char *theme = cb_prefs_get_string(&b->prefs, "browser.ui.theme", "light");
    return theme && !strcmp(theme, "dark");
}
static bool show_bookmarks_bar(const struct browser *b) {
    return cb_prefs_get_bool(&b->prefs, "browser.ui.show_bookmarks_bar", false);
}
static bool show_status_bar(const struct browser *b) {
    return cb_prefs_get_bool(&b->prefs, "browser.ui.show_status_bar", true);
}
static unsigned max_resources_pref(const struct browser *b) {
    int64_t v = cb_prefs_get_int(&b->prefs, "content.max_resources", CB_MAX_RESOURCES);
    if (v < 1) v = 1;
    if (v > CB_MAX_RESOURCES_HARD) v = CB_MAX_RESOURCES_HARD;
    return (unsigned)v;
}
static double resource_timeout_pref(const struct browser *b) {
    int64_t v = cb_prefs_get_int(&b->prefs, "content.resource_timeout_s", 20);
    if (v < 2) v = 2;
    if (v > 120) v = 120;
    return (double)v;
}

static void utf8_copy(char *out, size_t capacity, const char *value) {
    if (!capacity) return;
    if (!value) { out[0] = 0; return; }
    size_t length = strlen(value);
    if (length >= capacity) {
        length = capacity - 1;
        while (length && ((unsigned char)value[length] & 0xc0) == 0x80) length--;
    }
    memcpy(out, value, length);
    out[length] = 0;
}
static void dirty(struct browser *b) { if (b->window) cb_window_dirty(b->window); }
static void set_cursor(struct browser *b, const char *name) {
    if (!b->window || !name) return;
    if (strcmp(b->current_cursor, name) != 0) {
        snprintf(b->current_cursor, sizeof b->current_cursor, "%s", name);
        cb_window_cursor(b->window, name);
    }
}
static void stop_worker(struct worker *w) {
    free(w->job); w->job = NULL;
    if (w->socket >= 0) { close(w->socket); w->socket = -1; }
    if (w->pid > 0) {
        kill(w->pid, SIGKILL);
        int status;
        while (waitpid(w->pid, &status, 0) < 0 && errno == EINTR) {}
        w->pid = 0;
    }
}
static void free_frame_tab(struct tab *t) {
    if (t->frame) cairo_surface_destroy(t->frame);
    t->frame = NULL;
    if (t->pixels) munmap(t->pixels, t->pixels_size);
    t->pixels = NULL; t->pixels_size = 0;
}
static void reset_resources_tab(struct tab *t) {
    for (unsigned i = 0; i < 32; i++) {
        if (t->web[i].state == 2) stop_worker(&t->web[i].worker);
        free(t->web[i].body);
        memset(&t->web[i], 0, sizeof t->web[i]);
        t->web[i].worker.socket = -1;
    }
    t->script_loading = t->script_busy = false;
    for (unsigned i = 0; i < CB_MAX_RESOURCES_HARD; i++) {
        struct resource *r = &t->resources[i];
        if (r->state == RESOURCE_FETCHING) stop_worker(&r->worker);
        memset(r, 0, sizeof(*r));
        r->worker.socket = -1;
    }
    t->resource_count = 0; t->resource_bytes = 0; t->catalog_pending = false;
}
static struct tab *tab_new(void) {
    struct tab *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->net.socket = -1;
    t->render.socket = -1;
    t->trail_at = -1;
    t->scripts_enabled = true;
    t->find_y = -1;
    for (unsigned i = 0; i < 32; i++) t->web[i].worker.socket = -1;
    for (unsigned i = 0; i < CB_MAX_RESOURCES_HARD; i++) t->resources[i].worker.socket = -1;
    strcpy(t->title, "New tab");
    return t;
}
static void tab_free(struct tab *t) {
    if (!t) return;
    reset_resources_tab(t);
    stop_worker(&t->net);
    stop_worker(&t->render);
    free_frame_tab(t);
    for (int i = 0; i < t->trail_count; i++) free(t->trail[i]);
    free(t->raw_source);
    free(t);
}

static bool resources_loading_tab(const struct tab *t) {
    if (t->catalog_pending) return true;
    for (unsigned i = 0; i < t->resource_count; i++) {
        enum resource_state s = t->resources[i].state;
        if (s == RESOURCE_QUEUED || s == RESOURCE_FETCHING || s == RESOURCE_APPLYING) return true;
    }
    return false;
}
static bool loading_tab(const struct tab *t) { return t->busy || resources_loading_tab(t) || t->script_loading; }
static bool loading(const struct browser *b) { return loading_tab(TC(b)); }

static void page_status_tab(struct browser *b, struct tab *t) {
    if (t->error) return;
    if (t == T(b) && *b->notice && now() < b->notice_until) {
        utf8_copy(t->status, sizeof(t->status), b->notice);
        return;
    }
    if (t == T(b) && *t->hover_url && cb_prefs_get_bool(&b->prefs, "browser.ui.hover_url_preview", true)) {
        utf8_copy(t->status, sizeof(t->status), t->hover_url);
        return;
    }
    if (!strcmp(t->url, "about:config")) {
        snprintf(t->status, sizeof(t->status), "%sabout:config · All browser preferences",
                 b->private_mode ? "Private session · " : "");
        return;
    }
    const char *connection = cb_url_remote(t->url) ?
        (g_str_has_prefix(t->url, "https:") ? "HTTPS · verified connection" : "HTTP · unencrypted connection")
        : "Local page";
    snprintf(t->status, sizeof(t->status), "%s%s%s",
             b->private_mode ? "Private history · " : "",
             t->reader_mode ? "Reader Mode · " : (t->view_source_mode ? "View Source · " : ""),
             connection);
    if (t->http_status >= 400)
        snprintf(t->status, sizeof(t->status), "HTTP %d · The server returned an error page", t->http_status);
    unsigned completed = 0, failed = 0;
    for (unsigned i = 0; i < t->resource_count; i++) {
        completed += t->resources[i].state == RESOURCE_DONE || t->resources[i].state == RESOURCE_FAILED;
        failed += t->resources[i].state == RESOURCE_FAILED;
    }
    size_t n = strlen(t->status);
    if (t->resource_count && completed < t->resource_count)
        snprintf(t->status + n, sizeof(t->status) - n, " · Loading images/styles %u/%u", completed, t->resource_count);
    else if (failed)
        snprintf(t->status + n, sizeof(t->status) - n, " · %u images/styles unavailable", failed);
}
static void page_status(struct browser *b) { page_status_tab(b, T(b)); }

static void renderer_failed_tab(struct browser *b, struct tab *t, const char *message) {
    reset_resources_tab(t); stop_worker(&t->render);
    t->ready = false; t->busy = false; t->layout_pending = false; t->relayout = false; t->error = true;
    t->interaction_pending = 0; t->page_focus = CB_FOCUS_NONE;
    t->anchor_needed = t->anchor_pending = false; t->hover_pending = false; t->hover_url[0] = 0;
    snprintf(t->status, sizeof(t->status), "%s", message);
    dirty(b);
}
static void renderer_failed(struct browser *b, const char *message) { renderer_failed_tab(b, T(b), message); }

static int start_worker(struct browser *b, struct worker *w, const char *name) {
    stop_worker(w);
    int fd[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fd)) return -1;
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", b->directory, name) >= (int)sizeof(path)) {
        close(fd[0]); close(fd[1]); return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (fd[1] != 3) { if (dup2(fd[1], 3) < 0) _exit(126); } else fcntl(3, F_SETFD, 0);
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null >= 0) { dup2(null, STDIN_FILENO); dup2(null, STDOUT_FILENO); if (null > 3) close(null); }
        if (chdir("/")) _exit(126);
        clearenv(); setenv("PATH", "/usr/bin:/bin", 1); setenv("LANG", "C.UTF-8", 1); setenv("HOME", "/nonexistent", 1);
        close_range(4, ~0U, 0);
        execl(path, name, "--ipc", "3", (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    if (pid < 0) { close(fd[0]); return -1; }
    w->pid = pid; w->socket = fd[0];
    return 0;
}

static int network_start(struct browser *b, struct worker *w, struct cb_http_job *job, const char *referer) {
    if (!job) return -1;
    if (b->config.https_only && !g_str_has_prefix(job->request.url, "https://")) { free(job); return -1; }
    cb_broker_apply_prefs(job, &b->prefs, referer);
    if (!job->started) job->started = now();
    if (start_worker(b, w, "cube-netd")) { free(job); return -1; }
    w->job = job;
    if (cb_broker_send(job, b->session, w->socket)) { stop_worker(w); return -1; }
    return 0;
}

static int network_read(struct browser *b, struct tab *t, struct worker *w, struct cb_message *m) {
    int n = cb_recv(w->socket, m);
    if (n != 1) return -1;
    if (!w->job) return n;
    char request_url[4096], method[16];
    snprintf(request_url, sizeof request_url, "%s", w->job->request.url);
    snprintf(method, sizeof method, "%s", *w->job->request.method ? w->job->request.method : (w->job->request.post ? "POST" : "GET"));
    int rc = cb_broker_receive(w->job, b->session, m);
    if (rc == 0) return 0;
    if (t) {
        unsigned log_index = t->network_count++ % 128;
        snprintf(t->network_log[log_index], sizeof t->network_log[log_index], "%s %u  %.0fms  %.860s%s",
                 method, w->job->meta.status, (now() - w->job->started) * 1000, request_url,
                 rc < 0 ? "  (blocked/failed)" : "");
    }
    if (rc == 2) {
        struct cb_http_job *job = w->job; w->job = NULL;
        job->started = 0;
        if (network_start(b, w, job, t ? t->url : NULL)) {
            m->type = CB_ERROR;
            strcpy(m->text, "Redirect blocked or worker unavailable");
            return 1;
        }
        return 0;
    }
    if (rc < 0) {
        if (m->fd >= 0) close(m->fd);
        m->fd = -1; m->type = CB_ERROR;
        snprintf(m->text, sizeof m->text, "%s", w->job->error);
    } else if (t && w == &t->net) {
        strcpy(t->policy, w->job->meta.policy);
        t->policy_received = true;
    }
    return 1;
}

static void geometry(struct browser *b, int w, int h) {
    b->scale = fmin(fmax(.5, fmin(3, b->acc.ui_scale)), w / 480.);
    b->w = w; b->h = h;
    b->bar_y = (int)(90 * b->scale);
    b->view_y = b->bar_y + (show_bookmarks_bar(b) ? (int)(28 * b->scale) : 0);
    int status_h = show_status_bar(b) ? (int)(28 * b->scale) : 0;
    b->view_h = h - b->view_y - status_h;
    if (b->view_h < 1) b->view_h = 1;
}

static void request_layout_tab(struct browser *b, struct tab *t) {
    if (!t || t->render.socket < 0 || !t->ready) return;
    if (t->layout_pending) { t->relayout = true; return; }
    bool strong = b->acc.strong_contrast || cb_prefs_get_bool(&b->prefs, "layout.forced_colors", false);
    struct cb_message m = {.type = CB_LAYOUT, .fd = -1, .a = (uint32_t)b->w, .b = (uint32_t)b->view_h, .c = (uint32_t)fmax(0, t->desired_scroll)};
    snprintf(m.text, sizeof(m.text), "%.4f\n%u", b->zoom * b->scale,
             (b->acc.reduced_motion ? 1u : 0u) | (strong ? 2u : 0u));
    if (cb_send(t->render.socket, &m)) {
        snprintf(t->status, sizeof(t->status), "Renderer disconnected. Reload to try again.");
        t->busy = false; t->error = true; return;
    }
    t->layout_pending = true; t->layout_w = b->w; t->layout_h = b->view_h;
    t->layout_zoom = b->zoom * b->scale; t->relayout = false;
}
static void request_layout(struct browser *b) { request_layout_tab(b, T(b)); }

static void notice(struct browser *b, const char *message) {
    utf8_copy(b->notice, sizeof(b->notice), message);
    b->notice_until = now() + 8;
    utf8_copy(T(b)->status, sizeof(T(b)->status), message);
    dirty(b);
}

static void interact(struct browser *b, unsigned action, double x, double y, const char *text) {
    struct tab *t = T(b);
    if (!t->ready || t->render.socket < 0 || t->interaction_pending >= 128) return;
    struct cb_message m = {.type = CB_INTERACT, .fd = -1, .a = action,
        .b = (uint32_t)fmax(0, fmin(x, 10000000)), .c = (uint32_t)fmax(0, fmin(y, 10000000))};
    if (text) {
        if (strlen(text) >= 4096) { notice(b, "Page input is limited to 4095 UTF-8 bytes at a time."); return; }
        snprintf(m.text, sizeof(m.text), "%s", text);
    }
    if (cb_send(t->render.socket, &m)) { renderer_failed(b, "Renderer disconnected. Reload to try again."); return; }
    unsigned char permissions = 0;
    if (action == CB_INTERACT_CLICK) permissions = 3;
    else if (action == CB_INTERACT_KEY && text) {
        if (!strcmp(text, "enter")) permissions = 3;
        else if (!strcmp(text, "space")) permissions = 2;
        else if (!strcmp(text, "copy") || !strcmp(text, "cut")) permissions = 4;
    }
    t->interaction_permissions[(t->interaction_head + t->interaction_pending) % 128] = permissions;
    t->interaction_pending++;
}
static void blur_page(struct browser *b) { interact(b, CB_INTERACT_BLUR, 0, 0, NULL); T(b)->page_focus = CB_FOCUS_NONE; }

static void anchor_pump_tab(struct browser *b, struct tab *t) {
    if (!t->anchor_needed || t->anchor_pending || !t->ready || t->layout_pending || t->relayout || resources_loading_tab(t)) return;
    struct cb_message m = {.type = CB_ANCHOR, .fd = -1, .a = 1};
    snprintf(m.text, sizeof(m.text), "%s", t->url);
    if (cb_send(t->render.socket, &m)) { renderer_failed_tab(b, t, "Renderer disconnected while locating the anchor."); return; }
    t->anchor_pending = true; t->anchor_needed = false;
}

static void build_render_config(const struct browser *b, const char *url, struct cb_render_config *out) {
    memset(out, 0, sizeof *out);
    out->version = CB_RENDER_CONFIG_VERSION;
    out->max_resources = max_resources_pref(b);
    out->js_memory_mb = (uint32_t)cb_prefs_get_int(&b->prefs, "javascript.memory_limit_mb", 32);
    out->js_turn_ms = (uint32_t)cb_prefs_get_int(&b->prefs, "javascript.turn_timeout_ms", 100);
    out->js_total_ms = (uint32_t)cb_prefs_get_int(&b->prefs, "javascript.total_budget_ms", 2000);
    out->default_font_size = (uint32_t)cb_prefs_get_int(&b->prefs, "layout.default_font_size", 16);
    out->min_font_size = (uint32_t)cb_prefs_get_int(&b->prefs, "layout.min_font_size", 6);
    const char *scheme = cb_prefs_get_string(&b->prefs, "layout.color_scheme", "light");
    if (scheme && !strcmp(scheme, "dark")) out->flags |= CB_RCFG_DARK_SCHEME;
    if (cb_prefs_get_bool(&b->prefs, "layout.forced_colors", false)) out->flags |= CB_RCFG_FORCED_COLORS;
    if (cb_prefs_get_bool(&b->prefs, "content.images.gif_enabled", true)) out->flags |= CB_RCFG_GIF_ENABLED;
    if (cb_prefs_get_bool(&b->prefs, "content.images.inline_svg", true)) out->flags |= CB_RCFG_INLINE_SVG;
    if (cb_prefs_get_bool(&b->prefs, "layout.css.border_radius", true)) out->flags |= CB_RCFG_BORDER_RADIUS;
    if (cb_prefs_get_bool(&b->prefs, "layout.css.opacity", true)) out->flags |= CB_RCFG_OPACITY;
    if (cb_prefs_get_bool(&b->prefs, "javascript.inline_handlers", true)) out->flags |= CB_RCFG_INLINE_HANDLERS;
    if (cb_prefs_get_bool(&b->prefs, "javascript.dynamic_scripts", false)) out->flags |= CB_RCFG_DYNAMIC_SCRIPTS;
    if (cb_prefs_get_bool(&b->prefs, "javascript.allow_navigation", false)) out->flags |= CB_RCFG_ALLOW_NAV;
    if (cb_prefs_get_bool(&b->prefs, "javascript.cookies.enabled", true)) out->flags |= CB_RCFG_JS_COOKIES;
    if (cb_prefs_get_bool(&b->prefs, "security.csp.enabled", true)) out->flags |= CB_RCFG_CSP_ENABLED;
    snprintf(out->user_agent, sizeof out->user_agent, "%s", cb_prefs_get_string(&b->prefs, "network.http.useragent", ""));
    snprintf(out->accept_language, sizeof out->accept_language, "%s", cb_prefs_get_string(&b->prefs, "network.http.accept_language", "en-US,en;q=0.9"));
    snprintf(out->font_sans, sizeof out->font_sans, "%s", cb_prefs_get_string(&b->prefs, "layout.font.sans", "sans-serif"));
    snprintf(out->font_serif, sizeof out->font_serif, "%s", cb_prefs_get_string(&b->prefs, "layout.font.serif", "serif"));
    snprintf(out->font_mono, sizeof out->font_mono, "%s", cb_prefs_get_string(&b->prefs, "layout.font.mono", "monospace"));
    if (b->session && url && cb_url_remote(url) && (out->flags & CB_RCFG_JS_COOKIES) && b->config.cookies) {
        cb_cookie_js_get(b->session, url, time(NULL), out->initial_cookies);
    }
}

static bool render_config_is_default(const struct cb_render_config *c) {
    uint32_t def_flags = CB_RCFG_GIF_ENABLED | CB_RCFG_INLINE_SVG | CB_RCFG_BORDER_RADIUS |
                         CB_RCFG_OPACITY | CB_RCFG_INLINE_HANDLERS | CB_RCFG_JS_COOKIES | CB_RCFG_CSP_ENABLED;
    return c->max_resources == CB_MAX_RESOURCES &&
           c->js_memory_mb == 32 && c->js_turn_ms == 100 && c->js_total_ms == 2000 &&
           c->default_font_size == 16 && c->min_font_size == 6 &&
           c->flags == def_flags &&
           c->user_agent[0] == 0 &&
           !strcmp(c->accept_language, "en-US,en;q=0.9") &&
           !strcmp(c->font_sans, "sans-serif") &&
           !strcmp(c->font_serif, "serif") &&
           !strcmp(c->font_mono, "monospace") &&
           c->initial_cookies[0] == 0;
}

static int document_kind_tab(struct browser *b, struct tab *t, int fd, const char *url, unsigned kind) {
    reset_resources_tab(t); stop_worker(&t->render); t->layout_pending = false; t->ready = false;
    t->interaction_pending = 0; t->page_focus = CB_FOCUS_NONE;
    t->anchor_pending = t->anchor_needed = false; t->hover_pending = false; t->hover_url[0] = 0;
    if (start_worker(b, &t->render, "cube-renderd")) { close(fd); return -1; }
    if (*t->policy && cb_prefs_get_bool(&b->prefs, "security.csp.enabled", true)) {
        struct cb_message policy = {.type = CB_POLICY, .fd = -1};
        snprintf(policy.text, sizeof policy.text, "%s", t->policy);
        if (cb_send(t->render.socket, &policy)) { close(fd); return -1; }
    }
    struct cb_render_config rcfg;
    build_render_config(b, url, &rcfg);
    /* Only send CB_RENDER_CONFIG when non-default so legacy test harnesses see exact IPC order. */
    if (!render_config_is_default(&rcfg)) {
        int cfd = cb_document_fd((const char *)&rcfg, sizeof rcfg);
        if (cfd < 0) { close(fd); return -1; }
        struct cb_message cm = {.type = CB_RENDER_CONFIG, .fd = cfd};
        int rc = cb_send(t->render.socket, &cm);
        close(cfd);
        if (rc) { close(fd); return -1; }
    }
    bool internal_url = !strncmp(url, "cube:", 5) || !strncmp(url, "about:", 6) || !strncmp(url, "view-source:", 12);
    t->scripts_enabled = kind < CB_DOCUMENT_PNG && !t->reader_mode && !t->view_source_mode &&
                         cb_site_scripts(b->session, url, b->config.javascript) && !internal_url;
    char *init = cb_broker_storage(b->session, url, t->policy, t->scripts_enabled && !t->error);
    bool allow_eval = cb_policy_eval_allowed(t->policy) && cb_prefs_get_bool(&b->prefs, "javascript.allow_eval", true);
    struct cb_message setup = {.type = CB_WEB_INIT,
        .a = t->scripts_enabled && !t->error && !cb_policy_opaque(t->policy),
        .b = allow_eval ? 1u : 0u,
        .c = b->config.images ? 0u : 1u,
        .fd = cb_document_fd(init, strlen(init))};
    g_free(init);
    if (setup.fd < 0 || cb_send(t->render.socket, &setup)) {
        if (setup.fd >= 0) close(setup.fd);
        close(fd); return -1;
    }
    close(setup.fd);
    t->script_loading = true; t->script_busy = false; t->script_settle = now() + 1;
    struct cb_message m = {.type = CB_DOCUMENT, .b = kind, .fd = fd};
    snprintf(m.text, sizeof(m.text), "%s", url);
    int result = cb_send(t->render.socket, &m);
    close(fd);
    if (result) return -1;
    t->ready = true; t->desired_scroll = 0; t->scroll = 0;
    t->catalog_pending = true; t->resource_deadline = now() + resource_timeout_pref(b);
    if (!t->error && strchr(url, '#')) t->anchor_needed = true;
    request_layout_tab(b, t);
    return 0;
}

static void fail_page_tab(struct browser *b, struct tab *t, const char *reason) {
    stop_worker(&t->net); t->error = true; t->busy = false;
    snprintf(t->status, sizeof(t->status), "%s", reason);
    char *safe = cb_html_escape(reason), *url = cb_html_escape(t->url);
    char *html = g_strdup_printf(
        "<html><head><title>Unable to open page</title></head>"
        "<body style='padding:52px;background:#fbfbf8;color:#20251f'>"
        "<p>CUBE BROWSER</p><h1>This page could not be opened.</h1>"
        "<p>%s</p><p>%s</p>"
        "<p>Check the address and connection, then press Ctrl+R to retry.</p>"
        "<p><a href='cube:home'>Return home</a></p></body></html>", safe, url);
    free(safe); free(url);
    int fd = cb_document_fd(html, strlen(html));
    g_free(html);
    if (fd >= 0) document_kind_tab(b, t, fd, t->url, CB_DOCUMENT_HTML);
    dirty(b);
}

static void remember_trail(struct tab *t, const char *url) {
    if (t->trail_count && t->trail_at >= 0 && !strcmp(t->trail[t->trail_at], url)) return;
    while (t->trail_count > t->trail_at + 1) free(t->trail[--t->trail_count]);
    if (t->trail_count == 128) { free(t->trail[0]); memmove(t->trail, t->trail + 1, 127 * sizeof(char *)); t->trail_count--; }
    t->trail[t->trail_count++] = strdup(url);
    t->trail_at = t->trail_count - 1;
}

static int read_local(int fd, char **html, size_t *size) {
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > 2 * 1024 * 1024) return -1;
    *size = (size_t)st.st_size;
    *html = malloc(*size + 1);
    if (!*html) return -1;
    size_t offset = 0;
    while (offset < *size) {
        ssize_t n = pread(fd, *html + offset, *size - offset, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(*html); *html = NULL; return -1; }
        offset += (size_t)n;
    }
    (*html)[*size] = 0;
    return 0;
}

static unsigned local_document_kind(const char *bytes, size_t size, const char *url) {
    if (size >= 8 && !memcmp(bytes, "\211PNG\r\n\032\n", 8)) return CB_DOCUMENT_PNG;
    if (size >= 3 && (unsigned char)bytes[0] == 0xff && (unsigned char)bytes[1] == 0xd8 && (unsigned char)bytes[2] == 0xff) return CB_DOCUMENT_JPEG;
    if (size >= 12 && !memcmp(bytes, "RIFF", 4) && !memcmp(bytes + 8, "WEBP", 4)) return CB_DOCUMENT_WEBP;
    if (size >= 6 && (!memcmp(bytes, "GIF87a", 6) || !memcmp(bytes, "GIF89a", 6))) return CB_DOCUMENT_GIF;
    char *lower = g_ascii_strdown(url, -1);
    unsigned kind = CB_DOCUMENT_HTML;
    if (g_str_has_suffix(lower, ".png")) kind = CB_DOCUMENT_PNG;
    else if (g_str_has_suffix(lower, ".jpg") || g_str_has_suffix(lower, ".jpeg")) kind = CB_DOCUMENT_JPEG;
    else if (g_str_has_suffix(lower, ".svg")) kind = CB_DOCUMENT_SVG;
    else if (g_str_has_suffix(lower, ".webp")) kind = CB_DOCUMENT_WEBP;
    else if (g_str_has_suffix(lower, ".gif")) kind = CB_DOCUMENT_GIF;
    g_free(lower);
    return kind;
}

static void save_raw_source(struct tab *t, const char *data, size_t len) {
    free(t->raw_source);
    t->raw_source = NULL; t->raw_source_len = 0;
    if (!data || !len || len > 2 * 1024 * 1024) return;
    t->raw_source = malloc(len + 1);
    if (!t->raw_source) return;
    memcpy(t->raw_source, data, len);
    t->raw_source[len] = 0;
    t->raw_source_len = len;
}

static char *build_view_source_html(const char *url, const char *source, size_t len, bool dark) {
    GString *out = g_string_sized_new(len + 1024);
    char *eurl = cb_html_escape(url ? url : "");
    g_string_append_printf(out,
        "<!doctype html><html><head><title>Source: %s</title><style>"
        "body{margin:0;padding:18px 24px;font-family:monospace;font-size:13px;line-height:1.45;background:%s;color:%s;}"
        "h1{font-family:sans-serif;font-size:15px;margin:0 0 12px;color:%s;border-bottom:1px solid %s;padding-bottom:8px;}"
        "pre{margin:0;white-space:pre-wrap;word-wrap:break-word;}"
        "</style></head><body><h1>view-source:%s</h1><pre>",
        eurl, dark ? "#14181f" : "#fafbf8", dark ? "#e4eaf0" : "#18201b",
        dark ? "#54c6a8" : "#1f6b5c", dark ? "#303845" : "#d4ddd2", eurl);
    free(eurl);
    unsigned line = 1;
    size_t i = 0;
    while (i < len) {
        g_string_append_printf(out, "%4u  ", line++);
        while (i < len && source[i] != '\n') {
            char ch = source[i++];
            if (ch == '&') g_string_append(out, "&amp;");
            else if (ch == '<') g_string_append(out, "&lt;");
            else if (ch == '>') g_string_append(out, "&gt;");
            else if (ch != '\r') g_string_append_c(out, ch);
        }
        if (i < len && source[i] == '\n') i++;
        g_string_append_c(out, '\n');
    }
    g_string_append(out, "</pre></body></html>");
    return g_string_free(out, FALSE);
}

static char *build_reader_html(const struct browser *b, const struct tab *t) {
    if (!t->raw_source || !t->raw_source_len) return NULL;
    int64_t width = cb_prefs_get_int(&b->prefs, "browser.ui.reader_width_px", 740);
    bool dark = is_dark_ui(b) || !strcmp(cb_prefs_get_string(&b->prefs, "layout.color_scheme", "light"), "dark");
    GString *body = g_string_sized_new(t->raw_source_len);
    const char *s = t->raw_source, *end = s + t->raw_source_len;
    int skip_depth = 0;
    bool in_p = false;
    while (s < end) {
        if (*s == '<') {
            if (end - s >= 4 && !strncmp(s, "<!--", 4)) {
                const char *close = strstr(s + 4, "-->");
                s = close ? close + 3 : end;
                continue;
            }
            const char *gt = memchr(s, '>', (size_t)(end - s));
            if (!gt) break;
            bool closing = (s + 1 < gt && s[1] == '/');
            const char *tn = s + (closing ? 2 : 1);
            char tag[24]; size_t ti = 0;
            while (tn < gt && isalnum((unsigned char)*tn) && ti < sizeof(tag) - 1)
                tag[ti++] = (char)tolower((unsigned char)*tn++);
            tag[ti] = 0;
            if (!strcmp(tag, "script") || !strcmp(tag, "style") || !strcmp(tag, "nav") ||
                !strcmp(tag, "footer") || !strcmp(tag, "aside") || !strcmp(tag, "noscript") || !strcmp(tag, "svg")) {
                if (closing) { if (skip_depth > 0) skip_depth--; }
                else if (*(gt - 1) != '/') skip_depth++;
            } else if (!skip_depth) {
                if (!strcmp(tag, "h1") || !strcmp(tag, "h2") || !strcmp(tag, "h3") ||
                    !strcmp(tag, "p") || !strcmp(tag, "blockquote") || !strcmp(tag, "li") ||
                    !strcmp(tag, "ul") || !strcmp(tag, "ol") || !strcmp(tag, "pre") || !strcmp(tag, "code")) {
                    if (in_p && !closing && (!strcmp(tag, "p") || tag[0] == 'h')) { g_string_append(body, "</p>"); in_p = false; }
                    g_string_append_printf(body, "<%s%s>", closing ? "/" : "", tag);
                } else if (!strcmp(tag, "br")) {
                    g_string_append(body, "<br>");
                }
            }
            s = gt + 1;
            continue;
        }
        const char *next = memchr(s, '<', (size_t)(end - s));
        if (!next) next = end;
        if (!skip_depth) {
            bool has_nonws = false;
            for (const char *p = s; p < next; p++) if (!isspace((unsigned char)*p)) { has_nonws = true; break; }
            if (has_nonws) g_string_append_len(body, s, (gssize)(next - s));
        }
        s = next;
    }
    char *etitle = cb_html_escape(*t->title ? t->title : t->url);
    char *eurl = cb_html_escape(t->url);
    char *doc = g_strdup_printf(
        "<!doctype html><html><head><title>Reader: %s</title><style>"
        "body{margin:0;padding:42px 24px;background:%s;color:%s;font-family:serif;font-size:19px;line-height:1.65;}"
        "article{max-width:%lldpx;margin:0 auto;}"
        "h1{font-family:sans-serif;font-size:32px;line-height:1.25;margin:0 0 8px;}"
        ".meta{font-family:sans-serif;font-size:13px;color:%s;margin:0 0 28px;border-bottom:1px solid %s;padding-bottom:14px;}"
        "h2,h3{font-family:sans-serif;margin:24px 0 10px;}p{margin:14px 0;}"
        "blockquote{border-left:3px solid %s;margin:16px 0;padding-left:16px;color:%s;}"
        "pre,code{font-family:monospace;font-size:14px;background:%s;padding:2px 5px;}"
        "</style></head><body><article><h1>%s</h1><p class='meta'>Reader Mode · %s · Press Ctrl+Alt+R to exit</p>%s</article></body></html>",
        etitle, dark ? "#181a1d" : "#fbfaf5", dark ? "#e5e3dc" : "#1f1d18",
        (long long)width, dark ? "#9aa0a6" : "#666258", dark ? "#30343b" : "#dedad0",
        dark ? "#54c6a8" : "#256357", dark ? "#b7bcc2" : "#4a463d", dark ? "#242830" : "#f0ede4",
        etitle, eurl, body->str);
    free(etitle); free(eurl);
    g_string_free(body, TRUE);
    return doc;
}

static void navigate_tab(struct browser *b, struct tab *t, const char *input, bool history, bool from_page, const char *body, bool form) {
    char url[4096];
    if (cb_url_input(input, b->config.search_engine, url, sizeof(url))) {
        snprintf(t->status, sizeof(t->status), "Enter an HTTP(S) address, a local file, or a search.");
        dirty(b); return;
    }
    if (from_page && cb_url_remote(t->url) && !cb_url_remote(url) && !(t->error && !strcmp(url, "cube:home"))) {
        snprintf(t->status, sizeof(t->status), "Web pages cannot open local files or browser pages.");
        dirty(b); return;
    }
    if (!strcmp(url, "cube:settings")) {
        if (!*t->url) navigate_tab(b, t, "cube:home", true, false, NULL, false);
        if (t == T(b)) panel_open(b, 1);
        return;
    }
    if (!strcmp(url, "cube:downloads")) {
        if (!*t->url) navigate_tab(b, t, "cube:home", true, false, NULL, false);
        if (t == T(b)) panel_open(b, 3);
        return;
    }
    if (!strcmp(url, "cube:history-clear")) return;

    /* Same-document fragment navigation */
    if (t->ready && !t->error && strcmp(url, "about:config") != 0 &&
        (strcmp(url, t->url) || (from_page && strchr(url, '#'))) && cb_url_same_document(t->url, url)) {
        if (t == T(b)) blur_page(b);
        snprintf(t->url, sizeof(t->url), "%s", url);
        snprintf(t->address, sizeof(t->address), "%s", url);
        if (t == T(b)) { b->address_focus = b->find_focus = b->find_visible = false; b->notice[0] = 0; }
        t->bookmarked = cb_bookmark_contains(url) == 1;
        if (history) remember_trail(t, url);
        t->anchor_needed = true;
        page_status_tab(b, t);
        dirty(b);
        return;
    }

    char source[4096], form_policy[CB_POLICY_LIMIT];
    snprintf(source, sizeof source, "%s", from_page ? t->url : url);
    snprintf(form_policy, sizeof form_policy, "%s", form ? t->policy : "");

    reset_resources_tab(t); stop_worker(&t->net); stop_worker(&t->render); free_frame_tab(t);
    t->interaction_pending = 0; t->page_focus = CB_FOCUS_NONE;
    t->anchor_pending = t->anchor_needed = false;
    t->hover_pending = false; t->hover_url[0] = 0;
    t->ready = false; t->layout_pending = false; t->error = false; t->busy = true;
    t->history_saved = false; t->http_status = 0; t->console_count = 0;
    t->policy[0] = 0; t->policy_received = false;
    t->reader_mode = false;
    t->view_source_mode = g_str_has_prefix(url, "view-source:");
    if (t == T(b)) {
        b->notice[0] = 0; b->panel = 0; b->ctx_open = false;
        b->address_focus = false; b->select_all = false;
        b->find_visible = false; b->find_focus = false;
        b->suggestion_count = 0; b->suggestion_selected = -1;
    }
    snprintf(t->url, sizeof(t->url), "%s", url);
    snprintf(t->address, sizeof(t->address), "%s", url);
    if (t == T(b)) b->cursor = strlen(t->address);
    t->desired_scroll = 0; t->find_y = -1; t->find_index = 0; t->find_matches = 0;
    snprintf(t->status, sizeof(t->status), "Opening %.500s", url);
    snprintf(t->title, sizeof(t->title), "Loading…");
    if (history) remember_trail(t, url);
    t->bookmarked = cb_bookmark_contains(url) == 1;

    /* Interactive about:config in window mode */
    if (!strcmp(url, "about:config") && !b->headless) {
        t->busy = false; t->ready = true;
        snprintf(t->title, sizeof(t->title), "about:config — Advanced Preferences");
        if (t == T(b)) {
            cb_config_ui_open(&b->config_ui, &b->prefs);
            if (b->window) cb_window_title(b->window, t->title);
        }
        page_status_tab(b, t);
        dirty(b);
        return;
    }
    if (t == T(b)) cb_config_ui_close(&b->config_ui);

    int fd = -1;
    unsigned document_type = CB_DOCUMENT_HTML;
    if (!strcmp(url, "about:config")) {
        char *h = cb_prefs_html(&b->prefs, NULL, false);
        if (h) { save_raw_source(t, h, strlen(h)); fd = cb_document_fd(h, strlen(h)); free(h); }
    } else if (!strcmp(url, "about:blank")) {
        save_raw_source(t, cb_blank, strlen(cb_blank));
        fd = cb_document_fd(cb_blank, strlen(cb_blank));
    } else if (!strcmp(url, "cube:home")) {
        const char *doc = b->private_mode ? cb_private_home : cb_home;
        save_raw_source(t, doc, strlen(doc));
        fd = cb_document_fd(doc, strlen(doc));
    } else if (!strcmp(url, "cube:about")) {
        save_raw_source(t, cb_about, strlen(cb_about));
        fd = cb_document_fd(cb_about, strlen(cb_about));
    } else if (!strcmp(url, "cube:shortcuts")) {
        save_raw_source(t, cb_shortcuts, strlen(cb_shortcuts));
        fd = cb_document_fd(cb_shortcuts, strlen(cb_shortcuts));
    } else if (!strcmp(url, "cube:bookmarks")) {
        char *h = cb_bookmarks_html();
        if (h) { save_raw_source(t, h, strlen(h)); fd = cb_document_fd(h, strlen(h)); free(h); }
    } else if (!strcmp(url, "cube:history")) {
        char *h = b->private_mode ? strdup(cb_private_history) : cb_history_html();
        if (h) { save_raw_source(t, h, strlen(h)); fd = cb_document_fd(h, strlen(h)); free(h); }
    } else if (g_str_has_prefix(url, "view-source:")) {
        const char *inner = url + 12;
        if (g_str_has_prefix(inner, "file:///")) {
            char *path = g_filename_from_uri(inner, NULL, NULL);
            int file = path ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK) : -1;
            g_free(path);
            char *raw = NULL; size_t size = 0;
            if (file < 0 || read_local(file, &raw, &size)) {
                if (file >= 0) close(file);
                fail_page_tab(b, t, "Cannot read local source file."); return;
            }
            close(file);
            char *vh = build_view_source_html(inner, raw, size, is_dark_ui(b));
            free(raw);
            if (vh) { fd = cb_document_fd(vh, strlen(vh)); g_free(vh); }
        } else if (cb_url_remote(inner)) {
            if (b->config.https_only && !g_str_has_prefix(inner, "https://")) {
                fail_page_tab(b, t, "HTTPS-only mode blocked this HTTP address."); return;
            }
            struct cb_http_job *job = cb_broker_new(inner, inner, NULL, "", 0, true, NULL);
            if (network_start(b, &t->net, job, NULL)) { fail_page_tab(b, t, "Could not start the network request."); return; }
            dirty(b); return;
        } else {
            fail_page_tab(b, t, "view-source: requires an HTTP(S) or file:/// URL."); return;
        }
    } else if (g_str_has_prefix(url, "file:///")) {
        char *path = g_filename_from_uri(url, NULL, NULL);
        int file = path ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK) : -1;
        g_free(path);
        char *html = NULL; size_t size = 0;
        if (file < 0 || read_local(file, &html, &size)) {
            if (file >= 0) close(file);
            fail_page_tab(b, t, "Cannot read this local document (maximum 2 MiB; symlinks are not followed)."); return;
        }
        close(file);
        document_type = local_document_kind(html, size, url);
        if (document_type == CB_DOCUMENT_HTML || document_type == CB_DOCUMENT_TEXT) save_raw_source(t, html, size);
        fd = cb_document_fd(html, size);
        free(html);
    } else if (cb_url_remote(url)) {
        if (b->config.https_only && !g_str_has_prefix(url, "https://")) {
            fail_page_tab(b, t, "HTTPS-only mode blocked this HTTP address. Change it in Settings > Advanced to allow HTTP."); return;
        }
        struct cb_http_job *job = cb_broker_new(url, source, form ? source : NULL, form_policy, form ? CB_POLICY_FORM : 0, true, body);
        if (network_start(b, &t->net, job, from_page ? source : NULL)) { fail_page_tab(b, t, "Could not start the network request."); return; }
        dirty(b); return;
    }
    if (fd < 0 || document_kind_tab(b, t, fd, url, document_type))
        fail_page_tab(b, t, "Could not prepare this document.");
    dirty(b);
}
static void navigate(struct browser *b, const char *input, bool history, bool from_page) {
    navigate_tab(b, T(b), input, history, from_page, NULL, false);
}

static void toggle_view_source(struct browser *b) {
    struct tab *t = T(b);
    if (t->view_source_mode && g_str_has_prefix(t->url, "view-source:")) {
        char orig[4096]; snprintf(orig, sizeof orig, "%s", t->url + 12);
        navigate(b, orig, true, false);
        return;
    }
    if (!t->raw_source || !t->raw_source_len) {
        if (cb_url_remote(t->url) || g_str_has_prefix(t->url, "file:///")) {
            char vs[4096]; snprintf(vs, sizeof vs, "view-source:%.4080s", t->url);
            navigate(b, vs, true, false);
        } else notice(b, "No HTML source available for this page.");
        return;
    }
    char *vh = build_view_source_html(t->url, t->raw_source, t->raw_source_len, is_dark_ui(b));
    if (!vh) return;
    t->view_source_mode = true; t->reader_mode = false;
    int fd = cb_document_fd(vh, strlen(vh)); g_free(vh);
    if (fd >= 0) document_kind_tab(b, t, fd, t->url, CB_DOCUMENT_HTML);
    page_status(b); dirty(b);
}

static void toggle_reader_mode(struct browser *b) {
    struct tab *t = T(b);
    if (!strcmp(t->url, "about:config")) return;
    if (t->reader_mode) {
        t->reader_mode = false;
        if (t->raw_source && t->raw_source_len) {
            int fd = cb_document_fd(t->raw_source, t->raw_source_len);
            if (fd >= 0) document_kind_tab(b, t, fd, t->url, CB_DOCUMENT_HTML);
        } else navigate(b, t->url, false, false);
        page_status(b); dirty(b);
        return;
    }
    if (!t->raw_source || !t->raw_source_len) { notice(b, "Reader Mode requires an HTML page."); return; }
    char *rh = build_reader_html(b, t);
    if (!rh) { notice(b, "Could not prepare Reader Mode."); return; }
    t->reader_mode = true; t->view_source_mode = false;
    int fd = cb_document_fd(rh, strlen(rh)); g_free(rh);
    if (fd >= 0) document_kind_tab(b, t, fd, t->url, CB_DOCUMENT_HTML);
    page_status(b); dirty(b);
}

static void go(struct browser *b, int direction) {
    struct tab *t = T(b);
    int i = t->trail_at + direction;
    if (i < 0 || i >= t->trail_count) return;
    t->trail_at = i;
    char url[4096]; snprintf(url, sizeof(url), "%s", t->trail[i]);
    navigate(b, url, false, false);
}

static void new_window(struct browser *b, bool private_mode) {
    pid_t p = fork();
    if (p == 0) {
        if (fork() != 0) _exit(0);
        setsid(); close_range(3, ~0U, 0);
        if (private_mode) execl(b->executable, "cube-browser", "--private", "cube:home", (char *)NULL);
        else execl(b->executable, "cube-browser", "cube:home", (char *)NULL);
        _exit(127);
    }
    if (p > 0) while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {}
}

static void switch_tab(struct browser *b, unsigned idx) {
    if (idx >= b->tab_count || idx == b->active_tab) return;
    b->active_tab = idx;
    b->panel = 0; b->ctx_open = false;
    b->address_focus = false; b->find_focus = false; b->select_all = false;
    b->suggestion_count = 0; b->suggestion_selected = -1;
    struct tab *t = T(b);
    if (!strcmp(t->url, "about:config") && !b->headless) cb_config_ui_open(&b->config_ui, &b->prefs);
    else cb_config_ui_close(&b->config_ui);
    if (b->window) cb_window_title(b->window, t->title);
    if (t->ready && (t->layout_w != b->w || t->layout_h != b->view_h)) request_layout(b);
    page_status(b);
    dirty(b);
}

static void open_new_tab_url(struct browser *b, const char *url, bool focus_addr) {
    if (!cb_prefs_get_bool(&b->prefs, "browser.tabs.in_window", true)) {
        new_window(b, b->private_mode);
        return;
    }
    unsigned max_tabs = (unsigned)cb_prefs_get_int(&b->prefs, "browser.tabs.max", 16);
    if (max_tabs > MAX_TABS) max_tabs = MAX_TABS;
    if (b->tab_count >= max_tabs) { notice(b, "Maximum open tabs reached (adjust browser.tabs.max in about:config)."); return; }
    struct tab *t = tab_new();
    if (!t) return;
    b->tabs[b->tab_count] = t;
    b->active_tab = b->tab_count++;
    navigate_tab(b, t, url && *url ? url : "cube:home", true, false, NULL, false);
    if (focus_addr) {
        b->address_focus = true; b->select_all = true; b->cursor = strlen(t->address);
    }
    dirty(b);
}

static void close_tab(struct browser *b, unsigned idx) {
    if (idx >= b->tab_count) return;
    struct tab *closing = b->tabs[idx];
    if (*closing->url && strcmp(closing->url, "cube:home") != 0 && strcmp(closing->url, "about:blank") != 0) {
        if (b->closed_tab_count == MAX_CLOSED_TABS) {
            memmove(b->closed_tabs, b->closed_tabs + 1, (MAX_CLOSED_TABS - 1) * sizeof(b->closed_tabs[0]));
            b->closed_tab_count--;
        }
        snprintf(b->closed_tabs[b->closed_tab_count++], sizeof(b->closed_tabs[0]), "%s", closing->url);
    }
    if (b->tab_count == 1) {
        if (cb_prefs_get_bool(&b->prefs, "browser.tabs.close_window_with_last_tab", true)) {
            if (b->window) cb_window_close(b->window);
            return;
        }
        navigate(b, "cube:home", true, false);
        return;
    }
    tab_free(closing);
    for (unsigned i = idx; i + 1 < b->tab_count; i++) b->tabs[i] = b->tabs[i + 1];
    b->tab_count--;
    b->tabs[b->tab_count] = NULL;
    if (b->active_tab >= b->tab_count) b->active_tab = b->tab_count - 1;
    else if (idx < b->active_tab) b->active_tab--;
    struct tab *cur = T(b);
    if (!strcmp(cur->url, "about:config") && !b->headless) cb_config_ui_open(&b->config_ui, &b->prefs);
    else cb_config_ui_close(&b->config_ui);
    if (b->window) cb_window_title(b->window, cur->title);
    if (cur->ready && (cur->layout_w != b->w || cur->layout_h != b->view_h)) request_layout(b);
    dirty(b);
}

static void reopen_closed_tab(struct browser *b) {
    if (!b->closed_tab_count) { notice(b, "No recently closed tabs."); return; }
    char url[4096];
    snprintf(url, sizeof url, "%s", b->closed_tabs[--b->closed_tab_count]);
    open_new_tab_url(b, url, false);
}

static void new_tab(struct browser *b) { open_new_tab_url(b, "cube:home", true); }

static void bookmark_toggle(struct browser *b) {
    struct tab *t = T(b);
    if (b->private_mode) { notice(b, "Bookmarks are read-only in a private window."); return; }
    if (!cb_url_remote(t->url) && !g_str_has_prefix(t->url, "file:///")) {
        notice(b, "Open a website or local document to bookmark it."); return;
    }
    int exists = cb_bookmark_contains(t->url);
    if (exists < 0) { notice(b, "Could not read bookmarks."); return; }
    int result = exists ? cb_bookmark_remove(t->url, false) : cb_bookmark_add(t->url, t->title, false);
    if (result) { notice(b, "Could not save bookmark."); return; }
    t->bookmarked = !exists;
    refresh_bookmarks_cache(b, true);
    notice(b, exists ? "Bookmark removed" : "Page bookmarked · Ctrl+Shift+B opens bookmarks");
}

static void find_step(struct browser *b, bool backward) {
    struct tab *t = T(b);
    if (!*t->find || !t->ready || t->render.socket < 0) return;
    uint32_t start_y = backward
        ? (t->find_y > 0 ? (uint32_t)fmax(0, t->find_y - 1) : (uint32_t)fmin(t->page_h + 1, 10000000))
        : (uint32_t)fmax(0, t->find_y + 1);
    struct cb_message m = {.type = CB_FIND, .fd = -1, .a = start_y, .b = backward ? 1u : 0u};
    snprintf(m.text, sizeof(m.text), "%s", t->find);
    cb_send(t->render.socket, &m);
}
static void find_next(struct browser *b) { find_step(b, false); }

static bool worker_readable(const struct worker *w) {
    if (w->socket < 0) return false;
    struct pollfd p = {w->socket, POLLIN, 0};
    return poll(&p, 1, 0) > 0;
}

static void page_navigate_tab(struct browser *b, struct tab *t, const char *url) {
    if (!strcmp(url, "cube:history-clear") && !strcmp(t->url, "cube:history")) {
        if (b->private_mode) { notice(b, "Private windows never access saved history."); return; }
        if (cb_history_clear()) notice(b, "Could not clear history.");
        else navigate_tab(b, t, "cube:history", false, false, NULL, false);
    } else navigate_tab(b, t, url, true, true, NULL, false);
}

static void interaction_result_tab(struct browser *b, struct tab *t, const struct cb_message *m) {
    if ((m->fd >= 0 && m->a != CB_INTERACTION_POST) || !t->interaction_pending || m->a > CB_INTERACTION_POST || m->b > CB_FOCUS_CONTROL ||
        (m->c != UINT32_MAX && m->c > 10000000) || strlen(m->text) >= 4096) {
        renderer_failed_tab(b, t, "Invalid interaction response. Reload to try again."); return;
    }
    unsigned permissions = t->interaction_permissions[t->interaction_head];
    if ((m->a == CB_INTERACTION_NAVIGATE && !(permissions & 1)) ||
        ((m->a == CB_INTERACTION_SUBMIT || m->a == CB_INTERACTION_POST) && !(permissions & 2)) ||
        (m->a == CB_INTERACTION_COPY && !(permissions & 4))) {
        renderer_failed_tab(b, t, "Renderer returned an action without a matching user input."); return;
    }
    t->interaction_head = (t->interaction_head + 1) % 128; t->interaction_pending--; t->page_focus = m->b;
    if (m->a == CB_INTERACTION_NAVIGATE) { if (*m->text) page_navigate_tab(b, t, m->text); return; }
    if (m->a == CB_INTERACTION_SUBMIT || m->a == CB_INTERACTION_POST) {
        char url[4096];
        if (!cb_url_remote(t->url) || !cb_url_remote(m->text) ||
            cb_url_input(m->text, b->config.search_engine, url, sizeof(url)) ||
            (!g_ascii_strncasecmp(t->url, "https:", 6) && g_ascii_strncasecmp(url, "https:", 6))) {
            notice(b, "Form submission refused: a valid HTTP(S) destination without credentials is required; HTTPS cannot downgrade."); return;
        }
        if (cb_prefs_get_bool(&b->prefs, "security.csp.enabled", true) && !cb_policy_allows(t->policy, t->url, url, CB_POLICY_FORM, 0)) {
            notice(b, "Content Security Policy blocked this form submission."); return;
        }
        char *body = NULL; size_t size = 0;
        if (m->a == CB_INTERACTION_POST && (m->fd < 0 || cb_read_document(m->fd, &body, &size) || size > CB_POST_LIMIT || strlen(body) != size)) {
            free(body); renderer_failed_tab(b, t, "Invalid POST body from renderer."); return;
        }
        if (body) for (size_t i = 0; i < size; i++) if ((unsigned char)body[i] < 32 || (unsigned char)body[i] > 126) {
            free(body); renderer_failed_tab(b, t, "Invalid POST encoding."); return;
        }
        t->ready = false;
        navigate_tab(b, t, url, true, true, body, true);
        if (body) { memset(body, 0, size); free(body); }
        return;
    }
    if (m->a == CB_INTERACTION_NOTICE) notice(b, m->text);
    else if (m->a == CB_INTERACTION_COPY && b->window) cb_window_copy(b->window, m->text);
    else if (m->a == CB_INTERACTION_UPDATE) { if (t == T(b)) b->notice[0] = 0; page_status_tab(b, t); }
    if (m->a != CB_INTERACTION_NONE) {
        if (m->b && m->c != UINT32_MAX && !b->address_focus && !b->find_focus) {
            if (m->c < t->desired_scroll || m->c > t->desired_scroll + b->view_h - 60 * b->scale)
                t->desired_scroll = fmax(0, m->c - 40 * b->scale);
        }
        request_layout_tab(b, t);
    }
}

static void resource_catalog_entry(struct browser *b, struct tab *t, const struct cb_message *m) {
    unsigned limit = max_resources_pref(b);
    bool dynamic = m->c == 1 && !t->catalog_pending && t->scripts_enabled && m->b == CB_POLICY_IMAGE;
    if (m->fd >= 0 || (!dynamic && (!t->catalog_pending || m->c)) || m->a != t->resource_count || m->a >= limit || m->b < 1 || m->b > 3) {
        renderer_failed_tab(b, t, "Invalid page resource list. Reload to try again."); return;
    }
    if (dynamic && !resources_loading_tab(t)) t->resource_deadline = now() + resource_timeout_pref(b);
    struct resource *r = &t->resources[t->resource_count++];
    r->kind = m->b; r->worker.socket = -1;
    bool csp_ok = !cb_prefs_get_bool(&b->prefs, "security.csp.enabled", true) || cb_policy_allows(t->policy, t->url, m->text, m->b, 0);
    bool mixed_ok = !cb_prefs_get_bool(&b->prefs, "security.mixed_content.block", true) ||
                    !g_str_has_prefix(t->url, "https://") || g_str_has_prefix(m->text, "https://");
    if (!cb_url_remote(t->url) || !cb_url_remote(m->text) ||
        cb_url_input(m->text, b->config.search_engine, r->url, sizeof(r->url)) ||
        (!t->scripts_enabled && m->b == 3) || (!b->config.images && m->b == 2) || !csp_ok || !mixed_ok)
        r->state = RESOURCE_FAILED;
    else r->state = RESOURCE_QUEUED;
}

static void resources_pump_tab(struct browser *b, struct tab *t) {
    double current = now(); bool expired = current >= t->resource_deadline, timed_out = false;
    if (expired && t->catalog_pending) {
        renderer_failed_tab(b, t, "Page resource discovery exceeded its time limit. Reload to try again."); return;
    }
    for (unsigned i = 0; i < t->resource_count; i++) {
        struct resource *r = &t->resources[i];
        if (r->state == RESOURCE_APPLYING && current >= r->apply_deadline) {
            renderer_failed_tab(b, t, "Page rendering exceeded its time limit. Reload to try again."); return;
        }
        if (expired && (r->state == RESOURCE_QUEUED || r->state == RESOURCE_FETCHING)) {
            if (r->state == RESOURCE_FETCHING) stop_worker(&r->worker);
            r->state = RESOURCE_FAILED; timed_out = true;
        }
    }
    if (timed_out) { page_status_tab(b, t); dirty(b); }
    for (unsigned i = 0; i < t->resource_count; i++) {
        struct resource *r = &t->resources[i];
        if (r->state != RESOURCE_FETCHING || !worker_readable(&r->worker)) continue;
        struct cb_message m;
        int received = network_read(b, t, &r->worker, &m);
        if (!received && r->worker.socket >= 0) continue;
        stop_worker(&r->worker);
        r->state = RESOURCE_FAILED;
        if (received == 1) {
            char *mime = strchr(m.text, '\n'); struct stat st;
            if (m.type == CB_DOCUMENT && m.fd >= 0 && m.b == r->kind && m.a >= 200 && m.a < 300 && mime &&
                strlen(mime + 1) < 128 && !fstat(m.fd, &st) && st.st_size >= 0 && st.st_size <= 2 * 1024 * 1024 &&
                (size_t)st.st_size <= 32u * 1024u * 1024u - t->resource_bytes) {
                struct cb_message data = {.type = CB_RESOURCE_DATA, .fd = m.fd, .a = i, .b = r->kind};
                snprintf(data.text, sizeof(data.text), "%s", mime + 1);
                if (t->render.socket >= 0 && !cb_send(t->render.socket, &data)) {
                    r->state = RESOURCE_APPLYING; r->notified = true;
                    r->apply_deadline = now() + resource_timeout_pref(b);
                    t->resource_bytes += (size_t)st.st_size;
                }
            }
            if (m.fd >= 0) close(m.fd);
        }
        page_status_tab(b, t); dirty(b);
    }
    unsigned active = 0; bool launch_failed = false;
    for (unsigned i = 0; i < t->resource_count; i++) active += t->resources[i].state == RESOURCE_FETCHING;
    for (unsigned i = 0; i < t->resource_count && active < 3; i++) {
        struct resource *r = &t->resources[i];
        if (r->state != RESOURCE_QUEUED) continue;
        if (t->resource_bytes >= 32u * 1024u * 1024u ||
            network_start(b, &r->worker, cb_broker_new(r->url, t->url, t->url, t->policy, r->kind, false, NULL), t->url)) {
            r->state = RESOURCE_FAILED; launch_failed = true; continue;
        }
        r->state = RESOURCE_FETCHING; active++;
    }
    for (unsigned i = 0; i < t->resource_count; i++) {
        struct resource *r = &t->resources[i];
        if (r->state == RESOURCE_FAILED && !r->notified && t->render.socket >= 0) {
            struct cb_message failed = {.type = CB_RESOURCE_DATA, .a = i, .b = r->kind, .c = 1, .fd = -1};
            if (!cb_send(t->render.socket, &failed)) {
                r->state = RESOURCE_APPLYING; r->notified = true;
                r->apply_deadline = now() + resource_timeout_pref(b);
            }
        }
    }
    if (launch_failed) { page_status_tab(b, t); dirty(b); }
}

static void console_add_tab(struct browser *b, struct tab *t, const char *message) {
    if (b->print_console) fprintf(stderr, "console: %s\n", message);
    unsigned at = t->console_count++ % 128;
    utf8_copy(t->console[at], sizeof t->console[at], message);
}

static void web_request_tab(struct browser *b, struct tab *t, const struct cb_message *m) {
    if (m->fd >= 0 || !m->a || m->b > 1 || m->c || !t->scripts_enabled) {
        renderer_failed_tab(b, t, "Invalid script request."); return;
    }
    unsigned slot = 32;
    for (unsigned i = 0; i < 32; i++) {
        if (t->web[i].state && t->web[i].id == m->a) { renderer_failed_tab(b, t, "Duplicate script request."); return; }
        if (!t->web[i].state) slot = i;
    }
    char url[4096];
    bool csp_ok = !cb_prefs_get_bool(&b->prefs, "security.csp.enabled", true) || cb_policy_allows(t->policy, t->url, m->text, CB_POLICY_CONNECT, 0);
    if (slot == 32 || !cb_url_remote(t->url) || cb_url_input(m->text, b->config.search_engine, url, sizeof url) || !csp_ok) {
        struct cb_message result = {.type = CB_WEB_RESPONSE, .a = m->a, .fd = -1};
        cb_send(t->render.socket, &result); return;
    }
    memset(&t->web[slot], 0, sizeof t->web[slot]);
    t->web[slot].worker.socket = -1;
    t->web[slot].state = 1; t->web[slot].id = m->a; t->web[slot].credentials = m->b;
    strcpy(t->web[slot].method, "GET");
    strcpy(t->web[slot].url, url);
}

static void web_request_body_tab(struct browser *b, struct tab *t, const struct cb_message *m) {
    if (m->fd < 0 || !m->a || !t->scripts_enabled) {
        renderer_failed_tab(b, t, "Invalid extended script fetch."); return;
    }
    char *raw = NULL; size_t sz = 0;
    if (cb_read_document(m->fd, &raw, &sz) || sz != sizeof(struct cb_web_fetch_req)) {
        free(raw); renderer_failed_tab(b, t, "Invalid fetch payload."); return;
    }
    const struct cb_web_fetch_req *req = (const struct cb_web_fetch_req *)raw;
    if (req->version != 1 || req->id != m->a || req->credentials > 1 || req->body_len > 16384 ||
        !memchr(req->method, 0, sizeof req->method) || !memchr(req->url, 0, sizeof req->url) ||
        !memchr(req->content_type, 0, sizeof req->content_type) || !memchr(req->extra_headers, 0, sizeof req->extra_headers)) {
        free(raw); renderer_failed_tab(b, t, "Malformed fetch payload."); return;
    }
    unsigned slot = 32;
    for (unsigned i = 0; i < 32; i++) {
        if (t->web[i].state && t->web[i].id == m->a) { free(raw); renderer_failed_tab(b, t, "Duplicate script request."); return; }
        if (!t->web[i].state) slot = i;
    }
    char url[4096];
    bool csp_ok = !cb_prefs_get_bool(&b->prefs, "security.csp.enabled", true) || cb_policy_allows(t->policy, t->url, req->url, CB_POLICY_CONNECT, 0);
    if (slot == 32 || !cb_url_remote(t->url) || cb_url_input(req->url, b->config.search_engine, url, sizeof url) || !csp_ok) {
        free(raw);
        struct cb_message result = {.type = CB_WEB_RESPONSE, .a = m->a, .fd = -1};
        cb_send(t->render.socket, &result); return;
    }
    memset(&t->web[slot], 0, sizeof t->web[slot]);
    t->web[slot].worker.socket = -1;
    t->web[slot].state = 1; t->web[slot].id = m->a; t->web[slot].credentials = req->credentials;
    snprintf(t->web[slot].method, sizeof t->web[slot].method, "%s", *req->method ? req->method : "GET");
    snprintf(t->web[slot].url, sizeof t->web[slot].url, "%s", url);
    snprintf(t->web[slot].content_type, sizeof t->web[slot].content_type, "%s", req->content_type);
    snprintf(t->web[slot].extra_headers, sizeof t->web[slot].extra_headers, "%s", req->extra_headers);
    if (req->body_len > 0) {
        t->web[slot].body = malloc(req->body_len + 1);
        if (t->web[slot].body) {
            memcpy(t->web[slot].body, req->body, req->body_len);
            t->web[slot].body[req->body_len] = 0;
            t->web[slot].body_len = req->body_len;
        }
    }
    free(raw);
}

static void web_pump_tab(struct browser *b, struct tab *t) {
    unsigned active = 0;
    for (unsigned i = 0; i < 32; i++) {
        struct web_request *r = &t->web[i];
        if (r->state != 2) continue;
        if (!worker_readable(&r->worker)) { active++; continue; }
        struct cb_message m = {.fd = -1};
        int result = network_read(b, t, &r->worker, &m);
        if (!result) { active++; continue; }
        struct cb_message out = {.type = CB_WEB_RESPONSE, .a = r->id, .fd = -1};
        if (result == 1 && m.type == CB_DOCUMENT && m.fd >= 0) {
            out.fd = m.fd; out.b = m.a;
            char *mime = strchr(m.text, '\n'); if (mime) *mime = 0;
            snprintf(out.text, sizeof out.text, "%.4095s", m.text);
        } else {
            if (m.fd >= 0) close(m.fd);
            console_add_tab(b, t, result == 1 ? m.text : "Fetch worker stopped");
        }
        stop_worker(&r->worker); free(r->body); r->body = NULL; r->state = 0;
        if (t->render.socket >= 0) cb_send(t->render.socket, &out);
        if (out.fd >= 0) close(out.fd);
    }
    for (unsigned i = 0; i < 32 && active < 3; i++) {
        struct web_request *r = &t->web[i];
        if (r->state != 1) continue;
        struct cb_http_job *job = cb_broker_new(r->url, t->url, t->url, t->policy, 4, false, r->body);
        if (job) {
            job->credentials = r->credentials;
            if (*r->method) snprintf(job->request.method, sizeof job->request.method, "%s", r->method);
            if (*r->content_type) snprintf(job->request.content_type, sizeof job->request.content_type, "%s", r->content_type);
            if (*r->extra_headers) snprintf(job->request.extra_headers, sizeof job->request.extra_headers, "%s", r->extra_headers);
            if (r->body && r->body_len) job->request.post = 1;
        }
        if (network_start(b, &r->worker, job, t->url)) {
            struct cb_message out = {.type = CB_WEB_RESPONSE, .a = r->id, .fd = -1};
            cb_send(t->render.socket, &out);
            free(r->body); r->body = NULL; r->state = 0;
        } else { r->state = 2; active++; }
    }
}

static void web_cancel_tab(struct browser *b, struct tab *t, const struct cb_message *m) {
    if (m->fd >= 0 || !m->a || m->b || m->c || *m->text || !t->scripts_enabled) {
        renderer_failed_tab(b, t, "Invalid fetch cancellation."); return;
    }
    for (unsigned i = 0; i < 32; i++) {
        struct web_request *r = &t->web[i];
        if (r->state && r->id == m->a) {
            if (r->state == 2) stop_worker(&r->worker);
            free(r->body); r->body = NULL; r->state = 0; return;
        }
    }
}

static void storage_write_tab(struct browser *b, struct tab *t, const struct cb_message *m) {
    char *data = NULL; size_t size = 0;
    if (m->fd < 0 || m->a || m->b || m->c || *m->text || cb_read_document(m->fd, &data, &size) || size != sizeof(struct cb_storage_write)) {
        free(data); renderer_failed_tab(b, t, "Invalid storage request."); return;
    }
    if (!cb_url_remote(t->url) || !t->scripts_enabled || t->error || cb_policy_opaque(t->policy)) {
        free(data); console_add_tab(b, t, "This document cannot access origin storage"); return;
    }
    const struct cb_storage_write *w = (const struct cb_storage_write *)data;
    int valid = w->version == 1 && w->local <= 1 && w->operation <= 2 && memchr(w->key, 0, sizeof w->key) && memchr(w->value, 0, sizeof w->value);
    if (!valid) { free(data); renderer_failed_tab(b, t, "Invalid storage payload."); return; }
    int failed = w->operation == 2 ? cb_site_clear(b->session, t->url, w->local) : cb_site_set(b->session, t->url, w->local, w->key, w->operation == 1 ? NULL : w->value);
    if (failed) console_add_tab(b, t, "Origin storage write failed or quota exceeded");
    free(data);
}

static void cookie_write_tab(struct browser *b, struct tab *t, const struct cb_message *m) {
    if (m->fd >= 0 || !t->scripts_enabled || t->error || !cb_url_remote(t->url) ||
        !b->config.cookies || !cb_prefs_get_bool(&b->prefs, "javascript.cookies.enabled", true))
        return;
    cb_cookie_js_set(b->session, t->url, m->text, time(NULL));
}

static void record_download_history(struct browser *b) {
    if (!*b->download_status) return;
    if (b->download_history_count == MAX_DOWNLOAD_HISTORY) {
        memmove(b->download_history + 1, b->download_history, (MAX_DOWNLOAD_HISTORY - 1) * sizeof(b->download_history[0]));
    } else {
        memmove(b->download_history + 1, b->download_history, b->download_history_count * sizeof(b->download_history[0]));
        b->download_history_count++;
    }
    struct download_record *rec = &b->download_history[0];
    snprintf(rec->path, sizeof rec->path, "%s", b->download_path);
    snprintf(rec->status, sizeof rec->status, "%s", b->download_status);
    snprintf(rec->url, sizeof rec->url, "%s", b->download_url);
    rec->state = b->download_state;
}

static void download_start_url(struct browser *b, const char *url) {
    if (b->download_state == 1) { b->panel = 3; dirty(b); return; }
    if (!cb_url_remote(url)) { notice(b, "Downloads require an HTTP(S) page address."); return; }
    struct cb_http_job *job = cb_broker_new(url, url, NULL, NULL, 0, true, NULL);
    if (job) {
        job->request.download = 1;
        int64_t max_mb = cb_prefs_get_int(&b->prefs, "browser.downloads.max_mb", 64);
        if (max_mb >= 1 && max_mb <= 512) job->request.max_body = (uint32_t)max_mb * 1024u * 1024u;
    }
    b->download_received = b->download_total = 0;
    b->download_path[0] = 0;
    snprintf(b->download_url, sizeof b->download_url, "%s", url);
    if (network_start(b, &b->download, job, NULL)) {
        b->download_state = 3; strcpy(b->download_status, "Could not start download");
    } else {
        b->download_state = 1; strcpy(b->download_status, "Downloading…");
    }
    b->panel = 3; dirty(b);
}
static void download_start(struct browser *b) { download_start_url(b, T(b)->url); }
static void download_cancel(struct browser *b) {
    if (b->download_state == 1) {
        stop_worker(&b->download);
        b->download_state = 4; strcpy(b->download_status, "Download cancelled");
        record_download_history(b);
        dirty(b);
    }
}
static void download_pump(struct browser *b) {
    if (b->download_state != 1 || !worker_readable(&b->download)) return;
    struct cb_message m = {.fd = -1};
    int result = network_read(b, T(b), &b->download, &m);
    if (!result) {
        if (b->download.job) { b->download_received = b->download.job->received; b->download_total = b->download.job->total; }
        dirty(b); return;
    }
    b->download_state = 3;
    if (result == 1 && m.type == CB_DOCUMENT && m.fd >= 0 && m.a >= 200 && m.a < 300 && b->download.job) {
        if (!cb_download_save_to(m.fd, b->download.job->request.url, b->download.job->meta.disposition,
                                 b->config.download_directory, b->download_path, sizeof b->download_path,
                                 b->download_status, sizeof b->download_status)) {
            b->download_state = 2; strcpy(b->download_status, "Download saved");
        }
    } else snprintf(b->download_status, sizeof b->download_status, "%.255s", result == 1 && m.type == CB_ERROR ? m.text : "Download failed");
    if (m.fd >= 0) close(m.fd);
    stop_worker(&b->download);
    record_download_history(b);
    dirty(b);
}

/* Paginated Print-to-PDF using sandboxed cube-renderd frames. */
static int export_pdf(struct browser *b, const char *output_path) {
    struct tab *t = T(b);
    if (!t->ready || t->render.socket < 0 || !t->frame) return -1;
    double saved_scroll = t->desired_scroll;
    int pw = t->frame_w > 0 ? t->frame_w : b->w;
    int ph = t->frame_h > 0 ? t->frame_h : b->view_h;
    double page_w_pt = 595.28, page_h_pt = 841.89; /* A4 */
    double margin = 24.0;
    double scale = (page_w_pt - 2 * margin) / (double)pw;
    int slice_h = (int)fmax(200, fmin(ph, floor((page_h_pt - 2 * margin) / scale)));

    cairo_surface_t *pdf = cairo_pdf_surface_create(output_path, page_w_pt, page_h_pt);
    if (cairo_surface_status(pdf) != CAIRO_STATUS_SUCCESS) { cairo_surface_destroy(pdf); return -1; }
    cairo_t *cr = cairo_create(pdf);

    uint32_t total_h = t->page_h > (uint32_t)slice_h ? t->page_h : (uint32_t)slice_h;
    unsigned pages = (unsigned)((total_h + (uint32_t)slice_h - 1) / (uint32_t)slice_h);
    if (pages > 32) pages = 32;

    int rc = 0;
    for (unsigned p = 0; p < pages; p++) {
        uint32_t sy = p * (uint32_t)slice_h;
        bool strong = b->acc.strong_contrast || cb_prefs_get_bool(&b->prefs, "layout.forced_colors", false);
        struct cb_message req = {.type = CB_LAYOUT, .fd = -1, .a = (uint32_t)pw, .b = (uint32_t)slice_h, .c = sy};
        snprintf(req.text, sizeof req.text, "%.4f\n%u", b->zoom, (b->acc.reduced_motion ? 1u : 0u) | (strong ? 2u : 0u));
        if (cb_send(t->render.socket, &req)) { rc = -1; break; }
        double until = now() + 8.0;
        bool got = false;
        while (now() < until) {
            struct pollfd pfd = {t->render.socket, POLLIN, 0};
            if (poll(&pfd, 1, 100) <= 0) continue;
            struct cb_message m;
            if (cb_recv(t->render.socket, &m) != 1) { rc = -1; break; }
            if (m.type == CB_FRAME && m.fd >= 0 && m.a == (uint32_t)pw && m.b == (uint32_t)slice_h) {
                size_t sz = (size_t)m.a * m.b * 4;
                void *px = mmap(NULL, sz, PROT_READ, MAP_SHARED, m.fd, 0);
                if (px != MAP_FAILED) {
                    cairo_surface_t *img = cairo_image_surface_create_for_data(px, CAIRO_FORMAT_ARGB32, (int)m.a, (int)m.b, (int)m.a * 4);
                    cairo_save(cr);
                    cairo_set_source_rgb(cr, 1, 1, 1);
                    cairo_paint(cr);
                    cairo_translate(cr, margin, margin);
                    cairo_scale(cr, scale, scale);
                    cairo_set_source_surface(cr, img, 0, 0);
                    cairo_paint(cr);
                    cairo_restore(cr);
                    cairo_show_page(cr);
                    cairo_surface_destroy(img);
                    munmap(px, sz);
                    got = true;
                }
                close(m.fd);
                break;
            }
            if (m.fd >= 0) close(m.fd);
        }
        if (!got) { rc = -1; break; }
    }
    cairo_destroy(cr);
    cairo_surface_finish(pdf);
    if (cairo_surface_status(pdf) != CAIRO_STATUS_SUCCESS) rc = -1;
    cairo_surface_destroy(pdf);

    t->desired_scroll = saved_scroll;
    t->layout_pending = false;
    request_layout_tab(b, t);
    return rc;
}

static void print_page_to_pdf(struct browser *b) {
    char dir[4096];
    if (*b->config.download_directory) snprintf(dir, sizeof dir, "%s", b->config.download_directory);
    else {
        const char *home = getenv("HOME");
        snprintf(dir, sizeof dir, "%s/Downloads", home && *home ? home : "/tmp");
    }
    mkdir(dir, 0700);
    char out[PATH_MAX];
    snprintf(out, sizeof out, "%.4000s/cube-page-%ld.pdf", dir, (long)time(NULL));
    if (export_pdf(b, out) == 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "Saved PDF: %.450s", out);
        notice(b, msg);
    } else {
        notice(b, "Could not export PDF for this page.");
    }
}

/* Settings panel — preserves exact indices 0..21 for scripts/e2e.py, appends SET_ABOUT_CONFIG at end of Advanced. */
enum setting {
    SET_HOME, SET_SEARCH, SET_ZOOM, SET_USE_HOME, SET_HISTORY, SET_BOOKMARKS, SET_PRIVATE,
    SET_IMAGES, SET_JS, SET_SITE_JS,
    SET_COOKIES, SET_STORAGE, SET_CACHE, SET_SAVE_HISTORY, SET_CLEAR_EXIT, SET_CLEAR,
    SET_DOWNLOAD_DIRECTORY, SET_DOWNLOADS,
    SET_HTTPS_ONLY, SET_RELOAD, SET_RESET, SET_DIAGNOSTICS, SET_ABOUT_CONFIG
};
static const struct { const char *name; unsigned first, count; } settings_categories[] = {
    {"General", SET_HOME, 7}, {"Content", SET_IMAGES, 3}, {"Privacy", SET_COOKIES, 6},
    {"Downloads", SET_DOWNLOAD_DIRECTORY, 2}, {"Advanced", SET_HTTPS_ONLY, 5}
};
static const struct { const char *name, *help; } settings_info[] = {
    {"Home page", "Enter an HTTP(S), file:///, cube:, or about: address."},
    {"Search engine", "Use an HTTP(S) search URL containing exactly one %s."},
    {"Default page zoom", "Enter a percentage from 50 to 300. Ctrl+0 resets to 100%."},
    {"Use this page as home", "Set the home button and startup page to the current address."},
    {"Browsing history", "Open history saved on this device."},
    {"Bookmarks", "Open saved bookmarks. Ctrl+D bookmarks the current page."},
    {"New private window", "Start a separate window with temporary browsing data."},
    {"Load images", "Allow PNG, JPEG, GIF, WebP and SVG, including inline images."},
    {"JavaScript by default", "Site exceptions take precedence over this default."},
    {"JavaScript for this site", "Save a script exception for the current HTTP(S) origin."},
    {"Allow cookies", "Third-party cookies can be toggled in about:config. Off blocks all cookies."},
    {"Allow site storage", "Allow localStorage and sessionStorage. Off retains saved data."},
    {"Use HTTP cache", "Keep validated responses in memory. Off discards this cache."},
    {"Save browsing history", "Off stops new saved visits; existing history remains."},
    {"Clear browsing data on exit", "Clear saved history, cookies, storage and site choices when this window closes."},
    {"Clear browsing data now", "Clear history, cookies, storage and site choices; keep bookmarks and downloads."},
    {"Download folder", "Enter an absolute folder path, or leave empty for the default Downloads folder."},
    {"Download activity", "View progress, cancel a download or copy its saved path."},
    {"HTTPS-only mode", "Block HTTP pages, resources, redirects, fetch and downloads."},
    {"Reload configuration from disk", "Read your cube-browser/config file and apply validated settings."},
    {"Restore default settings", "Reset browser preferences; keep bookmarks and site choices."},
    {"Console and network", "Inspect script messages, run JS REPL, and view network requests."},
    {"Advanced preferences (about:config)", "Open the full about:config editor to search, edit, or add any preference."}
};

static unsigned setting_id(const struct browser *b) { return settings_categories[b->settings_category].first + b->panel_selected; }
static unsigned setting_count(const struct browser *b) { return settings_categories[b->settings_category].count; }

static void panel_open(struct browser *b, unsigned panel) {
    blur_page(b); b->address_focus = b->find_focus = false; b->ctx_open = false; b->panel = panel;
    b->panel_selected = b->panel_scroll = b->settings_category = 0;
    b->settings_editing = false; b->settings_error[0] = 0;
    b->repl_focus = false;
    dirty(b);
}

static void settings_reload_page(struct browser *b) {
    unsigned category = b->settings_category, selected = b->panel_selected;
    char url[4096]; snprintf(url, sizeof url, "%s", T(b)->url);
    navigate(b, url, false, false);
    b->panel = 1; b->settings_category = category; b->panel_selected = selected;
}

static bool apply_prefs_live(struct browser *b, bool reload) {
    struct cb_config next;
    cb_prefs_sync_to_config(&b->prefs, &next);
    char error[256];
    if (cb_config_validate(&next, error, sizeof error) ||
        (!b->private_mode && cb_prefs_save(&b->prefs, error, sizeof error))) {
        snprintf(b->settings_error, sizeof b->settings_error, "%s", error);
        notice(b, error);
        return false;
    }
    b->config = next;
    b->zoom = next.zoom;
    if (b->session) {
        cb_session_configure(b->session, &next);
        cb_session_configure_prefs(b->session, &b->prefs);
    }
    b->settings_error[0] = 0;
    if (next.https_only && b->download.job && !g_str_has_prefix(b->download.job->request.url, "https://"))
        download_cancel(b);
    geometry(b, b->w, b->h);
    if (reload && strcmp(T(b)->url, "about:config") != 0) settings_reload_page(b);
    else if (strcmp(T(b)->url, "about:config") != 0) request_layout(b);
    notice(b, b->private_mode ? "Settings applied to this private window" : "Settings saved");
    return true;
}

static bool apply_preferences(struct browser *b, const struct cb_config *config, bool reload) {
    char error[256];
    if (cb_config_validate(config, error, sizeof error)) {
        snprintf(b->settings_error, sizeof b->settings_error, "%s", error);
        notice(b, error); return false;
    }
    struct cb_prefs *backup = malloc(sizeof(*backup));
    if (backup) *backup = b->prefs;
    cb_prefs_sync_from_config(&b->prefs, config);
    if (!apply_prefs_live(b, reload)) {
        if (backup) b->prefs = *backup;
        free(backup);
        return false;
    }
    free(backup);
    if (b->config_ui.active) cb_config_ui_refresh(&b->config_ui, &b->prefs);
    return true;
}

static void setting_value(struct browser *b, unsigned id, char *value, size_t capacity) {
    const char *v = ""; bool enabled = false, is_bool = true;
    switch (id) {
    case SET_HOME: v = b->config.homepage; is_bool = false; break;
    case SET_SEARCH: v = b->config.search_engine; is_bool = false; break;
    case SET_ZOOM: snprintf(value, capacity, "%.0f%%", b->zoom * 100); return;
    case SET_DOWNLOAD_DIRECTORY: v = *b->config.download_directory ? b->config.download_directory : "Default Downloads folder"; is_bool = false; break;
    case SET_IMAGES: enabled = b->config.images; break;
    case SET_JS: enabled = b->config.javascript; break;
    case SET_SITE_JS:
        if (!cb_url_remote(T(b)->url)) { v = "Open a website first"; is_bool = false; }
        else enabled = cb_site_scripts(b->session, T(b)->url, b->config.javascript);
        break;
    case SET_COOKIES: enabled = b->config.cookies; break;
    case SET_STORAGE: enabled = b->config.site_storage; break;
    case SET_CACHE: enabled = b->config.cache; break;
    case SET_SAVE_HISTORY: enabled = b->config.save_history; break;
    case SET_CLEAR_EXIT: enabled = b->config.clear_on_exit; break;
    case SET_HTTPS_ONLY: enabled = b->config.https_only; break;
    default: v = "Enter to open"; is_bool = false; break;
    }
    snprintf(value, capacity, "%s", is_bool ? (enabled ? "On" : "Off") : v);
}

static void settings_edit_commit(struct browser *b) {
    struct cb_config next = b->config; unsigned id = setting_id(b);
    char *destination = NULL; size_t capacity = 0;
    if (id == SET_HOME) { destination = next.homepage; capacity = sizeof next.homepage; }
    else if (id == SET_SEARCH) { destination = next.search_engine; capacity = sizeof next.search_engine; }
    else if (id == SET_DOWNLOAD_DIRECTORY) { destination = next.download_directory; capacity = sizeof next.download_directory; }
    else if (id == SET_ZOOM) {
        char *end; double percent = strtod(b->settings_text, &end);
        if (*end == '%') end++;
        if (end == b->settings_text || *end || !isfinite(percent) || percent < 50 || percent > 300) {
            snprintf(b->settings_error, sizeof b->settings_error, "Zoom must be a percentage from 50 to 300."); return;
        }
        next.zoom = percent / 100.;
    }
    if (destination) {
        if (strlen(b->settings_text) >= capacity) { snprintf(b->settings_error, sizeof b->settings_error, "This value is too long."); return; }
        strcpy(destination, b->settings_text);
    }
    if (apply_preferences(b, &next, false)) b->settings_editing = false;
}

static void panel_activate(struct browser *b) {
    unsigned id = setting_id(b); struct cb_config next = b->config; bool reload = true;
    b->settings_error[0] = 0;
    if (id == SET_HOME || id == SET_SEARCH || id == SET_ZOOM || id == SET_DOWNLOAD_DIRECTORY) {
        if (id == SET_DOWNLOAD_DIRECTORY) snprintf(b->settings_text, sizeof b->settings_text, "%s", b->config.download_directory);
        else setting_value(b, id, b->settings_text, sizeof b->settings_text);
        b->settings_editing = b->settings_select_all = true; b->settings_cursor = strlen(b->settings_text);
    } else if (id == SET_USE_HOME) {
        snprintf(next.homepage, sizeof next.homepage, "%s", T(b)->url);
        apply_preferences(b, &next, false);
    } else if (id == SET_HISTORY) navigate(b, "cube:history", true, false);
    else if (id == SET_BOOKMARKS) navigate(b, "cube:bookmarks", true, false);
    else if (id == SET_PRIVATE) new_window(b, true);
    else if (id == SET_ABOUT_CONFIG) navigate(b, "about:config", true, false);
    else if (id == SET_SITE_JS) {
        if (!cb_url_remote(T(b)->url)) snprintf(b->settings_error, sizeof b->settings_error, "Site settings require an HTTP(S) page.");
        else if (cb_site_scripts_set(b->session, T(b)->url, !cb_site_scripts(b->session, T(b)->url, b->config.javascript)))
            snprintf(b->settings_error, sizeof b->settings_error, "Could not save site setting.");
        else settings_reload_page(b);
    } else if (id == SET_CLEAR) {
        download_cancel(b); cb_session_clear(b->session);
        int failed = !b->private_mode && cb_history_clear();
        struct tab *t = T(b);
        for (int i = 0; i < t->trail_count; i++) free(t->trail[i]);
        t->trail_count = 0; t->trail_at = -1; t->console_count = t->network_count = 0;
        navigate(b, "cube:home", true, false);
        notice(b, failed ? "Site data cleared, but history could not be cleared" : "Browsing data cleared");
    } else if (id == SET_DOWNLOADS) panel_open(b, 3);
    else if (id == SET_DIAGNOSTICS) panel_open(b, 2);
    else if (id == SET_RELOAD) {
        char error[256];
        struct cb_prefs *loaded = malloc(sizeof(*loaded));
        if (loaded && !cb_prefs_load(loaded, error, sizeof error)) {
            b->prefs = *loaded;
            apply_prefs_live(b, true);
        } else {
            snprintf(b->settings_error, sizeof b->settings_error, "%s", loaded ? error : "Out of memory");
        }
        free(loaded);
    } else if (id == SET_RESET) {
        cb_prefs_reset_all(&b->prefs);
        apply_prefs_live(b, true);
    } else {
        switch (id) {
        case SET_IMAGES: next.images = !next.images; break;
        case SET_JS: next.javascript = !next.javascript; break;
        case SET_COOKIES: next.cookies = !next.cookies; break;
        case SET_STORAGE: next.site_storage = !next.site_storage; break;
        case SET_CACHE: next.cache = !next.cache; break;
        case SET_SAVE_HISTORY: next.save_history = !next.save_history; break;
        case SET_CLEAR_EXIT: next.clear_on_exit = !next.clear_on_exit; reload = false; break;
        case SET_HTTPS_ONLY: next.https_only = !next.https_only; break;
        default: return;
        }
        apply_preferences(b, &next, reload);
    }
    dirty(b);
}

/* Bookmarks bar & Autocomplete */
static void refresh_bookmarks_cache(struct browser *b, bool force) {
    if (!force && now() - b->bm_loaded_at < 5.0) return;
    free(b->bm_items); b->bm_items = NULL; b->bm_count = 0;
    cb_bookmark_list(&b->bm_items, &b->bm_count);
    b->bm_loaded_at = now();
}

static bool ci_substr(const char *hay, const char *ndl) {
    if (!ndl || !*ndl) return true;
    if (!hay) return false;
    size_t n = strlen(ndl);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)ndl[i])) i++;
        if (i == n) return true;
    }
    return false;
}

static void update_suggestions(struct browser *b) {
    b->suggestion_count = 0;
    b->suggestion_selected = -1;
    if (!b->address_focus || b->select_all || !cb_prefs_get_bool(&b->prefs, "browser.search.suggestions", true)) return;
    const char *q = T(b)->address;
    if (!*q) return;

    static const struct { const char *url, *title; } builtins[] = {
        {"about:config", "Advanced Preferences (about:config)"},
        {"cube:home", "Start here — Cube Browser"},
        {"cube:bookmarks", "Bookmarks"},
        {"cube:history", "Browsing History"},
        {"cube:settings", "Browser Settings"},
        {"cube:shortcuts", "Keyboard Shortcuts & CLI"},
        {"cube:about", "About Cube Browser"},
        {"about:blank", "Blank Page"}
    };
    for (size_t i = 0; i < G_N_ELEMENTS(builtins) && b->suggestion_count < MAX_SUGGESTIONS; i++) {
        if (ci_substr(builtins[i].url, q) || ci_substr(builtins[i].title, q)) {
            struct suggestion *sg = &b->suggestions[b->suggestion_count++];
            snprintf(sg->url, sizeof sg->url, "%s", builtins[i].url);
            snprintf(sg->title, sizeof sg->title, "%s", builtins[i].title);
            sg->source = "page";
        }
    }
    refresh_bookmarks_cache(b, false);
    for (size_t i = 0; i < b->bm_count && b->suggestion_count < MAX_SUGGESTIONS; i++) {
        if (ci_substr(b->bm_items[i].url, q) || ci_substr(b->bm_items[i].title, q)) {
            struct suggestion *sg = &b->suggestions[b->suggestion_count++];
            snprintf(sg->url, sizeof sg->url, "%s", b->bm_items[i].url);
            utf8_copy(sg->title, sizeof sg->title, *b->bm_items[i].title ? b->bm_items[i].title : b->bm_items[i].url);
            sg->source = "bookmark";
        }
    }
    if (!b->private_mode && b->suggestion_count < MAX_SUGGESTIONS) {
        struct cb_history_entry *hist = NULL; size_t hcount = 0;
        if (!cb_history_search(q, &hist, &hcount, MAX_SUGGESTIONS - b->suggestion_count)) {
            for (size_t i = 0; i < hcount && b->suggestion_count < MAX_SUGGESTIONS; i++) {
                bool dup = false;
                for (unsigned j = 0; j < b->suggestion_count; j++)
                    if (!strcmp(b->suggestions[j].url, hist[i].url)) { dup = true; break; }
                if (dup) continue;
                struct suggestion *sg = &b->suggestions[b->suggestion_count++];
                snprintf(sg->url, sizeof sg->url, "%s", hist[i].url);
                utf8_copy(sg->title, sizeof sg->title, *hist[i].title ? hist[i].title : hist[i].url);
                sg->source = "history";
            }
            free(hist);
        }
    }
}

static void check_worker_tab(struct browser *b, struct tab *t, bool network) {
    struct worker *w = network ? &t->net : &t->render;
    if (w->socket < 0) return;
    struct pollfd p = {w->socket, POLLIN, 0};
    if (poll(&p, 1, 0) <= 0) return;
    struct cb_message m;
    int n = network ? network_read(b, t, w, &m) : cb_recv(w->socket, &m);
    if (network && n == 0 && w->socket >= 0) return;
    if (n != 1) {
        stop_worker(w);
        if (network) fail_page_tab(b, t, "The network worker stopped before returning a response.");
        else renderer_failed_tab(b, t, "Renderer stopped. Press Ctrl+R to reload.");
        return;
    }
    if (network && m.type == CB_POLICY) {
        if (m.fd >= 0 || m.a || m.b || m.c || t->policy_received || strlen(m.text) >= sizeof t->policy) {
            if (m.fd >= 0) close(m.fd);
            fail_page_tab(b, t, "Invalid response policy from network worker."); return;
        }
        strcpy(t->policy, m.text); t->policy_received = true; return;
    }
    if (network) {
        stop_worker(w);
        if (m.type == CB_ERROR) {
            if (t == T(b) && cb_prefs_get_bool(&b->prefs, "browser.downloads.auto_start", false) &&
                strstr(m.text, "Unsupported content type")) {
                fail_page_tab(b, t, m.text);
                download_start_url(b, t->url);
            } else fail_page_tab(b, t, m.text);
        } else if (m.type == CB_DOCUMENT && m.fd >= 0 && m.a >= 200 && m.a <= 599 && m.b <= CB_DOCUMENT_GIF && cb_url_remote(m.text)) {
            char checked[4096];
            if (cb_url_input(m.text, b->config.search_engine, checked, sizeof checked)) {
                close(m.fd); fail_page_tab(b, t, "Invalid response URL."); return;
            }
            t->http_status = (int)m.a;
            if (t->view_source_mode) {
                char *raw = NULL; size_t sz = 0;
                if (cb_read_document(m.fd, &raw, &sz) == 0) {
                    save_raw_source(t, raw, sz);
                    char *vh = build_view_source_html(m.text, raw, sz, is_dark_ui(b));
                    free(raw); close(m.fd);
                    m.fd = vh ? cb_document_fd(vh, strlen(vh)) : -1;
                    g_free(vh);
                    m.b = CB_DOCUMENT_HTML;
                }
            } else if (m.b == CB_DOCUMENT_TEXT) {
                char *text = NULL; size_t size = 0;
                if (cb_read_document(m.fd, &text, &size) == 0) {
                    save_raw_source(t, text, size);
                    char *escaped = cb_html_escape(text);
                    char *html = g_strdup_printf("<html><body><pre>%s</pre></body></html>", escaped);
                    free(text); free(escaped); close(m.fd);
                    m.fd = cb_document_fd(html, strlen(html)); g_free(html);
                }
            } else if (m.b == CB_DOCUMENT_HTML) {
                char *raw = NULL; size_t sz = 0;
                if (cb_read_document(m.fd, &raw, &sz) == 0) {
                    save_raw_source(t, raw, sz);
                    free(raw);
                }
            }
            if (!t->view_source_mode) {
                snprintf(t->url, sizeof(t->url), "%.4095s", m.text);
                t->bookmarked = cb_bookmark_contains(t->url) == 1;
                if (!(t == T(b) && b->address_focus)) snprintf(t->address, sizeof(t->address), "%s", t->url);
                if (t->trail_at >= 0) { free(t->trail[t->trail_at]); t->trail[t->trail_at] = strdup(t->url); }
            }
            int fd = m.fd; m.fd = -1;
            if (fd < 0 || document_kind_tab(b, t, fd, t->url, m.b))
                fail_page_tab(b, t, "Could not send the response to the renderer.");
        } else fail_page_tab(b, t, "Invalid response from network worker.");
    } else if (m.type == CB_WEB_REQUEST) { web_request_tab(b, t, &m); }
    else if (m.type == CB_WEB_FETCH_BODY) { web_request_body_tab(b, t, &m); }
    else if (m.type == CB_WEB_CANCEL) { web_cancel_tab(b, t, &m); }
    else if (m.type == CB_STORAGE_WRITE) { storage_write_tab(b, t, &m); }
    else if (m.type == CB_COOKIE_WRITE) { cookie_write_tab(b, t, &m); }
    else if (m.type == CB_NAVIGATE_SCRIPT) {
        if (cb_prefs_get_bool(&b->prefs, "javascript.allow_navigation", false) && *m.text)
            navigate_tab(b, t, m.text, true, true, NULL, false);
    }
    else if (m.type == CB_CONSOLE) {
        if (m.fd < 0 && m.a <= 2 && !m.b && !m.c) console_add_tab(b, t, m.text);
        else renderer_failed_tab(b, t, "Invalid console message.");
    }
    else if (m.type == CB_WEB_STATE) {
        if (m.fd < 0 && m.a <= 1 && m.b <= 1 && !m.c) {
            if (t->script_loading && m.b) t->script_settle = now() + 1;
            t->script_busy = m.a; t->script_loading = !m.b;
        } else renderer_failed_tab(b, t, "Invalid script status.");
    }
    else if (m.type == CB_WEB_DIRTY) {
        if (m.fd < 0 && !m.a && !m.b && !m.c) request_layout_tab(b, t);
        else renderer_failed_tab(b, t, "Invalid script repaint request.");
    }
    else if (m.type == CB_RESOURCE_REQUEST) { resource_catalog_entry(b, t, &m); }
    else if (m.type == CB_RESOURCES_END) {
        if (m.fd >= 0 || !t->catalog_pending || m.a != t->resource_count || m.b || m.c)
            renderer_failed_tab(b, t, "Incomplete page resource list.");
        else { t->catalog_pending = false; page_status_tab(b, t); }
    } else if (m.type == CB_RESOURCE_DONE) {
        if (m.fd < 0 && m.c == 0 && m.b <= 1 && m.a < t->resource_count && t->resources[m.a].state == RESOURCE_APPLYING) {
            t->resources[m.a].state = m.b == 1 ? RESOURCE_DONE : RESOURCE_FAILED;
            if (m.b == 1) { t->find_y = -1; request_layout_tab(b, t); }
            page_status_tab(b, t);
        } else renderer_failed_tab(b, t, "Invalid page resource acknowledgement.");
    } else if (m.type == CB_FRAME && m.fd >= 0) {
        size_t size = (size_t)m.a * m.b * 4; struct stat st;
        int seals = fcntl(m.fd, F_GET_SEALS), required = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL;
        char *end = NULL; double frame_scroll = strtod(m.text, &end);
        double maximum = m.c > m.b ? (double)m.c - m.b : 0;
        if (!t->layout_pending || m.a < 1 || m.b < 1 || m.a > 4096 || m.b > 4096 ||
            m.a != (uint32_t)t->layout_w || m.b != (uint32_t)t->layout_h ||
            fstat(m.fd, &st) || !S_ISREG(st.st_mode) || (size_t)st.st_size != size ||
            seals < 0 || (seals & required) != required || !isfinite(frame_scroll) || frame_scroll < 0 ||
            frame_scroll > maximum + 1 || end == m.text || !end || *end != '\n') {
            renderer_failed_tab(b, t, "Invalid frame from renderer.");
        } else {
            void *pixels = mmap(NULL, size, PROT_READ, MAP_SHARED, m.fd, 0);
            if (pixels != MAP_FAILED) {
                free_frame_tab(t); t->pixels = pixels; t->pixels_size = size;
                t->frame_w = (int)m.a; t->frame_h = (int)m.b;
                t->frame = cairo_image_surface_create_for_data(pixels, CAIRO_FORMAT_ARGB32, (int)m.a, (int)m.b, (int)m.a * 4);
                t->page_h = m.c; t->scroll = fmin(frame_scroll, maximum);
                utf8_copy(t->title, sizeof(t->title), end + 1);
                if (t == T(b) && b->window) cb_window_title(b->window, t->title);
                if (!t->history_saved && !t->error && !b->private_mode && b->config.save_history && cb_url_remote(t->url)) {
                    int days = (int)cb_prefs_get_int(&b->prefs, "privacy.history.retention_days", 90);
                    cb_history_visit_days(t->url, t->title, days);
                    t->history_saved = true;
                }
                page_status_tab(b, t);
            } else renderer_failed_tab(b, t, "Could not map the rendered page.");
        }
        t->busy = false; t->layout_pending = false;
        if (t->relayout) request_layout_tab(b, t); else t->desired_scroll = t->scroll;
    } else if (m.type == CB_INTERACTION) { interaction_result_tab(b, t, &m); }
    else if (m.type == CB_ANCHOR_RESULT) {
        if (m.fd >= 0 || !t->anchor_pending || m.a > 1 || m.b > 10000000 || m.c) {
            renderer_failed_tab(b, t, "Invalid anchor response.");
        } else {
            t->anchor_pending = false;
            if (!t->anchor_needed) {
                if (m.a) { t->desired_scroll = m.b; request_layout_tab(b, t); }
                else notice(b, "This page has no matching anchor.");
            }
        }
    } else if (m.type == CB_LINK_RESULT) {
        if (!t->hover_pending) {
            renderer_failed_tab(b, t, "Renderer returned an unsolicited navigation.");
        } else {
            t->hover_pending = false;
            utf8_copy(t->hover_url, sizeof t->hover_url, m.text);
            if (t == T(b)) {
                set_cursor(b, *t->hover_url ? "hand2" : "left_ptr");
                page_status_tab(b, t);
            }
        }
    } else if (m.type == CB_FOUND) {
        unsigned idx = m.c >> 16, total = m.c & 0xffffu;
        t->find_index = idx;
        t->find_matches = total;
        if (m.a) {
            t->find_y = m.b; t->desired_scroll = m.b; t->find_wrapping = false;
            request_layout_tab(b, t);
            if (total > 0 && idx > 0) snprintf(t->status, sizeof(t->status), "Match %u of %u · Enter next · Shift+Enter prev", idx, total);
            else if (total > 0) snprintf(t->status, sizeof(t->status), "%u match%s · Enter next · Shift+Enter prev", total, total == 1 ? "" : "es");
            else snprintf(t->status, sizeof(t->status), "Match found · Enter for next");
        } else if (t->find_y >= 0 && !t->find_wrapping) {
            t->find_y = -1; t->find_wrapping = true; find_next(b);
        } else {
            t->find_wrapping = false;
            snprintf(t->status, sizeof(t->status), "No match for “%.200s”", t->find);
        }
    } else if (m.type == CB_ERROR) { renderer_failed_tab(b, t, m.text); }
    if (m.fd >= 0) close(m.fd);
    dirty(b);
}

static void tick(void *data) {
    struct browser *b = data;
    for (unsigned ti = 0; ti < b->tab_count; ti++) {
        struct tab *t = b->tabs[ti];
        check_worker_tab(b, t, true);
        for (unsigned i = 0; i < 64 && worker_readable(&t->render); i++) check_worker_tab(b, t, false);
        resources_pump_tab(b, t);
        web_pump_tab(b, t);
        anchor_pump_tab(b, t);
    }
    download_pump(b);
    if (*b->notice && now() >= b->notice_until) { b->notice[0] = 0; page_status(b); dirty(b); }
    if (now() - b->last_preferences >= 1) {
        b->last_preferences = now();
        struct cb_accessibility acc;
        cb_accessibility_load(&acc);
        if (acc.ui_scale != b->acc.ui_scale || acc.strong_contrast != b->acc.strong_contrast || acc.reduced_motion != b->acc.reduced_motion) {
            b->acc = acc; b->scale = acc.ui_scale;
            geometry(b, b->w, b->h);
            request_layout(b);
            dirty(b);
        }
    }
}

/* Drawing helpers */
static void color(cairo_t *c, unsigned rgb) { cairo_set_source_rgb(c, (rgb >> 16) / 255., ((rgb >> 8) & 255) / 255., (rgb & 255) / 255.); }
static void box(cairo_t *c, double x, double y, double w, double h, unsigned rgb) { color(c, rgb); cairo_rectangle(c, x, y, w, h); cairo_fill(c); }
static void text(cairo_t *c, double x, double y, const char *t, double size, unsigned rgb, double width, bool bold) {
    PangoLayout *l = pango_cairo_create_layout(c); PangoFontDescription *f = pango_font_description_new();
    pango_font_description_set_family(f, "sans-serif"); pango_font_description_set_absolute_size(f, size * PANGO_SCALE);
    pango_font_description_set_weight(f, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(l, f); pango_layout_set_text(l, t, -1);
    if (width > 0) { pango_layout_set_width(l, (int)(width * PANGO_SCALE)); pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END); }
    pango_layout_set_single_paragraph_mode(l, TRUE);
    color(c, rgb); cairo_move_to(c, x, y); pango_cairo_show_layout(c, l);
    g_object_unref(l); pango_font_description_free(f);
}
static void cube(cairo_t *c, double x, double y, double s, unsigned rgb) {
    color(c, rgb); cairo_set_line_width(c, 1.4);
    cairo_move_to(c, x, y + s * .25); cairo_line_to(c, x + s * .5, y); cairo_line_to(c, x + s, y + s * .25);
    cairo_line_to(c, x + s, y + s * .8); cairo_line_to(c, x + s * .5, y + s); cairo_line_to(c, x, y + s * .8); cairo_close_path(c);
    cairo_move_to(c, x, y + s * .25); cairo_line_to(c, x + s * .5, y + s * .48); cairo_line_to(c, x + s, y + s * .25);
    cairo_move_to(c, x + s * .5, y + s * .48); cairo_line_to(c, x + s * .5, y + s); cairo_stroke(c);
}

static double panel_scale(struct browser *b) { return fmin(b->scale, fmax(.5, (b->view_h - 16) / 320.)); }
static void panel_geometry(struct browser *b, double *x, double *y, double *w, double *h) {
    double s = panel_scale(b);
    *w = fmax(220, fmin(680 * s, b->w - 32 * s));
    *h = fmax(150, fmin(520 * s, b->view_h - 16 * s));
    *x = fmax(0, b->w - *w - 16 * s);
    *y = b->view_y + 8 * s;
}
static unsigned settings_visible(double height, double scale) { return (unsigned)fmax(1, floor((height - 160 * scale) / (44 * scale))); }

static void draw_panel(struct browser *b, cairo_t *c) {
    if (!b->panel) return;
    double x, y, w, h, s = panel_scale(b); panel_geometry(b, &x, &y, &w, &h);
    bool dark = is_dark_ui(b);
    unsigned pbg = dark ? 0x22262e : 0xf0f0f0;
    unsigned pink = dark ? 0xedf0f2 : 0x111111;
    unsigned pmut = dark ? 0x9aa4af : 0x4a4a4a;
    unsigned psel = dark ? 0x2a453d : 0xd5e4db;
    unsigned pinp = dark ? 0x14171d : 0xffffff;
    box(c, x + 4 * s, y + 4 * s, w, h, dark ? 0x0a0c10 : 0x555555);
    box(c, x, y, w, h, pbg);
    const char *title = b->panel == 1 ? "Browser settings" : b->panel == 2 ? (b->network_panel ? "Network activity" : "Page console") : "Downloads";
    text(c, x + 18 * s, y + 16 * s, title, 18 * s, pink, w - 36 * s, true);
    if (b->panel == 1) {
        double tab = (w - 20 * s) / 5;
        for (unsigned i = 0; i < 5; i++) {
            if (i == b->settings_category) box(c, x + 10 * s + i * tab, y + 47 * s, tab, 28 * s, psel);
            text(c, x + 15 * s + i * tab, y + 55 * s, settings_categories[i].name, 11 * s, pink, tab - 10 * s, i == b->settings_category);
        }
        if (b->settings_editing) {
            text(c, x + 18 * s, y + 100 * s, settings_info[setting_id(b)].name, 14 * s, pink, w - 36 * s, true);
            double ix = x + 18 * s, iy = y + 134 * s, iw = w - 36 * s;
            box(c, ix, iy, iw, 38 * s, pinp);
            PangoLayout *layout = pango_cairo_create_layout(c); PangoFontDescription *font = pango_font_description_new();
            pango_font_description_set_family(font, "sans-serif"); pango_font_description_set_absolute_size(font, 13 * s * PANGO_SCALE);
            pango_layout_set_font_description(layout, font); pango_layout_set_text(layout, b->settings_text, -1);
            PangoRectangle caret; pango_layout_get_cursor_pos(layout, (int)b->settings_cursor, &caret, NULL);
            double cx = caret.x / (double)PANGO_SCALE, offset = fmax(0, cx - (iw - 24 * s));
            cairo_save(c); cairo_rectangle(c, ix + 6 * s, iy + 5 * s, iw - 12 * s, 28 * s); cairo_clip(c);
            if (b->settings_select_all) box(c, ix + 6 * s, iy + 6 * s, iw - 12 * s, 26 * s, psel);
            color(c, pink); cairo_move_to(c, ix + 8 * s - offset, iy + 11 * s); pango_cairo_show_layout(c, layout);
            if (!b->settings_select_all) box(c, ix + 8 * s + cx - offset, iy + 9 * s, 1.2, 20 * s, pink);
            cairo_restore(c); pango_font_description_free(font); g_object_unref(layout);
            text(c, x + 18 * s, y + 188 * s, "Ctrl+A select all · Ctrl+V paste · Enter save · Esc cancel", 11 * s, pmut, w - 36 * s, false);
        } else {
            unsigned visible = settings_visible(h, s), start = b->panel_selected >= visible ? b->panel_selected - visible + 1 : 0;
            for (unsigned i = start; i < setting_count(b) && i < start + visible; i++) {
                unsigned id = settings_categories[b->settings_category].first + i;
                double row = y + 84 * s + (i - start) * 44 * s;
                if (i == b->panel_selected) box(c, x + 10 * s, row, w - 20 * s, 43 * s, psel);
                text(c, x + 18 * s, row + 5 * s, settings_info[id].name, 12 * s, pink, w - 36 * s, true);
                char value[4096]; setting_value(b, id, value, sizeof value);
                text(c, x + 18 * s, row + 25 * s, value, 11 * s, pmut, w - 36 * s, false);
            }
        }
        if (*b->settings_error) text(c, x + 18 * s, y + h - 78 * s, b->settings_error, 11 * s, 0xc8102e, w - 36 * s, false);
        text(c, x + 18 * s, y + h - 54 * s, settings_info[setting_id(b)].help, 11 * s, pmut, w - 36 * s, false);
        text(c, x + 18 * s, y + h - 26 * s,
             b->private_mode ? "This private window only · ← → sections · ↑ ↓ choose · Esc close"
                             : "← → sections · ↑ ↓ choose · Enter edit/toggle · Esc close",
             11 * s, pmut, w - 36 * s, false);
    } else if (b->panel == 2) {
        struct tab *t = T(b);
        double repl_reserve = b->network_panel ? 0 : 40 * s;
        unsigned count = b->network_panel ? t->network_count : t->console_count;
        unsigned rows = (unsigned)fmax(1, floor((h - 100 * s - repl_reserve) / (25 * s)));
        unsigned available = count < 128 ? count : 128;
        if (!available) text(c, x + 18 * s, y + 62 * s, "No messages for this page.", 12 * s, pmut, w - 36 * s, false);
        for (unsigned i = 0; i < rows && i + b->panel_scroll < available; i++) {
            unsigned at = (count - 1 - i - b->panel_scroll) % 128;
            const char *line = b->network_panel ? t->network_log[at] : t->console[at];
            text(c, x + 18 * s, y + 54 * s + i * 25 * s, line, 11 * s, pink, w - 36 * s, false);
        }
        if (!b->network_panel) {
            double ry = y + h - 66 * s;
            box(c, x + 14 * s, ry, w - 28 * s, 30 * s, pinp);
            color(c, b->repl_focus ? 0x256357 : 0xaaaaaa);
            cairo_set_line_width(c, 1.0);
            cairo_rectangle(c, x + 14.5 * s, ry + 0.5, w - 28 * s - 1, 30 * s - 1);
            cairo_stroke(c);
            char prompt[1040];
            snprintf(prompt, sizeof prompt, "> %s%s", *b->repl_text ? b->repl_text : (b->repl_focus ? "" : "Type JavaScript & press Enter…"), b->repl_focus ? "|" : "");
            text(c, x + 22 * s, ry + 7 * s, prompt, 11.5 * s, *b->repl_text || b->repl_focus ? pink : pmut, w - 44 * s, false);
        }
        text(c, x + 18 * s, y + h - 26 * s, "Tab console/network · ↑ ↓ scroll · Type JS + Enter to eval · Esc close", 10.5 * s, pmut, w - 36 * s, false);
    } else {
        text(c, x + 18 * s, y + 60 * s, b->download_state ? b->download_status : "No downloads yet. Ctrl+S saves the current URL.", 13 * s, pink, w - 36 * s, false);
        if (b->download_state == 1) {
            char progress[128];
            snprintf(progress, sizeof progress, "%.1f KiB received%s", b->download_received / 1024., b->download_total ? " (known size)" : "");
            text(c, x + 18 * s, y + 91 * s, progress, 12 * s, pmut, w - 36 * s, false);
            box(c, x + 18 * s, y + 122 * s, w - 36 * s, 8 * s, pinp);
            /* Note: 0x1a1a1a is tested by scripts/e2e.py for visible download progress. */
            box(c, x + 18 * s, y + 122 * s, (w - 36 * s) * (b->download_total ? fmin(1, b->download_received / (double)b->download_total) : .08), 8 * s, 0x1a1a1a);
            text(c, x + 18 * s, y + 155 * s, "Cancel download (Esc)", 13 * s, 0xc8102e, w - 36 * s, true);
        } else if (*b->download_path) {
            text(c, x + 18 * s, y + 96 * s, b->download_path, 11 * s, pmut, w - 36 * s, false);
            text(c, x + 18 * s, y + 124 * s, "Ctrl+C copies the saved path", 11 * s, pmut, w - 36 * s, false);
        }
        if (b->download_history_count > 0 && b->download_state != 1) {
            double hy = y + 160 * s;
            text(c, x + 18 * s, hy, "Recent downloads:", 11 * s, pink, w - 36 * s, true);
            hy += 22 * s;
            for (unsigned i = 0; i < b->download_history_count && hy < y + h - 48 * s; i++) {
                char row[512];
                const char *lbl = *b->download_history[i].path ? b->download_history[i].path : b->download_history[i].url;
                snprintf(row, sizeof row, "%s — %.380s", b->download_history[i].status, lbl);
                text(c, x + 18 * s, hy, row, 10.5 * s, pmut, w - 36 * s, false);
                hy += 22 * s;
            }
        }
        text(c, x + 18 * s, y + h - 26 * s, "Change the download folder in Settings > Downloads · Esc close", 11 * s, pmut, w - 36 * s, false);
    }
}

static void draw_context_menu(struct browser *b, cairo_t *c) {
    if (!b->ctx_open || !b->ctx_count) return;
    double s = b->scale;
    double mw = 210 * s, rh = 28 * s, mh = b->ctx_count * rh + 8 * s;
    double mx = fmin(b->ctx_x, b->w - mw - 4 * s), my = fmin(b->ctx_y, b->h - mh - 4 * s);
    if (mx < 4 * s) mx = 4 * s;
    if (my < b->view_y) my = b->view_y;
    bool dark = is_dark_ui(b);
    box(c, mx + 3 * s, my + 3 * s, mw, mh, dark ? 0x050608 : 0x777777);
    box(c, mx, my, mw, mh, dark ? 0x22262e : 0xffffff);
    color(c, dark ? 0x3b4350 : 0xbbbbbb);
    cairo_set_line_width(c, 1);
    cairo_rectangle(c, mx + 0.5, my + 0.5, mw - 1, mh - 1);
    cairo_stroke(c);
    for (unsigned i = 0; i < b->ctx_count; i++) {
        text(c, mx + 12 * s, my + 6 * s + i * rh, b->ctx_items[i].label, 12 * s, dark ? 0xedf0f2 : 0x18201b, mw - 24 * s, false);
    }
}

static void draw(void *data, cairo_t *c, int w, int h) {
    struct browser *b = data;
    struct tab *t = T(b);
    bool changed = b->w != w || b->h != h;
    geometry(b, w, h);
    if (changed) request_layout(b);
    double s = b->scale;
    bool dark = is_dark_ui(b);
    unsigned bg = b->acc.strong_contrast ? (dark ? 0x000000 : 0xffffff) : (dark ? 0x1e222a : 0xf5f5f5);
    unsigned ink = dark ? 0xedf0f2 : 0x111111;
    unsigned muted = dark ? 0x9aa4af : 0x4a4a4a;
    unsigned line = b->acc.strong_contrast ? ink : (dark ? 0x363d49 : 0x111111);
    unsigned title_bg = b->private_mode ? 0x302640 : 0x111111;

    box(c, 0, 0, w, h, bg);
    /* Title bar (32*s) — keep x=0..44*s strictly title_bg for e2e.py scale_probe()! */
    box(c, 0, 0, w, 32 * s, title_bg);
    cube(c, 14 * s, 8 * s, 16 * s, 0xf2f2f2);

    bool tabs_strip = cb_prefs_get_bool(&b->prefs, "browser.tabs.show_bar", true) && b->tab_count > 1;
    if (!tabs_strip) {
        text(c, 40 * s, 8 * s, b->private_mode ? "cube / private" : "cube / browser", 12 * s, 0xf2f2f2, w - 200 * s, true);
    } else {
        double strip_x = 42 * s, strip_w = fmax(80 * s, w - 165 * s);
        double tab_w = fmin(190 * s, (strip_w - 28 * s) / (double)b->tab_count);
        for (unsigned i = 0; i < b->tab_count; i++) {
            double tx = strip_x + i * tab_w;
            bool act = (i == b->active_tab);
            box(c, tx + 1, 3 * s, tab_w - 3, 29 * s, act ? (b->private_mode ? 0x4b3b64 : 0x2b313a) : (b->private_mode ? 0x382c4b : 0x1c1f24));
            if (act) box(c, tx + 1, 3 * s, tab_w - 3, 2 * s, 0x54c6a8);
            const char *lbl = *b->tabs[i]->title ? b->tabs[i]->title : b->tabs[i]->url;
            text(c, tx + 8 * s, 9 * s, lbl, 11 * s, act ? 0xffffff : 0xc0c5cc, fmax(16 * s, tab_w - 28 * s), act);
            text(c, tx + tab_w - 18 * s, 8 * s, "×", 12 * s, 0xc0c5cc, 14 * s, false);
        }
        double plus_x = strip_x + b->tab_count * tab_w + 4 * s;
        text(c, plus_x, 6 * s, "+", 16 * s, 0xe0e0e0, 20 * s, false);
    }
    text(c, w - 106 * s, 6 * s, "−", 16 * s, 0xf2f2f2, 25 * s, false);
    text(c, w - 70 * s, 6 * s, "□", 15 * s, 0xf2f2f2, 25 * s, false);
    text(c, w - 34 * s, 5 * s, "×", 18 * s, 0xf2f2f2, 25 * s, false);

    /* Toolbar */
    text(c, 17 * s, 46 * s, "‹", 27 * s, t->trail_at > 0 ? ink : 0x9a9a9a, 25 * s, false);
    text(c, 52 * s, 46 * s, "›", 27 * s, t->trail_at + 1 < t->trail_count ? ink : 0x9a9a9a, 25 * s, false);
    text(c, 90 * s, 50 * s, loading(b) ? "×" : "↻", 22 * s, ink, 30 * s, false);
    text(c, 130 * s, 52 * s, "⌂", 20 * s, ink, 30 * s, false);

    double ax = 172 * s, ay = 42 * s, aw = w - 322 * s, ah = 36 * s;
    unsigned addr_bg = b->address_focus ? (dark ? 0x11141a : 0xffffff) : (dark ? 0x282d37 : 0xefefef);
    box(c, ax, ay, aw, ah, addr_bg);
    if (b->address_focus) {
        color(c, dark ? 0x54c6a8 : 0x111111);
        cairo_set_line_width(c, 1.5);
        cairo_rectangle(c, ax + .5, ay + .5, aw - 1, ah - 1);
        cairo_stroke(c);
    }
    const char *address = t->address;
    double tx = ax + 12 * s;
    if (b->select_all && b->address_focus) box(c, tx, ay + 7 * s, aw - 24 * s, 22 * s, dark ? 0x2c4b42 : 0xc8c8c8);
    if (b->address_focus && !b->select_all) {
        PangoLayout *layout = pango_cairo_create_layout(c); PangoFontDescription *font = pango_font_description_new();
        pango_font_description_set_family(font, "sans-serif"); pango_font_description_set_absolute_size(font, 13 * s * PANGO_SCALE);
        pango_layout_set_font_description(layout, font); pango_layout_set_text(layout, address, -1);
        PangoRectangle caret; pango_layout_get_cursor_pos(layout, (int)fmin(b->cursor, strlen(address)), &caret, NULL);
        double cx = caret.x / (double)PANGO_SCALE, offset = fmax(0, cx - (aw - 30 * s));
        cairo_save(c); cairo_rectangle(c, tx, ay + 6 * s, fmax(1, aw - 24 * s), 24 * s); cairo_clip(c);
        color(c, ink); cairo_move_to(c, tx - offset, ay + 10 * s); pango_cairo_show_layout(c, layout);
        box(c, tx + cx - offset, ay + 9 * s, 1.2, 18 * s, ink);
        cairo_restore(c); pango_font_description_free(font); g_object_unref(layout);
    } else text(c, tx, ay + 10 * s, address, 13 * s, ink, aw - 24 * s, false);

    text(c, w - 142 * s, 52 * s, t->bookmarked ? "★" : "☆", 19 * s, t->bookmarked ? 0x256357 : ink, 30 * s, false);
    text(c, w - 96 * s, 52 * s, "+", 20 * s, ink, 25 * s, false);
    text(c, w - 60 * s, 54 * s, "Menu", 11 * s, ink, 52 * s, false);

    /* Optional bookmarks bar */
    if (show_bookmarks_bar(b)) {
        refresh_bookmarks_cache(b, false);
        box(c, 0, b->bar_y, w, 28 * s, dark ? 0x232832 : 0xededed);
        box(c, 0, b->bar_y, w, 1, dark ? 0x353d4a : 0xd5d5d5);
        double bx = 12 * s;
        text(c, bx, b->bar_y + 7 * s, "⚙ about:config", 11 * s, dark ? 0x54c6a8 : 0x1f6b5c, 110 * s, true);
        bx += 116 * s;
        for (size_t i = 0; i < b->bm_count && i < MAX_BOOKMARK_BAR && bx < w - 90 * s; i++) {
            const char *lbl = *b->bm_items[i].title ? b->bm_items[i].title : b->bm_items[i].url;
            double item_w = fmin(140 * s, fmax(60 * s, strlen(lbl) * 6.8 * s + 12 * s));
            text(c, bx, b->bar_y + 7 * s, lbl, 11 * s, ink, item_w - 6 * s, false);
            bx += item_w + 10 * s;
        }
    }

    box(c, 0, b->view_y - 1, w, 1, line);
    cairo_save(c); cairo_rectangle(c, 0, b->view_y, w, b->view_h); cairo_clip(c);
    if (b->config_ui.active && !strcmp(t->url, "about:config") && !b->headless) {
        cb_config_ui_draw(&b->config_ui, &b->prefs, c, 0, b->view_y, w, b->view_h, s, dark, b->acc.strong_contrast);
    } else {
        box(c, 0, b->view_y, w, b->view_h, 0xffffff);
        if (t->frame) { cairo_set_source_surface(c, t->frame, 0, b->view_y); cairo_paint(c); }
        else text(c, 54 * s, b->view_y + 65 * s, t->busy ? "Opening your page…" : "Enter an address to begin.", 24 * s, 0x111111, w - 100 * s, false);
        if (t->page_h > (uint32_t)b->view_h) {
            double thumb = fmax(24, b->view_h * (double)b->view_h / t->page_h);
            double sy = b->view_y + (b->view_h - thumb) * t->scroll / (t->page_h - b->view_h);
            box(c, w - 5, sy, 4, thumb, 0x111111);
        }
    }
    cairo_restore(c);

    /* Status bar */
    if (show_status_bar(b)) {
        box(c, 0, h - 28 * s, w, 1, line);
        text(c, 12 * s, h - 20 * s, t->status, 11 * s, t->error ? 0xc8102e : muted, w - 330 * s, false);
        char label[128];
        snprintf(label, sizeof(label), "JavaScript %s     %.0f%%", t->scripts_enabled ? "on" : "off", b->zoom * 100);
        text(c, w - 275 * s, h - 20 * s, label, 11 * s, muted, 270 * s, false);
    }

    /* Find-in-page bar */
    if (b->find_visible) {
        box(c, w - 380 * s, b->view_y, 380 * s, 52 * s, dark ? 0x242a34 : 0xefefef);
        char hint[96];
        if (t->find_matches > 0 && t->find_index > 0) snprintf(hint, sizeof hint, "Find (%u/%u) · Enter next · Shift+Enter prev · Esc", t->find_index, t->find_matches);
        else if (t->find_matches > 0) snprintf(hint, sizeof hint, "Find (%u match%s) · Enter next · Shift+Enter prev · Esc", t->find_matches, t->find_matches == 1 ? "" : "es");
        else snprintf(hint, sizeof hint, "Find in page · Enter next · Shift+Enter prev · Esc");
        text(c, w - 366 * s, b->view_y + 7 * s, hint, 10 * s, muted, 354 * s, false);
        text(c, w - 366 * s, b->view_y + 25 * s, *t->find ? t->find : "Type to find…", 13 * s, ink, 354 * s, false);
    }

    /* Address autocomplete dropdown */
    if (b->address_focus && b->suggestion_count > 0) {
        double dy = ay + ah + 2 * s, rh = 34 * s, dh = b->suggestion_count * rh + 4 * s;
        box(c, ax + 3 * s, dy + 3 * s, aw, dh, dark ? 0x050608 : 0x666666);
        box(c, ax, dy, aw, dh, dark ? 0x1d222a : 0xffffff);
        color(c, dark ? 0x3b4350 : 0xbbbbbb);
        cairo_set_line_width(c, 1);
        cairo_rectangle(c, ax + 0.5, dy + 0.5, aw - 1, dh - 1);
        cairo_stroke(c);
        for (unsigned i = 0; i < b->suggestion_count; i++) {
            double ry = dy + 2 * s + i * rh;
            if ((int)i == b->suggestion_selected) box(c, ax + 1, ry, aw - 2, rh, dark ? 0x2a453d : 0xdbece4);
            text(c, ax + 10 * s, ry + 3 * s, b->suggestions[i].title, 11.5 * s, ink, aw - 80 * s, true);
            text(c, ax + 10 * s, ry + 18 * s, b->suggestions[i].url, 10 * s, muted, aw - 80 * s, false);
            text(c, ax + aw - 64 * s, ry + 10 * s, b->suggestions[i].source, 9.5 * s, dark ? 0x54c6a8 : 0x1f6b5c, 56 * s, false);
        }
    }

    draw_panel(b, c);
    draw_context_menu(b, c);
}

static void motion(void *data, double x, double y) {
    struct browser *b = data;
    double s = b->scale;
    struct tab *t = T(b);
    if (b->panel || b->ctx_open) { set_cursor(b, "left_ptr"); return; }
    if (y < 32 * s) { set_cursor(b, "left_ptr"); return; }
    if (y < b->bar_y) {
        if (x >= 172 * s && x < b->w - 150 * s) set_cursor(b, "xterm");
        else set_cursor(b, "hand2");
        return;
    }
    if (show_bookmarks_bar(b) && y < b->view_y) { set_cursor(b, "hand2"); return; }
    if (b->config_ui.active && !strcmp(t->url, "about:config")) { set_cursor(b, "left_ptr"); return; }
    if (y >= b->view_y && y < b->view_y + b->view_h && t->ready && t->render.socket >= 0 &&
        cb_prefs_get_bool(&b->prefs, "browser.ui.hover_url_preview", true)) {
        double ts = now();
        if (!t->hover_pending && ts - t->last_hover_query >= 0.08) {
            t->last_hover_query = ts;
            struct cb_message m = {.type = CB_LINK, .fd = -1,
                .a = (uint32_t)fmax(0, x), .b = (uint32_t)fmax(0, y - b->view_y + t->scroll)};
            if (!cb_send(t->render.socket, &m)) t->hover_pending = true;
        }
    } else {
        if (*t->hover_url) { t->hover_url[0] = 0; page_status(b); dirty(b); }
        set_cursor(b, "left_ptr");
    }
}

static void scroll(void *data, double amount) {
    struct browser *b = data;
    if (b->ctx_open) { b->ctx_open = false; dirty(b); return; }
    if (b->panel == 1) {
        if (!b->settings_editing) b->panel_selected = (b->panel_selected + setting_count(b) + (amount > 0 ? 1 : -1)) % setting_count(b);
        dirty(b); return;
    }
    if (b->panel == 2) {
        b->panel_scroll = (unsigned)fmax(0, fmin(127, (double)b->panel_scroll + (amount > 0 ? 1 : -1)));
        dirty(b); return;
    }
    if (b->config_ui.active && !strcmp(T(b)->url, "about:config")) {
        cb_config_ui_scroll(&b->config_ui, amount, b->view_h, b->scale);
        dirty(b); return;
    }
    struct tab *t = T(b);
    t->desired_scroll = fmax(0, fmin(t->desired_scroll + amount, fmax(0, (double)t->page_h - b->view_h)));
    request_layout(b);
}

static void open_context_menu(struct browser *b, double x, double y) {
    struct tab *t = T(b);
    b->ctx_open = true; b->ctx_x = x; b->ctx_y = y; b->ctx_count = 0;
    snprintf(b->ctx_link, sizeof b->ctx_link, "%s", t->hover_url);
    if (*b->ctx_link) {
        b->ctx_items[b->ctx_count++] = (struct context_item){"Open Link in New Tab", CTX_OPEN_LINK_TAB};
        b->ctx_items[b->ctx_count++] = (struct context_item){"Copy Link Address", CTX_COPY_LINK};
    }
    b->ctx_items[b->ctx_count++] = (struct context_item){"Back", CTX_BACK};
    b->ctx_items[b->ctx_count++] = (struct context_item){"Forward", CTX_FORWARD};
    b->ctx_items[b->ctx_count++] = (struct context_item){"Reload", CTX_RELOAD};
    b->ctx_items[b->ctx_count++] = (struct context_item){"View Page Source (Ctrl+U)", CTX_VIEW_SOURCE};
    b->ctx_items[b->ctx_count++] = (struct context_item){"Reader Mode (Ctrl+Alt+R)", CTX_READER_MODE};
    b->ctx_items[b->ctx_count++] = (struct context_item){"Print to PDF (Ctrl+P)", CTX_PRINT_PDF};
    b->ctx_items[b->ctx_count++] = (struct context_item){"Download Page (Ctrl+S)", CTX_DOWNLOAD};
    b->ctx_items[b->ctx_count++] = (struct context_item){"Inspect / DevTools (F12)", CTX_INSPECT};
    b->ctx_items[b->ctx_count++] = (struct context_item){"Open about:config", CTX_ABOUT_CONFIG};
    dirty(b);
}

static void run_context_action(struct browser *b, int action) {
    b->ctx_open = false;
    switch (action) {
    case CTX_BACK: go(b, -1); break;
    case CTX_FORWARD: go(b, 1); break;
    case CTX_RELOAD: navigate(b, T(b)->url, false, false); break;
    case CTX_OPEN_LINK_TAB: if (*b->ctx_link) open_new_tab_url(b, b->ctx_link, false); break;
    case CTX_COPY_LINK: if (*b->ctx_link && b->window) { cb_window_copy(b->window, b->ctx_link); notice(b, "Link copied to clipboard"); } break;
    case CTX_VIEW_SOURCE: toggle_view_source(b); break;
    case CTX_READER_MODE: toggle_reader_mode(b); break;
    case CTX_PRINT_PDF: print_page_to_pdf(b); break;
    case CTX_DOWNLOAD: download_start(b); break;
    case CTX_INSPECT: panel_open(b, 2); break;
    case CTX_ABOUT_CONFIG: navigate(b, "about:config", true, false); break;
    default: break;
    }
    dirty(b);
}

static void handle_config_ui_result(struct browser *b, int rc, const char *copied) {
    if (rc == 1) apply_prefs_live(b, false);
    else if (rc == 2) {
        char error[256];
        struct cb_prefs *loaded = malloc(sizeof(*loaded));
        if (loaded && !cb_prefs_load(loaded, error, sizeof error)) {
            b->prefs = *loaded;
            cb_config_ui_refresh(&b->config_ui, &b->prefs);
            apply_prefs_live(b, false);
        }
        free(loaded);
    } else if (rc == 3) {
        cb_prefs_reset_all(&b->prefs);
        cb_config_ui_refresh(&b->config_ui, &b->prefs);
        apply_prefs_live(b, false);
    } else if (rc == 4 && copied && *copied && b->window) {
        cb_window_copy(b->window, copied);
    } else if (rc == 5 && b->window) {
        cb_window_paste(b->window);
    }
}

static void click(void *data, double x, double y, uint32_t button) {
    struct browser *b = data; double s = b->scale; struct tab *t = T(b);
    if (button == BTN_SIDE) { go(b, -1); return; }
    if (button == BTN_EXTRA) { go(b, 1); return; }

    /* Middle-click: close tab in tab bar or open hovered link in new tab */
    if (button == BTN_MIDDLE) {
        if (y < 32 * s && cb_prefs_get_bool(&b->prefs, "browser.tabs.show_bar", true) && b->tab_count > 1) {
            double strip_x = 42 * s, strip_w = fmax(80 * s, b->w - 165 * s);
            double tab_w = fmin(190 * s, (strip_w - 28 * s) / (double)b->tab_count);
            if (x >= strip_x && x < strip_x + b->tab_count * tab_w) {
                unsigned idx = (unsigned)((x - strip_x) / tab_w);
                close_tab(b, idx);
            }
            return;
        }
        if (y >= b->view_y && y < b->view_y + b->view_h && *t->hover_url) {
            open_new_tab_url(b, t->hover_url, false);
        }
        return;
    }

    /* Right-click context menu */
    if (button == BTN_RIGHT) {
        if (y >= b->view_y && y < b->view_y + b->view_h && !b->panel) open_context_menu(b, x, y);
        return;
    }

    if (button != BTN_LEFT) return;

    if (b->ctx_open) {
        double mw = 210 * s, rh = 28 * s, mh = b->ctx_count * rh + 8 * s;
        double mx = fmin(b->ctx_x, b->w - mw - 4 * s), my = fmin(b->ctx_y, b->h - mh - 4 * s);
        if (mx < 4 * s) mx = 4 * s;
        if (my < b->view_y) my = b->view_y;
        if (x >= mx && x < mx + mw && y >= my && y < my + mh) {
            unsigned idx = (unsigned)((y - my - 4 * s) / rh);
            if (idx < b->ctx_count) { run_context_action(b, b->ctx_items[idx].action); return; }
        }
        b->ctx_open = false; dirty(b); return;
    }

    /* Autocomplete dropdown click */
    if (b->address_focus && b->suggestion_count > 0) {
        double ax = 172 * s, ay = 42 * s, aw = b->w - 322 * s, ah = 36 * s;
        double dy = ay + ah + 2 * s, rh = 34 * s, dh = b->suggestion_count * rh + 4 * s;
        if (x >= ax && x < ax + aw && y >= dy && y < dy + dh) {
            unsigned idx = (unsigned)((y - dy - 2 * s) / rh);
            if (idx < b->suggestion_count) {
                char chosen[4096]; snprintf(chosen, sizeof chosen, "%s", b->suggestions[idx].url);
                b->suggestion_count = 0; b->address_focus = false;
                navigate(b, chosen, true, false);
                return;
            }
        }
    }

    if (b->panel) {
        double ps = panel_scale(b), px, py, pw, ph; panel_geometry(b, &px, &py, &pw, &ph);
        if (x >= px && x < px + pw && y >= py && y < py + ph) {
            if (b->panel == 1 && !b->settings_editing) {
                if (y >= py + 47 * ps && y < py + 75 * ps) {
                    unsigned category = (unsigned)fmax(0, (x - px - 10 * ps) / ((pw - 20 * ps) / 5));
                    if (category < 5) { b->settings_category = category; b->panel_selected = 0; b->settings_error[0] = 0; dirty(b); }
                } else if (y >= py + 84 * ps && y < py + ph - 76 * ps) {
                    unsigned visible = settings_visible(ph, ps), start = b->panel_selected >= visible ? b->panel_selected - visible + 1 : 0;
                    unsigned selected = start + (unsigned)((y - py - 84 * ps) / (44 * ps));
                    if (selected < setting_count(b) && selected < start + visible) { b->panel_selected = selected; panel_activate(b); }
                }
            } else if (b->panel == 2 && !b->network_panel && y >= py + ph - 70 * ps && y < py + ph - 32 * ps) {
                b->repl_focus = true; dirty(b);
            } else if (b->panel == 3 && b->download_state == 1 && y >= py + 140 * ps && y < py + 190 * ps) {
                download_cancel(b);
            }
            return;
        }
        b->panel = 0; dirty(b); return;
    }

    if (y < 32 * s) {
        if (x > b->w - 40 * s) cb_window_close(b->window);
        else if (x > b->w - 78 * s) cb_window_maximize(b->window);
        else if (x > b->w - 114 * s) cb_window_minimize(b->window);
        else if (cb_prefs_get_bool(&b->prefs, "browser.tabs.show_bar", true) && b->tab_count > 1) {
            double strip_x = 42 * s, strip_w = fmax(80 * s, b->w - 165 * s);
            double tab_w = fmin(190 * s, (strip_w - 28 * s) / (double)b->tab_count);
            double plus_x = strip_x + b->tab_count * tab_w + 2 * s;
            if (x >= strip_x && x < strip_x + b->tab_count * tab_w) {
                unsigned idx = (unsigned)((x - strip_x) / tab_w);
                double tx = strip_x + idx * tab_w;
                if (x >= tx + tab_w - 22 * s) close_tab(b, idx);
                else switch_tab(b, idx);
            } else if (x >= plus_x && x < plus_x + 26 * s) {
                new_tab(b);
            } else cb_window_move(b->window);
        } else cb_window_move(b->window);
        return;
    }

    if (x >= b->w - 7 && y >= b->h - 7) { cb_window_resize(b->window, 10); return; }

    if (y < b->bar_y) {
        if (x < 42 * s) go(b, -1);
        else if (x < 78 * s) go(b, 1);
        else if (x < 120 * s) {
            if (loading(b)) {
                reset_resources_tab(t); stop_worker(&t->net); stop_worker(&t->render);
                t->busy = false; t->ready = false; t->layout_pending = false;
                snprintf(t->status, sizeof(t->status), "Loading stopped");
            } else navigate(b, t->url, false, false);
        } else if (x < 166 * s) navigate(b, b->config.homepage, true, false);
        else if (x < b->w - 150 * s) {
            blur_page(b); b->address_focus = true; b->find_focus = false; b->select_all = true;
            b->cursor = strlen(t->address); b->suggestion_count = 0; b->suggestion_selected = -1;
        } else if (x < b->w - 114 * s) bookmark_toggle(b);
        else if (x < b->w - 70 * s) new_tab(b);
        else panel_open(b, 1);
        dirty(b); return;
    }

    /* Bookmarks bar clicks */
    if (show_bookmarks_bar(b) && y < b->view_y) {
        double bx = 12 * s;
        if (x >= bx && x < bx + 112 * s) { navigate(b, "about:config", true, false); return; }
        bx += 116 * s;
        for (size_t i = 0; i < b->bm_count && i < MAX_BOOKMARK_BAR && bx < b->w - 90 * s; i++) {
            const char *lbl = *b->bm_items[i].title ? b->bm_items[i].title : b->bm_items[i].url;
            double item_w = fmin(140 * s, fmax(60 * s, strlen(lbl) * 6.8 * s + 12 * s));
            if (x >= bx && x < bx + item_w) { navigate(b, b->bm_items[i].url, true, false); return; }
            bx += item_w + 10 * s;
        }
        return;
    }

    if (b->find_visible && x > b->w - 380 * s && y < b->view_y + 52 * s) {
        blur_page(b); b->find_focus = true; b->address_focus = false; b->suggestion_count = 0; return;
    }
    b->address_focus = false; b->find_focus = false; b->suggestion_count = 0;

    if (b->config_ui.active && !strcmp(t->url, "about:config") && y >= b->view_y && y < b->view_y + b->view_h) {
        int rc = cb_config_ui_click(&b->config_ui, &b->prefs, x, y - b->view_y, b->w, b->view_h, s);
        handle_config_ui_result(b, rc, NULL);
        dirty(b); return;
    }

    dirty(b);
    if (t->ready && y < b->view_y + b->view_h) interact(b, CB_INTERACT_CLICK, x, y - b->view_y + t->scroll, NULL);
}

static void insert(struct browser *b, const char *utf8) {
    struct tab *t = T(b);
    char *dst = b->find_focus ? t->find : t->address;
    size_t cap = b->find_focus ? sizeof(t->find) : sizeof(t->address), len = strlen(dst), n = strlen(utf8);
    if (!g_utf8_validate(utf8, -1, NULL)) return;
    for (const char *p = utf8; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p == 127) return;
    if (!b->find_focus && b->select_all) { dst[0] = 0; len = 0; b->cursor = 0; b->select_all = false; }
    size_t pos = b->find_focus ? len : b->cursor; if (pos > len) pos = len;
    if (len + n >= cap) return;
    memmove(dst + pos + n, dst + pos, len - pos + 1); memcpy(dst + pos, utf8, n); b->cursor = pos + n;
    if (b->find_focus) { t->find_y = -1; t->find_wrapping = false; }
    else update_suggestions(b);
    dirty(b);
}

static void settings_insert(struct browser *b, const char *value) {
    if (!g_utf8_validate(value, -1, NULL)) return;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) if (*p < 32 || *p == 127) return;
    size_t length = strlen(b->settings_text), count = strlen(value), pos = b->settings_cursor;
    if (b->settings_select_all) { length = pos = 0; }
    if (length + count >= sizeof b->settings_text) return;
    if (b->settings_select_all) { b->settings_text[0] = 0; b->settings_select_all = false; }
    memmove(b->settings_text + pos + count, b->settings_text + pos, length - pos + 1);
    memcpy(b->settings_text + pos, value, count); b->settings_cursor = pos + count; b->settings_error[0] = 0; dirty(b);
}

static void settings_edit_key(struct browser *b, xkb_keysym_t sym, const char *utf8, bool ctrl, bool alt) {
    xkb_keysym_t lower = xkb_keysym_to_lower(sym); size_t length = strlen(b->settings_text), pos = b->settings_cursor;
    if (ctrl && lower == XKB_KEY_w) cb_window_close(b->window);
    else if (sym == XKB_KEY_Escape) { b->settings_editing = false; b->settings_error[0] = 0; }
    else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) settings_edit_commit(b);
    else if (ctrl && lower == XKB_KEY_a) b->settings_select_all = true;
    else if (ctrl && (lower == XKB_KEY_c || lower == XKB_KEY_x)) {
        cb_window_copy(b->window, b->settings_text);
        if (lower == XKB_KEY_x) { b->settings_text[0] = 0; b->settings_cursor = 0; b->settings_select_all = false; }
    } else if (ctrl && lower == XKB_KEY_v) cb_window_paste(b->window);
    else if (sym == XKB_KEY_BackSpace || sym == XKB_KEY_Delete) {
        if (b->settings_select_all) { b->settings_text[0] = 0; b->settings_cursor = 0; b->settings_select_all = false; }
        else if (sym == XKB_KEY_BackSpace && pos) {
            size_t previous = pos - 1;
            while (previous && ((unsigned char)b->settings_text[previous] & 0xc0) == 0x80) previous--;
            memmove(b->settings_text + previous, b->settings_text + pos, length - pos + 1); b->settings_cursor = previous;
        } else if (sym == XKB_KEY_Delete && pos < length) {
            size_t next = pos + 1;
            while (next < length && ((unsigned char)b->settings_text[next] & 0xc0) == 0x80) next++;
            memmove(b->settings_text + pos, b->settings_text + next, length - next + 1);
        }
        b->settings_error[0] = 0;
    } else if (sym == XKB_KEY_Left || sym == XKB_KEY_Right || sym == XKB_KEY_Home || sym == XKB_KEY_End) {
        b->settings_select_all = false;
        if (sym == XKB_KEY_Home) pos = 0;
        else if (sym == XKB_KEY_End) pos = length;
        else if (sym == XKB_KEY_Left && pos) { pos--; while (pos && ((unsigned char)b->settings_text[pos] & 0xc0) == 0x80) pos--; }
        else if (sym == XKB_KEY_Right && pos < length) { pos++; while (pos < length && ((unsigned char)b->settings_text[pos] & 0xc0) == 0x80) pos++; }
        b->settings_cursor = pos;
    } else if (!ctrl && !alt && *utf8) settings_insert(b, utf8);
    dirty(b);
}

static void paste(void *data, const char *t) {
    struct browser *b = data;
    if (b->panel == 1) { if (b->settings_editing) settings_insert(b, t); return; }
    if (b->panel == 2 && !b->network_panel && t) {
        size_t len = strlen(b->repl_text), add = strlen(t);
        if (len + add < sizeof b->repl_text) { strcat(b->repl_text, t); b->repl_cursor = strlen(b->repl_text); dirty(b); }
        return;
    }
    if (b->config_ui.active && !strcmp(T(b)->url, "about:config") && !b->address_focus && !b->find_focus) {
        cb_config_ui_paste(&b->config_ui, &b->prefs, t);
        dirty(b); return;
    }
    if (b->address_focus || b->find_focus) insert(b, t);
    else interact(b, CB_INTERACT_TEXT, 0, 0, t);
}

static void eval_console_repl(struct browser *b) {
    struct tab *t = T(b);
    if (!*b->repl_text) return;
    char echo[1100]; snprintf(echo, sizeof echo, "> %s", b->repl_text);
    console_add_tab(b, t, echo);
    if (t->ready && t->render.socket >= 0 && strcmp(t->url, "about:config") != 0) {
        struct cb_message m = {.type = CB_WEB_EVAL, .fd = -1};
        snprintf(m.text, sizeof m.text, "%s", b->repl_text);
        cb_send(t->render.socket, &m);
    } else {
        console_add_tab(b, t, "Console REPL unavailable on this page.");
    }
    b->repl_text[0] = 0; b->repl_cursor = 0;
    dirty(b);
}

static void key(void *data, xkb_keysym_t sym, const char *utf8, bool ctrl, bool shift, bool alt) {
    struct browser *b = data; struct tab *t = T(b);
    xkb_keysym_t lower = xkb_keysym_to_lower(sym);

    if (b->ctx_open) { b->ctx_open = false; dirty(b); if (sym == XKB_KEY_Escape) return; }
    if (b->panel == 1 && b->settings_editing) { settings_edit_key(b, sym, utf8, ctrl, alt); return; }

    /* Global window/panel shortcuts */
    if (ctrl && shift && lower == XKB_KEY_p) { new_window(b, true); return; }
    if (ctrl && shift && lower == XKB_KEY_b) { navigate(b, "cube:bookmarks", true, false); return; }
    if (ctrl && shift && lower == XKB_KEY_o) {
        bool cur = show_bookmarks_bar(b);
        cb_prefs_set_from_string(&b->prefs, "browser.ui.show_bookmarks_bar", cur ? "false" : "true", NULL, 0);
        apply_prefs_live(b, false);
        return;
    }
    if (ctrl && shift && lower == XKB_KEY_t) { reopen_closed_tab(b); return; }
    if (ctrl && alt && lower == XKB_KEY_r) { toggle_reader_mode(b); return; }
    if (ctrl && lower == XKB_KEY_n) { new_window(b, b->private_mode); return; }
    if (ctrl && lower == XKB_KEY_u) { toggle_view_source(b); return; }
    if (ctrl && lower == XKB_KEY_p) { print_page_to_pdf(b); return; }
    if (ctrl && lower == XKB_KEY_d) { bookmark_toggle(b); return; }
    if (ctrl && sym == XKB_KEY_comma) { panel_open(b, 1); return; }
    if (sym == XKB_KEY_F12 || (ctrl && shift && lower == XKB_KEY_j)) { panel_open(b, 2); return; }
    if (ctrl && lower == XKB_KEY_j) { panel_open(b, 3); return; }
    if (ctrl && lower == XKB_KEY_s) { download_start(b); return; }

    /* Tab switching shortcuts */
    if (ctrl && (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Page_Down || sym == XKB_KEY_Page_Up)) {
        if (b->tab_count > 1) {
            bool prev = shift || sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Page_Up;
            switch_tab(b, (b->active_tab + b->tab_count + (prev ? -1 : 1)) % b->tab_count);
        }
        return;
    }
    if (ctrl && !alt && sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
        unsigned idx = (unsigned)(sym - XKB_KEY_1);
        if (sym == XKB_KEY_9 || idx >= b->tab_count) idx = b->tab_count - 1;
        switch_tab(b, idx);
        return;
    }

    if (b->panel && !(sym == XKB_KEY_F6 || (ctrl && (lower == XKB_KEY_l || lower == XKB_KEY_k || lower == XKB_KEY_w || lower == XKB_KEY_r)))) {
        if (sym == XKB_KEY_Escape) {
            if (b->panel == 3 && b->download_state == 1) download_cancel(b);
            else b->panel = 0;
        } else if (b->panel == 1) {
            if (sym == XKB_KEY_Left || sym == XKB_KEY_Right) {
                b->settings_category = (b->settings_category + (sym == XKB_KEY_Right ? 1 : 4)) % 5;
                b->panel_selected = 0; b->settings_error[0] = 0;
            } else if (sym == XKB_KEY_Up || sym == XKB_KEY_ISO_Left_Tab || (sym == XKB_KEY_Tab && shift))
                b->panel_selected = (b->panel_selected + setting_count(b) - 1) % setting_count(b);
            else if (sym == XKB_KEY_Down || sym == XKB_KEY_Tab)
                b->panel_selected = (b->panel_selected + 1) % setting_count(b);
            else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) panel_activate(b);
        } else if (b->panel == 2) {
            if (sym == XKB_KEY_Tab) { b->network_panel = !b->network_panel; b->panel_scroll = 0; b->repl_focus = false; }
            else if (sym == XKB_KEY_Down) b->panel_scroll = (unsigned)fmin(127, b->panel_scroll + 1);
            else if (sym == XKB_KEY_Up && b->panel_scroll) b->panel_scroll--;
            else if (!b->network_panel) {
                if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) eval_console_repl(b);
                else if (sym == XKB_KEY_BackSpace && b->repl_cursor > 0) {
                    size_t p = b->repl_cursor - 1;
                    while (p && ((unsigned char)b->repl_text[p] & 0xc0) == 0x80) p--;
                    b->repl_text[p] = 0; b->repl_cursor = p;
                } else if (ctrl && lower == XKB_KEY_v) cb_window_paste(b->window);
                else if (!ctrl && !alt && *utf8 && strlen(b->repl_text) + strlen(utf8) < sizeof b->repl_text) {
                    b->repl_focus = true;
                    strcat(b->repl_text, utf8); b->repl_cursor = strlen(b->repl_text);
                }
            }
        } else if (b->panel == 3 && ctrl && lower == XKB_KEY_c && *b->download_path) cb_window_copy(b->window, b->download_path);
        dirty(b); return;
    }

    if ((ctrl && (lower == XKB_KEY_l || lower == XKB_KEY_k)) || sym == XKB_KEY_F6) {
        b->panel = 0; blur_page(b); b->address_focus = true; b->find_focus = false;
        b->select_all = true; b->cursor = strlen(t->address);
        b->suggestion_count = 0; b->suggestion_selected = -1;
    } else if (ctrl && lower == XKB_KEY_t) new_tab(b);
    else if (ctrl && lower == XKB_KEY_w) close_tab(b, b->active_tab);
    else if (ctrl && lower == XKB_KEY_h) navigate(b, "cube:history", true, false);
    else if ((ctrl && lower == XKB_KEY_r) || sym == XKB_KEY_F5) navigate(b, t->url, false, false);
    else if (ctrl && lower == XKB_KEY_f && !(b->config_ui.active && !strcmp(t->url, "about:config"))) {
        blur_page(b); b->find_visible = true; b->find_focus = true; b->address_focus = false;
        t->find[0] = 0; t->find_y = -1; t->find_wrapping = false; t->find_index = 0; t->find_matches = 0;
    } else if (sym == XKB_KEY_F3) find_step(b, shift);
    else if (alt && sym == XKB_KEY_Left) go(b, -1);
    else if (alt && sym == XKB_KEY_Right) go(b, 1);
    else if (alt && sym == XKB_KEY_Home) navigate(b, b->config.homepage, true, false);
    else if (ctrl && (sym == XKB_KEY_plus || sym == XKB_KEY_equal || sym == XKB_KEY_minus || sym == XKB_KEY_0)) {
        struct cb_config next = b->config;
        next.zoom = sym == XKB_KEY_0 ? 1 : fmax(.5, fmin(3, b->zoom + (sym == XKB_KEY_minus ? -.1 : .1)));
        apply_preferences(b, &next, false);
    } else if (b->config_ui.active && !strcmp(t->url, "about:config") && !b->address_focus && !b->find_focus) {
        char copied[2048] = "";
        int rc = cb_config_ui_key(&b->config_ui, &b->prefs, sym, utf8, ctrl, shift, alt, copied, sizeof copied);
        handle_config_ui_result(b, rc, copied);
    } else if (sym == XKB_KEY_Escape) {
        blur_page(b); b->address_focus = b->find_focus = b->find_visible = false;
        b->suggestion_count = 0; b->suggestion_selected = -1;
        snprintf(t->address, sizeof(t->address), "%s", t->url);
    } else if (!ctrl && !alt && (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab)) {
        b->address_focus = b->find_focus = b->select_all = false;
        b->suggestion_count = 0; b->suggestion_selected = -1;
        interact(b, shift || sym == XKB_KEY_ISO_Left_Tab ? CB_INTERACT_PREVIOUS : CB_INTERACT_NEXT, 0, 0, NULL);
    } else if (ctrl && lower == XKB_KEY_v) cb_window_paste(b->window);
    else if (b->address_focus && ctrl && lower == XKB_KEY_c) cb_window_copy(b->window, t->address);
    else if ((b->address_focus || b->find_focus) && ctrl && lower == XKB_KEY_a) {
        if (b->address_focus) b->select_all = true; else t->find[0] = 0;
    } else if (b->address_focus || b->find_focus) {
        char *dst = b->find_focus ? t->find : t->address;
        size_t len = strlen(dst), pos = b->find_focus ? len : b->cursor;
        if (pos > len) pos = len;
        if (b->address_focus && b->suggestion_count > 0 && (sym == XKB_KEY_Down || sym == XKB_KEY_Up)) {
            if (sym == XKB_KEY_Down) b->suggestion_selected = (b->suggestion_selected + 1) % (int)b->suggestion_count;
            else b->suggestion_selected = b->suggestion_selected <= 0 ? (int)b->suggestion_count - 1 : b->suggestion_selected - 1;
        } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (b->find_focus) find_step(b, shift);
            else if (b->suggestion_selected >= 0 && (unsigned)b->suggestion_selected < b->suggestion_count) {
                char chosen[4096]; snprintf(chosen, sizeof chosen, "%s", b->suggestions[b->suggestion_selected].url);
                b->suggestion_count = 0; b->suggestion_selected = -1;
                navigate(b, chosen, true, false);
            } else {
                b->suggestion_count = 0; b->suggestion_selected = -1;
                navigate(b, t->address, true, false);
            }
        } else if (sym == XKB_KEY_BackSpace || sym == XKB_KEY_Delete) {
            if (b->find_focus) { t->find_y = -1; t->find_wrapping = false; }
            if (b->address_focus && b->select_all) { dst[0] = 0; b->cursor = 0; b->select_all = false; }
            else if (sym == XKB_KEY_BackSpace && pos) {
                size_t p = pos - 1;
                while (p && ((unsigned char)dst[p] & 0xc0) == 0x80) p--;
                memmove(dst + p, dst + pos, len - pos + 1); b->cursor = p;
            } else if (sym == XKB_KEY_Delete && pos < len) {
                size_t p = pos + 1;
                while (p < len && ((unsigned char)dst[p] & 0xc0) == 0x80) p++;
                memmove(dst + pos, dst + p, len - p + 1);
            }
            if (b->address_focus) update_suggestions(b);
        } else if (b->address_focus && (sym == XKB_KEY_Left || sym == XKB_KEY_Right || sym == XKB_KEY_Home || sym == XKB_KEY_End)) {
            b->select_all = false;
            if (sym == XKB_KEY_Home) pos = 0;
            else if (sym == XKB_KEY_End) pos = len;
            else if (sym == XKB_KEY_Left && pos) { pos--; while (pos && ((unsigned char)dst[pos] & 0xc0) == 0x80) pos--; }
            else if (sym == XKB_KEY_Right && pos < len) { pos++; while (pos < len && ((unsigned char)dst[pos] & 0xc0) == 0x80) pos++; }
            b->cursor = pos;
        } else if (!ctrl && !alt && *utf8) insert(b, utf8);
    } else if (ctrl && (lower == XKB_KEY_a || lower == XKB_KEY_c || lower == XKB_KEY_x)) {
        interact(b, CB_INTERACT_KEY, 0, 0, lower == XKB_KEY_a ? "select-all" : lower == XKB_KEY_c ? "copy" : "cut");
    } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) interact(b, CB_INTERACT_KEY, 0, 0, "enter");
    else if ((t->page_focus >= CB_FOCUS_EDIT || t->interaction_pending) &&
             (sym == XKB_KEY_Left || sym == XKB_KEY_Right || sym == XKB_KEY_Home || sym == XKB_KEY_End ||
              sym == XKB_KEY_BackSpace || sym == XKB_KEY_Delete || sym == XKB_KEY_space)) {
        const char *name = sym == XKB_KEY_Left ? "left" : sym == XKB_KEY_Right ? "right" : sym == XKB_KEY_Home ? "home" :
            sym == XKB_KEY_End ? "end" : sym == XKB_KEY_BackSpace ? "backspace" : sym == XKB_KEY_Delete ? "delete" : "space";
        interact(b, CB_INTERACT_KEY, 0, 0, name);
    } else if ((t->page_focus >= CB_FOCUS_EDIT || t->interaction_pending) && (sym == XKB_KEY_Down || sym == XKB_KEY_Up)) {
        interact(b, CB_INTERACT_KEY, 0, 0, sym == XKB_KEY_Down ? "down" : "up");
    } else if (sym == XKB_KEY_Down || sym == XKB_KEY_Up) {
        double step = (double)cb_prefs_get_int(&b->prefs, "browser.ui.scroll_step", 48);
        scroll(b, sym == XKB_KEY_Down ? step : -step);
    } else if (sym == XKB_KEY_Page_Down || sym == XKB_KEY_Page_Up || sym == XKB_KEY_space)
        scroll(b, (sym == XKB_KEY_Page_Up || shift ? -1 : 1) * b->view_h * .85);
    else if (sym == XKB_KEY_Home) { t->desired_scroll = 0; request_layout(b); }
    else if (sym == XKB_KEY_End) { t->desired_scroll = t->page_h; request_layout(b); }
    else if (!ctrl && !alt && *utf8) interact(b, CB_INTERACT_TEXT, 0, 0, utf8);
    dirty(b);
}

static void cleanup(struct browser *b) {
    stop_worker(&b->download);
    for (unsigned i = 0; i < b->tab_count; i++) { tab_free(b->tabs[i]); b->tabs[i] = NULL; }
    b->tab_count = 0;
    if (b->config.clear_on_exit && !b->private_mode) {
        if (b->session) cb_session_clear(b->session);
        if (cb_history_clear()) fprintf(stderr, "cube-browser: could not clear history on exit\n");
    }
    if (b->session) cb_session_close(b->session);
    free(b->bm_items); b->bm_items = NULL;
    if (b->window) cb_window_free(b->window);
}

static void usage(void) {
    puts("Cube Browser " CB_VERSION " — Wayland-native browser\n"
         "Usage: cube-browser [--private] [--console] [--settings] [--] [URL | HTML-or-image-file]\n"
         "       cube-browser [--timeout SECONDS] --render URL OUTPUT.png [WIDTHxHEIGHT]\n"
         "       cube-browser [--timeout SECONDS] --pdf URL OUTPUT.pdf\n"
         "       cube-browser [--timeout SECONDS] --dump URL\n"
         "       cube-browser --list-prefs | --get-pref KEY | --set-pref KEY=VALUE | --reset-pref KEY\n"
         "       cube-browser --check [--json]\n"
         "       cube-browser --quit-after SECONDS [URL]\n"
         "Ctrl+L/K/F6 address, Alt+Home home, Ctrl+T/W/Shift+T tabs, Ctrl+Tab/1..9 switch tabs, Ctrl+N window.\n"
         "Ctrl+H history, Ctrl+D bookmark, Ctrl+Shift+B bookmarks, Ctrl+Shift+O bookmarks bar, Ctrl+Shift+P private.\n"
         "Ctrl+F/F3/Shift+F3 find, Ctrl+R/F5 reload, Ctrl+U source, Ctrl+Alt+R reader, Ctrl+P PDF.\n"
         "Ctrl+comma settings, about:config all preferences, F12 DevTools REPL/network, Ctrl+S save, Ctrl+J downloads.");
}

static int health_check(const char *directory, bool json) {
    int failures = 0; char path[PATH_MAX]; struct stat st;
    const char *workers[] = {"cube-renderd", "cube-netd"};
    bool worker_ok[2] = {false, false};
    for (unsigned i = 0; i < 2; i++) {
        int n = snprintf(path, sizeof path, "%s/%s", directory, workers[i]);
        worker_ok[i] = n > 0 && (size_t)n < sizeof path && !stat(path, &st) && S_ISREG(st.st_mode) && !access(path, X_OK);
        failures += !worker_ok[i];
    }
    bool ca = !stat(CB_CA_BUNDLE, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && !access(CB_CA_BUNDLE, R_OK);
    failures += !ca;
    int abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    failures += abi < 3;
    const char *display = getenv("WAYLAND_DISPLAY"), *runtime = getenv("XDG_RUNTIME_DIR"), *socket = getenv("WAYLAND_SOCKET");
    bool wayland = socket && *socket;
    if (display && *display) {
        int n = display[0] == '/' ? snprintf(path, sizeof path, "%s", display) : snprintf(path, sizeof path, "%s/%s", runtime ? runtime : "", display);
        wayland = n > 0 && (size_t)n < sizeof path && !stat(path, &st) && S_ISSOCK(st.st_mode);
    }
    if (json) {
        printf("{\"version\":\"%s\",\"workers\":{\"%s\":%s,\"%s\":%s},\"ca_bundle\":%s,\"landlock_abi\":%d,\"wayland\":%s,\"ok\":%s}\n",
               CB_VERSION, workers[0], worker_ok[0] ? "true" : "false", workers[1], worker_ok[1] ? "true" : "false",
               ca ? "true" : "false", abi, wayland ? "true" : "false", failures == 0 ? "true" : "false");
        return failures ? 1 : 0;
    }
    puts("Cube Browser " CB_VERSION " · installation check");
    for (unsigned i = 0; i < 2; i++) printf("%s: %s\n", workers[i], worker_ok[i] ? "OK" : "MISSING or not executable");
    printf("HTTPS certificates: %s\n", ca ? "OK" : "MISSING (install ca-certificates)");
    printf("Worker filesystem sandbox: Landlock ABI %d%s\n", abi, abi >= 3 ? " (OK)" : " (requires ABI 3 or newer)");
    printf("Desktop: %s\n", wayland ? "Wayland socket available" : "No Wayland socket · use a Wayland session for windows; --render/--dump work headlessly");
    puts("This checks installation prerequisites; run --dump cube:home to exercise the worker sandboxes.");
    return failures ? 1 : 0;
}

static int cli_prefs_command(struct cb_prefs *prefs, const char *mode, const char *arg) {
    char err[256];
    if (!strcmp(mode, "list")) {
        size_t n = cb_prefs_count(prefs);
        for (size_t i = 0; i < n; i++) {
            const struct cb_pref *p = cb_prefs_at(prefs, i);
            char val[CB_PREF_VAL_MAX];
            cb_prefs_format_value(p, val, sizeof val);
            printf("%s = %s (%s%s%s)\n", p->key, val, cb_prefs_type_name(p->type),
                   p->modified ? ", modified" : "", p->custom ? ", custom" : "");
        }
        return 0;
    }
    if (!strcmp(mode, "get")) {
        const struct cb_pref *p = cb_prefs_find(prefs, arg);
        if (!p) { fprintf(stderr, "Preference not found: %s\n", arg); return 1; }
        char val[CB_PREF_VAL_MAX];
        cb_prefs_format_value(p, val, sizeof val);
        puts(val);
        return 0;
    }
    if (!strcmp(mode, "set")) {
        const char *eq = strchr(arg, '=');
        if (!eq || eq == arg) { fprintf(stderr, "Expected KEY=VALUE\n"); return 2; }
        char key[CB_PREF_KEY_MAX];
        size_t klen = (size_t)(eq - arg);
        if (klen >= sizeof key) { fprintf(stderr, "Preference key is too long\n"); return 1; }
        memcpy(key, arg, klen); key[klen] = 0;
        if (cb_prefs_find(prefs, key)) {
            if (cb_prefs_set_from_string(prefs, key, eq + 1, err, sizeof err)) {
                fprintf(stderr, "cube-browser: %s\n", err); return 1;
            }
        } else {
            const char *v = eq + 1;
            enum cb_pref_type t = CB_PREF_STRING;
            if (!strcmp(v, "true") || !strcmp(v, "false")) t = CB_PREF_BOOL;
            else if (*v) {
                char *end = NULL;
                (void)strtoll(v, &end, 10);
                if (end && !*end) t = CB_PREF_INT;
                else {
                    end = NULL;
                    double dv = strtod(v, &end);
                    if (end && !*end && isfinite(dv)) t = CB_PREF_FLOAT;
                }
            }
            if (cb_prefs_add_custom(prefs, key, t, v, err, sizeof err)) {
                fprintf(stderr, "cube-browser: %s\n", err); return 1;
            }
        }
        if (cb_prefs_save(prefs, err, sizeof err)) {
            fprintf(stderr, "cube-browser: %s\n", err); return 1;
        }
        return 0;
    }
    if (!strcmp(mode, "reset")) {
        if (!strcmp(arg, "--all")) cb_prefs_reset_all(prefs);
        else if (cb_prefs_reset(prefs, arg)) { fprintf(stderr, "Preference not found: %s\n", arg); return 1; }
        if (cb_prefs_save(prefs, err, sizeof err)) {
            fprintf(stderr, "cube-browser: %s\n", err); return 1;
        }
        return 0;
    }
    return 2;
}

int main(int argc, char **argv) {
    unsetenv("DISPLAY"); signal(SIGPIPE, SIG_IGN); umask(077);
    struct browser *b = calloc(1, sizeof(*b));
    if (!b) return 1;
    b->download.socket = -1; b->w = 1120; b->h = 800; b->suggestion_selected = -1;
    ssize_t n = readlink("/proc/self/exe", b->executable, sizeof(b->executable) - 1);
    if (n < 0) { free(b); return 1; }
    b->executable[n] = 0;
    snprintf(b->directory, sizeof(b->directory), "%s", b->executable);
    char *slash = strrchr(b->directory, '/');
    if (!slash) { free(b); return 1; }
    *slash = 0;

    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) { usage(); free(b); return 0; }
    if (argc == 2 && !strcmp(argv[1], "--version")) { puts("cube-browser " CB_VERSION); free(b); return 0; }

    bool want_check = false, want_json = false, other_arg = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--")) break;
        if (!strcmp(argv[i], "--check")) want_check = true;
        else if (!strcmp(argv[i], "--json")) want_json = true;
        else other_arg = true;
    }
    if (want_check && !other_arg) { int rc = health_check(b->directory, want_json); free(b); return rc; }
    if (want_check || want_json) { usage(); free(b); return 2; }

    char error[256];
    cb_prefs_defaults(&b->prefs);
    if (cb_prefs_load(&b->prefs, error, sizeof(error))) fprintf(stderr, "cube-browser: %s\n", error);
    cb_prefs_sync_to_config(&b->prefs, &b->config);

    /* Quick preference CLI commands (no Wayland, no SQLite data dir) */
    if (argc == 2 && !strcmp(argv[1], "--list-prefs")) { int rc = cli_prefs_command(&b->prefs, "list", ""); free(b); return rc; }
    if (argc == 3 && !strcmp(argv[1], "--get-pref")) { int rc = cli_prefs_command(&b->prefs, "get", argv[2]); free(b); return rc; }
    if (argc == 3 && !strcmp(argv[1], "--set-pref")) { int rc = cli_prefs_command(&b->prefs, "set", argv[2]); free(b); return rc; }
    if (argc == 3 && !strcmp(argv[1], "--reset-pref")) { int rc = cli_prefs_command(&b->prefs, "reset", argv[2]); free(b); return rc; }

    cb_accessibility_load(&b->acc); b->scale = b->acc.ui_scale; b->zoom = b->config.zoom;
    const char *url = b->config.homepage, *output = NULL, *pdf_output = NULL;
    bool dump = false, positional = false, explicit_url = false, open_settings = false, timeout_set = false;
    double seconds = 0, timeout = 45.0; int width = 1120, height = 800;

    for (int i = 1; i < argc; i++) {
        if (positional) { if (explicit_url) { usage(); free(b); return 2; } url = argv[i]; explicit_url = true; continue; }
        if (!strcmp(argv[i], "--")) { positional = true; continue; }
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(); free(b); return 0; }
        else if (!strcmp(argv[i], "--version")) { puts("cube-browser " CB_VERSION); free(b); return 0; }
        else if (!strcmp(argv[i], "--console")) b->print_console = true;
        else if (!strcmp(argv[i], "--private")) b->private_mode = true;
        else if (!strcmp(argv[i], "--settings")) open_settings = true;
        else if (!strcmp(argv[i], "--render") && i + 2 < argc) {
            if (output || pdf_output || dump || explicit_url) { usage(); free(b); return 2; }
            explicit_url = true; url = argv[++i]; output = argv[++i]; b->private_mode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                char tail;
                if (sscanf(argv[++i], "%dx%d%c", &width, &height, &tail) != 2) { usage(); free(b); return 2; }
            }
        } else if (!strcmp(argv[i], "--pdf") && i + 2 < argc) {
            if (output || pdf_output || dump || explicit_url) { usage(); free(b); return 2; }
            explicit_url = true; url = argv[++i]; pdf_output = argv[++i]; b->private_mode = true;
        } else if (!strcmp(argv[i], "--dump") && i + 1 < argc) {
            if (output || pdf_output || dump || explicit_url) { usage(); free(b); return 2; }
            explicit_url = true; url = argv[++i]; dump = true; b->private_mode = true;
        } else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
            char *end; timeout = strtod(argv[++i], &end);
            if (*end || !isfinite(timeout) || timeout < 0.1 || timeout > 3600) { usage(); free(b); return 2; }
            timeout_set = true;
        } else if (!strcmp(argv[i], "--quit-after") && i + 1 < argc) {
            char *end; seconds = strtod(argv[++i], &end);
            if (*end || !isfinite(seconds) || seconds <= 0 || seconds > 3600) { free(b); return 2; }
        } else if (argv[i][0] == '-') { usage(); free(b); return 2; }
        else { if (explicit_url) { usage(); free(b); return 2; } url = argv[i]; explicit_url = true; }
    }
    if (timeout_set && !output && !pdf_output && !dump) {
        fprintf(stderr, "--timeout requires --render, --pdf, or --dump.\n"); free(b); return 2;
    }

    char local_url[4096];
    if (explicit_url && url[0] != '/' && !strchr(url, ':') && !access(url, F_OK)) {
        char *path = g_canonicalize_filename(url, NULL);
        if (strlen(path) >= sizeof local_url) { g_free(path); free(b); return 2; }
        snprintf(local_url, sizeof local_url, "%s", path); g_free(path); url = local_url;
    }
    if (width < 640 || height < 400 || width > 4096 || height > 4096) {
        fprintf(stderr, "Render size must be 640x400 through 4096x4096.\n"); free(b); return 2;
    }

    b->tabs[0] = tab_new();
    if (!b->tabs[0]) { free(b); return 1; }
    b->tab_count = 1; b->active_tab = 0;

    geometry(b, width, height);
    b->session = cb_session_open(b->private_mode);
    if (!b->session) { fprintf(stderr, "Cannot open browser site storage\n"); cleanup(b); free(b); return 1; }
    cb_session_configure(b->session, &b->config);
    cb_session_configure_prefs(b->session, &b->prefs);

    if (output || pdf_output || dump) {
        b->headless = true;
        if (open_settings) { fprintf(stderr, "--settings requires a browser window.\n"); cleanup(b); free(b); return 2; }
        navigate(b, url, true, false);
        double deadline = now() + timeout;
        struct tab *t = T(b);
        while ((loading(b) || t->layout_pending || t->relayout || t->anchor_needed || t->anchor_pending ||
                (t->script_busy && now() < t->script_settle)) && now() < deadline) {
            tick(b); poll(NULL, 0, 10);
        }
        if (!t->frame || loading(b) || t->layout_pending || t->relayout || t->anchor_needed || t->anchor_pending) {
            fprintf(stderr, "cube-browser: %s (no completed frame)\n", t->status);
            cleanup(b); free(b); return 1;
        }
        int result = t->error ? 1 : 0;
        if (dump) {
            struct cb_message m = {.type = CB_TEXT, .fd = -1}; cb_send(t->render.socket, &m);
            double until = now() + 5; bool got = false;
            while (now() < until) {
                struct pollfd fd = {t->render.socket, POLLIN, 0};
                if (poll(&fd, 1, 100) <= 0) continue;
                if (cb_recv(t->render.socket, &m) != 1) break;
                if (m.type == CB_TEXT_RESULT && m.fd >= 0) {
                    char *txt = NULL; size_t size = 0;
                    if (!cb_read_document(m.fd, &txt, &size)) { fwrite(txt, 1, size, stdout); free(txt); got = true; }
                    close(m.fd); break;
                }
                if (m.fd >= 0) close(m.fd);
            }
            if (!got) result = 1;
        } else if (pdf_output) {
            if (export_pdf(b, pdf_output)) result = 1;
        } else {
            cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
            cairo_t *cr = cairo_create(s); draw(b, cr, width, height); cairo_destroy(cr);
            if (cairo_surface_write_to_png(s, output) != CAIRO_STATUS_SUCCESS) result = 1;
            cairo_surface_destroy(s);
        }
        if (result) fprintf(stderr, "cube-browser: %s\n", t->status);
        cleanup(b); free(b); return result;
    }

    b->window = cb_window_new((struct cb_callbacks){draw, key, click, scroll, tick, paste, motion}, b);
    if (!b->window) {
        fprintf(stderr, "cube-browser: cannot connect to Wayland; run inside a Wayland desktop (including Whitecube), or use --render/--dump. Run --check for installation diagnostics.\n");
        cleanup(b); free(b); return 1;
    }
    navigate(b, url, true, false);
    if (open_settings) panel_open(b, 1);
    int result = cb_window_run(b->window, seconds);
    cleanup(b); free(b);
    return result;
}
