// cube-settings: whitecube's OS-wide settings panel.
// Native Wayland (xdg-shell), cairo + pango on shm buffers. No toolkit or permanent bus;
// no portals. Reads and changes go through cube-settings-helper (root changes via
// sudo); displays use wlr-output-management; desktop settings are plain files the
// compositor reloads within a second, with typed per-user dconf overrides.
//
//   cube-settings                     open the panel
//   cube-settings --page NAME         open on a page (network, display, ...)
//   cube-settings --render NAME FILE  draw one page to a PNG without a window
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <cairo.h>
#include <pango/pangocairo.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>
#include <linux/input-event-codes.h>
#include "xdg-shell-client.h"
#include "wlr-output-management-client.h"
#include "status-theme.h"
#include "desktop-state.h"
#include "native-preferences.h"
#include "native-input.h"

#define HELPER "/usr/libexec/whitecube/cube-settings-helper"
#define SUDO "/usr/bin/sudo"
#define SUSPEND_COMMAND "/usr/bin/whitecube-suspend"
#ifndef WHITECUBE_VERSION
#define WHITECUBE_VERSION "dev"
#endif
#define MAXF 10
#define MAXJOBS 24
#define MAXHITS 768
#define MAXHEADS 8
#define MAXMODES 96
#define FIELD_CAP 1024

static double S = 1.0; // UI scale from accessibility.json

// ------------------------------------------------------------------ utilities

static double now_s(void) {
	struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void copy(char *dst, size_t cap, const char *src) { g_strlcpy(dst, src ? src : "", cap); }
static const char *home_dir(void) { const char *h = getenv("HOME"); return h && *h ? h : "/tmp"; }

// Fixed desktop commands launch asynchronously with an exec-error handshake.
static void spawn_detached(const char *cmd);

// ------------------------------------------------------- helper output tables

struct row { char *f[MAXF]; int n; };
struct table {
	char *data; struct row *rows; int n;
	bool loading, loaded, needs_root; char err[256]; double stamp;
};
enum { T_NET, T_SCAN, T_POWER, T_SOUND, T_SYS, T_DISKS, T_USERS, T_UPDATES, T_ZONES,
	T_LAYOUTS, T_VARIANTS, T_SERVICES, T_FW, T_PRIVACY, T_BUS,
	T_ROOT, T_KERNEL, T_LOWLEVEL, T_SVCLOG, T_COUNT };
static struct table tables[T_COUNT];

static void table_set(struct table *t, const char *out) {
	free(t->data); free(t->rows);
	t->data = strdup(out ? out : ""); t->rows = NULL; t->n = 0;
	if (!t->data) return;
	int cap = 0;
	for (char *line = t->data, *next; line && *line; line = next) {
		next = strchr(line, '\n');
		if (next) *next++ = 0;
		if (!*line) continue;
		if (t->n == cap) {
			int ncap = cap ? cap * 2 : 64;
			struct row *nr = realloc(t->rows, (size_t)ncap * sizeof(*t->rows));
			if (!nr) break;
			t->rows = nr; cap = ncap;
		}
		struct row *r = &t->rows[t->n++];
		r->n = 0;
		for (char *f = line, *tab; f && r->n < MAXF; f = tab) {
			tab = strchr(f, '\t');
			if (tab) *tab++ = 0;
			r->f[r->n++] = f;
		}
		for (int i = r->n; i < MAXF; i++) r->f[i] = "";
	}
	t->loaded = true; t->needs_root = false; t->err[0] = 0; t->stamp = now_s();
}
// Field 2 of the first row whose fields 0 and 1 match.
static const char *tv(int t, const char *type, const char *key) {
	for (int i = 0; i < tables[t].n; i++) {
		struct row *r = &tables[t].rows[i];
		if (!strcmp(r->f[0], type) && !strcmp(r->f[1], key)) return r->f[2];
	}
	return "";
}
static bool yes(const char *v) { return !strcmp(v, "yes"); }

// ------------------------------------------------------------------- jobs

enum priv { P_USER, P_FREE, P_PASS, P_PRIVACY, P_PREFS, P_SUSPEND, P_LAUNCH };
static char preferences_helper[PATH_MAX];
// User-only helper, separate from the privileged system helper and sudo policy.
static char privacy_helper[PATH_MAX];
// Unprivileged reads can use a repo-local helper when running from build/, while
// sudo always targets the pinned system HELPER path required by sudoers.
static char user_helper[PATH_MAX] = HELPER;
static void find_privacy_helper(void) {
	char executable[PATH_MAX - 32];
	ssize_t n = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
	if (n > 0) {
		executable[n] = 0;
		char *slash = strrchr(executable, '/');
		if (slash) {
			*slash = 0;
			snprintf(privacy_helper, sizeof(privacy_helper), "%s/cube-privacy", executable);
			if (access(privacy_helper, X_OK) == 0) return;
			// Development binaries live in build/ alongside the source directory.
			if (!strcmp(slash + 1, "cube-settings") && (slash = strrchr(executable, '/')) && !strcmp(slash + 1, "build")) {
				*slash = 0;
				snprintf(privacy_helper, sizeof(privacy_helper), "%s/cube-privacy", executable);
				if (access(privacy_helper, X_OK) == 0) return;
			}
		}
	}
	snprintf(privacy_helper, sizeof(privacy_helper), "%s/.local/bin/cube-privacy", home_dir());
}
static void find_user_helper(void) {
	copy(user_helper, sizeof(user_helper), HELPER);
	char exe[PATH_MAX];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0) return;
	exe[n] = 0;
	char *dir = g_path_get_dirname(exe);
	const char *rel[] = {"../libexec/cube-settings-helper", "../../libexec/cube-settings-helper"};
	for (size_t i = 0; i < sizeof(rel) / sizeof(rel[0]); i++) {
		char cand[PATH_MAX];
		snprintf(cand, sizeof(cand), "%s/%s", dir, rel[i]);
		if (access(cand, R_OK) == 0) { copy(user_helper, sizeof(user_helper), cand); break; }
	}
	g_free(dir);
}

enum chain { C_NONE, C_CONNECT_ADDED };
struct pending {
	bool used; char label[96]; enum priv priv; enum chain chain;
	char args[8][FIELD_CAP]; int nargs; char input[12288];
};

#define MAX_JOB_OUT (4 * 1024 * 1024)
struct job {
	bool used, reaped, timed_out; pid_t pid; int status; int out, err; int table; enum priv priv; enum chain chain;
	double deadline;
	char *obuf; size_t olen, ocap; char ebuf[2048]; size_t elen; char label[96];
	struct pending retry;
};
static struct job jobs[MAXJOBS];
static char g_password[256];
static bool g_have_password;

enum toast_kind { TOAST_INFO, TOAST_OK, TOAST_ERR };
static void toast(const char *fmt, ...);
static void toast_ok(const char *fmt, ...);
static void toast_err(const char *fmt, ...);
static void request_redraw(void);
static void refresh_page(bool force);
static void cfg_load(void);
static void job_start_pending(struct pending *p);

// ------------------------------------------------ smart root session manager

enum root_state {
	ROOT_UNKNOWN,
	ROOT_DIRECT,      // running as euid == 0
	ROOT_NOPASSWD,    // passwordless root available via sudo -n
	ROOT_UNLOCKING,   // authenticating persistent root helper session
	ROOT_UNLOCKED,    // persistent authenticated root helper session active
	ROOT_LOCKED,      // password needed for root actions
	ROOT_UNAVAILABLE, // sudo or root helper missing / unsafe
};
#define ROOT_IDLE_LIMIT 600.0
#define ROOT_QSIZE 16
struct root_qitem { int table; struct pending p; };
static struct {
	enum root_state state;
	pid_t pid;
	int in_fd, out_fd, err_fd;
	char *obuf; size_t olen, ocap;
	char ebuf[2048]; size_t elen;
	double last_used, deadline;
	bool legacy_fallback, stale_helper, nopasswd_free, has_active;
	int next_req_id, active_req_id, active_table;
	struct pending active_req, after_unlock;
	struct root_qitem q[ROOT_QSIZE];
	int q_head, q_tail, q_count;
	char sudoers_state[32];
} rs = { .in_fd = -1, .out_fd = -1, .err_fd = -1, .active_table = -1 };

static bool root_has_full_access(void) {
	return rs.state == ROOT_DIRECT || rs.state == ROOT_NOPASSWD || rs.state == ROOT_UNLOCKED;
}
static bool root_session_busy_table(int table) {
	if (rs.has_active && rs.active_table == table) return true;
	for (int i = 0; i < rs.q_count; i++) {
		int idx = (rs.q_head + i) % ROOT_QSIZE;
		if (rs.q[idx].table == table) return true;
	}
	return false;
}
static bool root_session_has_action(void) {
	if (rs.state == ROOT_UNLOCKING) return true;
	if (rs.has_active && rs.active_table < 0) return true;
	for (int i = 0; i < rs.q_count; i++) {
		int idx = (rs.q_head + i) % ROOT_QSIZE;
		if (rs.q[idx].table < 0) return true;
	}
	return false;
}

static bool job_running(int table) {
	if (root_session_busy_table(table)) return true;
	for (int i = 0; i < MAXJOBS; i++) if (jobs[i].used && jobs[i].table == table) return true;
	return false;
}
static bool any_action_running(void) {
	if (root_session_has_action()) return true;
	for (int i = 0; i < MAXJOBS; i++) if (jobs[i].used && jobs[i].table < 0) return true;
	return false;
}
static const char *active_action_label(void) {
	if (rs.state == ROOT_UNLOCKING) return "Unlocking root";
	if (rs.has_active && rs.active_table < 0 && rs.active_req.label[0]) return rs.active_req.label;
	for (int i = 0; i < MAXJOBS; i++)
		if (jobs[i].used && jobs[i].table < 0 && jobs[i].label[0]) return jobs[i].label;
	return NULL;
}

static bool json_append(char *dst, size_t cap, size_t *used, const char *s) {
	size_t n = strlen(s);
	if (*used + n >= cap) return false;
	memcpy(dst + *used, s, n);
	*used += n;
	dst[*used] = 0;
	return true;
}
static bool json_append_str(char *dst, size_t cap, size_t *used, const char *s) {
	if (!json_append(dst, cap, used, "\"")) return false;
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		char esc[8];
		if (*p == '"') copy(esc, sizeof(esc), "\\\"");
		else if (*p == '\\') copy(esc, sizeof(esc), "\\\\");
		else if (*p == '\n') copy(esc, sizeof(esc), "\\n");
		else if (*p == '\r') copy(esc, sizeof(esc), "\\r");
		else if (*p == '\t') copy(esc, sizeof(esc), "\\t");
		else if (*p < 0x20) snprintf(esc, sizeof(esc), "\\u%04x", *p);
		else { esc[0] = (char)*p; esc[1] = 0; }
		if (!json_append(dst, cap, used, esc)) return false;
	}
	return json_append(dst, cap, used, "\"");
}
static const char *json_find_key(const char *json, const char *key) {
	char needle[64];
	snprintf(needle, sizeof(needle), "\"%s\"", key);
	size_t klen = strlen(needle);
	for (const char *p = json; *p; p++) {
		if (*p == '"') {
			if (!strncmp(p, needle, klen)) {
				const char *q = p + klen;
				while (*q == ' ' || *q == '\t') q++;
				if (*q == ':') {
					q++;
					while (*q == ' ' || *q == '\t') q++;
					return q;
				}
			}
			p++;
			while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
			if (!*p) break;
		}
	}
	return NULL;
}
static bool json_get_bool(const char *json, const char *key, bool *out) {
	const char *v = json_find_key(json, key);
	if (!v) return false;
	if (!strncmp(v, "true", 4)) { *out = true; return true; }
	if (!strncmp(v, "false", 5)) { *out = false; return true; }
	return false;
}
static bool json_get_int(const char *json, const char *key, int *out) {
	const char *v = json_find_key(json, key);
	if (!v || (*v != '-' && !isdigit((unsigned char)*v))) return false;
	*out = atoi(v);
	return true;
}
static char *json_get_string_alloc(const char *json, const char *key) {
	const char *v = json_find_key(json, key);
	if (!v || *v != '"') return strdup("");
	v++;
	size_t cap = 256, len = 0;
	char *out = malloc(cap);
	if (!out) return NULL;
	while (*v && *v != '"') {
		unsigned char ch = (unsigned char)*v++;
		char tmp[8]; size_t tlen = 0;
		if (ch == '\\' && *v) {
			char e = *v++;
			if (e == 'n') { tmp[0] = '\n'; tlen = 1; }
			else if (e == 'r') { tmp[0] = '\r'; tlen = 1; }
			else if (e == 't') { tmp[0] = '\t'; tlen = 1; }
			else if (e == '"' || e == '\\' || e == '/') { tmp[0] = e; tlen = 1; }
			else if (e == 'u' && isxdigit((unsigned char)v[0]) && isxdigit((unsigned char)v[1]) &&
			         isxdigit((unsigned char)v[2]) && isxdigit((unsigned char)v[3])) {
				char hx[5] = {v[0], v[1], v[2], v[3], 0};
				unsigned cp = (unsigned)strtoul(hx, NULL, 16);
				v += 4;
				if (cp < 0x80) { tmp[0] = (char)cp; tlen = 1; }
				else if (cp < 0x800) { tmp[0] = (char)(0xC0 | (cp >> 6)); tmp[1] = (char)(0x80 | (cp & 0x3F)); tlen = 2; }
				else { tmp[0] = (char)(0xE0 | (cp >> 12)); tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); tmp[2] = (char)(0x80 | (cp & 0x3F)); tlen = 3; }
			} else { tmp[0] = e; tlen = 1; }
		} else { tmp[0] = (char)ch; tlen = 1; }
		if (len + tlen + 1 > cap) {
			if (cap > MAX_JOB_OUT) break;
			size_t ncap = cap * 2;
			char *nb = realloc(out, ncap);
			if (!nb) break;
			out = nb; cap = ncap;
		}
		memcpy(out + len, tmp, tlen);
		len += tlen;
	}
	out[len] = 0;
	return out;
}

static bool write_all_fd(int fd, const char *buf, size_t len) {
	for (size_t off = 0; off < len; ) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w > 0) off += (size_t)w;
		else if (w < 0 && errno == EINTR) continue;
		else return false;
	}
	return true;
}

static void root_session_enqueue(int table, const struct pending *p);
static void open_password_modal(const struct pending *p, const char *err_msg);
static void root_session_lock(const char *reason);

static void root_sync_from_table(void) {
	if (!tables[T_ROOT].loaded || tables[T_ROOT].err[0]) return;
	rs.nopasswd_free = yes(tv(T_ROOT, "root", "nopasswd_free"));
	rs.stale_helper = yes(tv(T_ROOT, "root", "helper_stale"));
	const char *sv = tv(T_ROOT, "root", "sudoers_verified");
	if (!*sv) sv = tv(T_ROOT, "root", "sudoers_state");
	if (*sv) copy(rs.sudoers_state, sizeof(rs.sudoers_state), sv);
	if (geteuid() == 0) { rs.state = ROOT_DIRECT; return; }
	if (rs.state == ROOT_UNLOCKED || rs.state == ROOT_UNLOCKING) return;
	if (!yes(tv(T_ROOT, "root", "sudo_ok")) || strcmp(tv(T_ROOT, "root", "helper_state"), "ok") != 0) {
		rs.state = ROOT_UNAVAILABLE;
	} else if (yes(tv(T_ROOT, "root", "nopasswd_root"))) {
		rs.state = ROOT_NOPASSWD;
	} else {
		rs.state = ROOT_LOCKED;
	}
}

static bool job_launch(int table, const char *label, enum priv priv, enum chain chain, const char *input,
		       int nargs, char args[][FIELD_CAP]) {
	if ((priv == P_FREE || priv == P_PASS) && rs.state == ROOT_UNLOCKED) {
		struct pending p = {0};
		p.used = true; p.priv = priv; p.chain = chain; p.nargs = nargs;
		copy(p.label, sizeof(p.label), label);
		for (int i = 0; i < nargs && i < 8; i++) copy(p.args[i], FIELD_CAP, args[i]);
		if (input) copy(p.input, sizeof(p.input), input);
		root_session_enqueue(table, &p);
		return true;
	}
	int slot = -1;
	for (int i = 0; i < MAXJOBS; i++) if (!jobs[i].used) { slot = i; break; }
	if (slot < 0) return false;
	int in[2] = {-1, -1}, out[2] = {-1, -1}, err[2] = {-1, -1};
	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC)) {
		for (int i = 0; i < 2; i++) { if (in[i] >= 0) close(in[i]); if (out[i] >= 0) close(out[i]); if (err[i] >= 0) close(err[i]); }
		return false;
	}
	const char *argv[18]; int a = 0;
	bool feed_pass = false;
	if (priv == P_FREE) {
		if (rs.state != ROOT_DIRECT) { argv[a++] = SUDO; argv[a++] = "-n"; argv[a++] = "--"; }
	} else if (priv == P_PASS) {
		if (rs.state == ROOT_DIRECT) {
			/* direct root */
		} else if (rs.state == ROOT_NOPASSWD && !g_have_password) {
			argv[a++] = SUDO; argv[a++] = "-n"; argv[a++] = "--";
		} else {
			/* -k forces sudo to always read the password line from stdin so it never leaks to helper stdin */
			argv[a++] = SUDO; argv[a++] = "-k"; argv[a++] = "-S"; argv[a++] = "-p"; argv[a++] = ""; argv[a++] = "--";
			feed_pass = true;
		}
	}
	if (priv == P_USER && access(user_helper, X_OK) != 0 && access(user_helper, R_OK) == 0) {
		argv[a++] = "/usr/bin/python3"; argv[a++] = "-I"; argv[a++] = user_helper;
	} else {
		argv[a++] = priv == P_SUSPEND ? SUSPEND_COMMAND
			: priv == P_PREFS ? preferences_helper
			: priv == P_PRIVACY ? privacy_helper
			: priv == P_USER ? user_helper : HELPER;
	}
	for (int i = 0; i < nargs && a < 17; i++) argv[a++] = args[i];
	argv[a] = NULL;
	pid_t pid = fork();
	if (pid < 0) {
		for (int i = 0; i < 2; i++) { close(in[i]); close(out[i]); close(err[i]); }
		return false;
	}
	if (pid == 0) {
		setsid();
		sigset_t empty; sigemptyset(&empty); sigprocmask(SIG_SETMASK, &empty, NULL);
		dup2(in[0], 0); dup2(out[1], 1); dup2(err[1], 2);
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		execv(argv[0], (char *const *)argv);
		fprintf(stderr, "cannot run %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	close(in[0]); close(out[1]); close(err[1]);
	char feed[12800]; size_t len = 0;
	if (feed_pass) {
		int k = snprintf(feed, sizeof(feed), "%s\n", g_password);
		if (k > 0) len = (size_t)k < sizeof(feed) ? (size_t)k : sizeof(feed) - 1;
	}
	if (input && len + 1 < sizeof(feed)) {
		int k = snprintf(feed + len, sizeof(feed) - len, "%s", input);
		if (k > 0) {
			size_t add = (size_t)k < sizeof(feed) - len ? (size_t)k : sizeof(feed) - len - 1;
			len += add;
		}
	}
	if (len > 0) write_all_fd(in[1], feed, len);
	explicit_bzero(feed, sizeof(feed));
	if (feed_pass) { explicit_bzero(g_password, sizeof(g_password)); g_have_password = false; }
	close(in[1]);
	fcntl(out[0], F_SETFL, O_NONBLOCK); fcntl(err[0], F_SETFL, O_NONBLOCK);
	struct job *j = &jobs[slot];
	memset(j, 0, sizeof(*j));
	j->used = true; j->pid = pid; j->out = out[0]; j->err = err[0]; j->table = table; j->priv = priv; j->chain = chain;
	j->deadline = now_s() + (table >= 0 ? 35 : 65);
	copy(j->label, sizeof(j->label), label);
	if (table < 0 && priv == P_FREE) {
		j->retry.used = true; j->retry.priv = P_PASS; j->retry.chain = chain; j->retry.nargs = nargs;
		copy(j->retry.label, sizeof(j->retry.label), label);
		for (int i = 0; i < nargs && i < 8; i++) copy(j->retry.args[i], FIELD_CAP, args[i]);
		if (input) copy(j->retry.input, sizeof(j->retry.input), input);
	}
	if (table >= 0) tables[table].loading = true;
	request_redraw();
	return true;
}

// Load a helper read into a table (no-op while one is already running).
static void load(int table, enum priv priv, int nargs, ...) {
	if (job_running(table)) return;
	char args[8][FIELD_CAP] = {{0}};
	va_list ap; va_start(ap, nargs);
	for (int i = 0; i < nargs && i < 8; i++) copy(args[i], FIELD_CAP, va_arg(ap, const char *));
	va_end(ap);
	job_launch(table, "", priv, C_NONE, NULL, nargs, args);
}

// Modal dialogs: password prompt, confirmation, Wi-Fi, profile import/export.
enum modal_kind { M_NONE, M_PASSWORD, M_CONFIRM, M_ADD_WIFI, M_PROFILE_EXPORT, M_PROFILE_IMPORT };
struct field { char buf[FIELD_CAP]; int cursor; bool cursor_init; bool select_all; int scroll_px; uint32_t tracked_hash; };
static struct {
	enum modal_kind kind; char title[128], text[256], ok_label[32], err[256];
	struct pending pending; struct field a, b; bool danger, need_focus;
} modal;

static uint32_t field_hash(const char *s) {
	uint32_t h = 2166136261u;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) h = (h ^ *p) * 16777619u;
	return h;
}
static void field_set(struct field *f, const char *s) {
	copy(f->buf, sizeof(f->buf), s);
	f->cursor = (int)strlen(f->buf);
	f->cursor_init = true;
	f->select_all = false;
	f->scroll_px = 0;
	f->tracked_hash = field_hash(f->buf);
}

static void open_password_modal(const struct pending *p, const char *err_msg) {
	modal.kind = M_PASSWORD;
	if (p) modal.pending = *p;
	else memset(&modal.pending, 0, sizeof(modal.pending));
	field_set(&modal.a, "");
	copy(modal.err, sizeof(modal.err), err_msg ? err_msg : "");
	copy(modal.title, sizeof(modal.title), "Administrator authentication");
	if (p && p->used && p->label[0])
		snprintf(modal.text, sizeof(modal.text), "%s requires root privileges. Enter your password to unlock administrator access.", p->label);
	else
		copy(modal.text, sizeof(modal.text), "Enter your sudo password to unlock administrator access for this settings session (auto-locks after 10 min idle).");
	copy(modal.ok_label, sizeof(modal.ok_label), "Unlock");
	modal.danger = false;
	modal.need_focus = true;
	request_redraw();
}

static void run_pending(struct pending *p) {
	if (p->priv == P_PASS) {
		if (rs.state == ROOT_DIRECT || rs.state == ROOT_NOPASSWD || rs.state == ROOT_UNLOCKED) {
			job_start_pending(p);
			return;
		}
		if (!g_have_password) {
			open_password_modal(p, NULL);
			return;
		}
	}
	job_start_pending(p);
}
static void job_start_pending(struct pending *p) {
	if (!job_launch(-1, p->label, p->priv, p->chain, p->input[0] ? p->input : NULL, p->nargs, p->args))
		toast_err("Too many tasks running; try again");
	explicit_bzero(p->input, sizeof(p->input));
}
static void action(const char *label, enum priv priv, int nargs, ...) {
	struct pending p = {0};
	p.used = true; p.priv = priv; copy(p.label, sizeof(p.label), label);
	va_list ap; va_start(ap, nargs);
	for (int i = 0; i < nargs && i < 8; i++) copy(p.args[i], FIELD_CAP, va_arg(ap, const char *));
	va_end(ap);
	p.nargs = nargs;
	run_pending(&p);
}
static void confirm(const char *title, const char *text, const char *ok, bool danger, struct pending *p) {
	modal.kind = M_CONFIRM; modal.pending = *p; modal.danger = danger;
	modal.err[0] = 0; modal.need_focus = true;
	copy(modal.title, sizeof(modal.title), title); copy(modal.text, sizeof(modal.text), text);
	copy(modal.ok_label, sizeof(modal.ok_label), ok);
	request_redraw();
}
static struct pending make_pending(const char *label, enum priv priv, int nargs, ...) {
	struct pending p = {0};
	p.used = true; p.priv = priv; copy(p.label, sizeof(p.label), label);
	va_list ap; va_start(ap, nargs);
	for (int i = 0; i < nargs && i < 8; i++) copy(p.args[i], FIELD_CAP, va_arg(ap, const char *));
	va_end(ap);
	p.nargs = nargs;
	return p;
}

static const char *last_line(const char *s, char *buf, size_t cap) {
	buf[0] = 0;
	const char *end = s + strlen(s);
	while (end > s && (end[-1] == '\n' || end[-1] == ' ')) end--;
	const char *start = end;
	while (start > s && start[-1] != '\n') start--;
	snprintf(buf, cap, "%.*s", (int)(end - start), start);
	return buf;
}
static bool sudo_auth_failed(const char *err) {
	return strstr(err, "incorrect password") || strstr(err, "Sorry, try again") ||
	       strstr(err, "no password was provided") || strstr(err, "a password is required") ||
	       strstr(err, "is not in the sudoers") || strstr(err, "may not run sudo");
}
static bool helper_is_stale_err(const char *err) {
	return err && strstr(err, "usage: cube-settings-helper") != NULL;
}

static void complete_result(int table, enum priv priv, enum chain chain, const char *label,
			    bool ok, const char *out_text, const char *err_text, const struct pending *retry) {
	char line[256];
	if (table >= 0) {
		struct table *t = &tables[table];
		t->loading = false;
		if (ok) {
			table_set(t, out_text ? out_text : "");
			if (table == T_ROOT) root_sync_from_table();
		} else {
			t->loaded = true; t->stamp = now_s();
			if ((priv == P_FREE || priv == P_PASS) && sudo_auth_failed(err_text)) {
				t->needs_root = true;
				copy(t->err, sizeof(t->err), "Administrator access is required to view this section.");
			} else if (helper_is_stale_err(err_text)) {
				rs.stale_helper = true;
				copy(t->err, sizeof(t->err), "Installed /usr/libexec/whitecube/cube-settings-helper is older than this settings binary.");
			} else {
				t->needs_root = false;
				copy(t->err, sizeof(t->err), last_line(err_text, line, sizeof(line)));
			}
		}
	} else if (ok) {
		if (chain == C_CONNECT_ADDED && out_text) {
			char id[32] = "";
			const char *p = strstr(out_text, "ok\tnet-add\t");
			if (p && sscanf(p + 11, "%16[0-9a-f]", id) == 1) {
				struct pending c = make_pending("Connect", P_FREE, 2, "net-connect", id);
				job_start_pending(&c);
			}
		}
		cfg_load();
		toast_ok(priv == P_PREFS ? "%s: saved and verified" : "%s: done", label);
		refresh_page(true);
	} else {
		if (priv == P_FREE && retry && retry->used && sudo_auth_failed(err_text)) {
			open_password_modal(retry, "Password required to perform this action.");
			return;
		}
		if (priv == P_PASS && sudo_auth_failed(err_text)) {
			explicit_bzero(g_password, sizeof(g_password)); g_have_password = false;
			toast_err("Wrong password; %s was not changed", label);
		} else if (helper_is_stale_err(err_text)) {
			rs.stale_helper = true;
			toast_err("%s failed: installed root helper is outdated; install the updated cube-settings-helper", label);
		} else {
			toast_err("%s failed: %s", label, last_line(err_text, line, sizeof(line))[0] ? line : "unknown error");
		}
		refresh_page(true);
	}
	request_redraw();
}

static void root_session_send_next(void) {
	if (rs.state != ROOT_UNLOCKED || rs.has_active || rs.q_count == 0 || rs.in_fd < 0) return;
	struct root_qitem item = rs.q[rs.q_head];
	rs.q_head = (rs.q_head + 1) % ROOT_QSIZE;
	rs.q_count--;
	rs.has_active = true;
	rs.active_table = item.table;
	rs.active_req = item.p;
	rs.active_req_id = ++rs.next_req_id;
	rs.deadline = now_s() + (item.table >= 0 ? 35 : 65);
	rs.last_used = now_s();
	char msg[16384]; size_t used = 0;
	bool built = json_append(msg, sizeof(msg), &used, "{\"id\":");
	char idbuf[32]; snprintf(idbuf, sizeof(idbuf), "%d", rs.active_req_id);
	built &= json_append(msg, sizeof(msg), &used, idbuf);
	built &= json_append(msg, sizeof(msg), &used, ",\"cmd\":");
	built &= json_append_str(msg, sizeof(msg), &used, item.p.nargs > 0 ? item.p.args[0] : "");
	built &= json_append(msg, sizeof(msg), &used, ",\"args\":[");
	for (int i = 1; i < item.p.nargs; i++) {
		if (i > 1) built &= json_append(msg, sizeof(msg), &used, ",");
		built &= json_append_str(msg, sizeof(msg), &used, item.p.args[i]);
	}
	built &= json_append(msg, sizeof(msg), &used, "]");
	if (item.p.input[0]) {
		built &= json_append(msg, sizeof(msg), &used, ",\"stdin\":");
		built &= json_append_str(msg, sizeof(msg), &used, item.p.input);
	}
	built &= json_append(msg, sizeof(msg), &used, "}\n");
	explicit_bzero(item.p.input, sizeof(item.p.input));
	explicit_bzero(rs.active_req.input, sizeof(rs.active_req.input));
	if (!built || !write_all_fd(rs.in_fd, msg, used)) {
		explicit_bzero(msg, sizeof(msg));
		root_session_lock("Administrator session closed unexpectedly; unlock again");
		return;
	}
	explicit_bzero(msg, sizeof(msg));
	request_redraw();
}

static void root_session_enqueue(int table, const struct pending *p) {
	if (rs.q_count >= ROOT_QSIZE) {
		if (table >= 0) tables[table].loading = false;
		else toast_err("Too many administrator tasks queued; try again");
		return;
	}
	rs.q[rs.q_tail] = (struct root_qitem){ .table = table, .p = *p };
	rs.q_tail = (rs.q_tail + 1) % ROOT_QSIZE;
	rs.q_count++;
	if (table >= 0) tables[table].loading = true;
	root_session_send_next();
}

static void root_session_reset_fds(bool kill_child) {
	if (rs.in_fd >= 0) {
		if (rs.state == ROOT_UNLOCKED) {
			const char *bye = "{\"id\":0,\"cmd\":\"quit\",\"args\":[]}\n";
			(void)write_all_fd(rs.in_fd, bye, strlen(bye));
		}
		close(rs.in_fd); rs.in_fd = -1;
	}
	if (rs.out_fd >= 0) { close(rs.out_fd); rs.out_fd = -1; }
	if (rs.err_fd >= 0) { close(rs.err_fd); rs.err_fd = -1; }
	if (rs.pid > 0) {
		if (kill_child) kill(rs.pid, SIGTERM);
		waitpid(rs.pid, NULL, WNOHANG);
		rs.pid = 0;
	}
	free(rs.obuf); rs.obuf = NULL; rs.olen = rs.ocap = 0;
	rs.elen = 0; rs.ebuf[0] = 0;
}

static void root_session_lock(const char *reason) {
	if (rs.has_active && rs.active_table >= 0) tables[rs.active_table].loading = false;
	for (int i = 0; i < rs.q_count; i++) {
		int idx = (rs.q_head + i) % ROOT_QSIZE;
		if (rs.q[idx].table >= 0) tables[rs.q[idx].table].loading = false;
	}
	rs.has_active = false; rs.active_table = -1; rs.q_head = rs.q_tail = rs.q_count = 0;
	explicit_bzero(&rs.active_req, sizeof(rs.active_req));
	explicit_bzero(&rs.after_unlock, sizeof(rs.after_unlock));
	root_session_reset_fds(true);
	if (geteuid() == 0) rs.state = ROOT_DIRECT;
	else rs.state = ROOT_LOCKED;
	if (reason && *reason) toast("%s", reason);
	request_redraw();
}

static void root_session_unlock(const char *password, const struct pending *after) {
	if (rs.state == ROOT_UNLOCKING) return;
	if (rs.legacy_fallback) {
		if (after && after->used) {
			copy(g_password, sizeof(g_password), password);
			g_have_password = true;
			struct pending p = *after;
			modal.kind = M_NONE;
			job_start_pending(&p);
		} else {
			modal.kind = M_NONE;
			toast_err("Installed root helper predates session unlock; enter password per action");
		}
		return;
	}
	root_session_reset_fds(true);
	int in[2] = {-1, -1}, out[2] = {-1, -1}, err[2] = {-1, -1};
	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC)) {
		for (int i = 0; i < 2; i++) { if (in[i] >= 0) close(in[i]); if (out[i] >= 0) close(out[i]); if (err[i] >= 0) close(err[i]); }
		copy(modal.err, sizeof(modal.err), "Failed to create pipes for authentication.");
		return;
	}
	const char *argv[] = { SUDO, "-k", "-S", "-p", "", "--", HELPER, "session", NULL };
	pid_t pid = fork();
	if (pid < 0) {
		for (int i = 0; i < 2; i++) { close(in[i]); close(out[i]); close(err[i]); }
		copy(modal.err, sizeof(modal.err), "Failed to start sudo.");
		return;
	}
	if (pid == 0) {
		setsid();
		sigset_t empty; sigemptyset(&empty); sigprocmask(SIG_SETMASK, &empty, NULL);
		dup2(in[0], 0); dup2(out[1], 1); dup2(err[1], 2);
		signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL);
		execv(argv[0], (char *const *)argv);
		fprintf(stderr, "cannot run %s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	close(in[0]); close(out[1]); close(err[1]);
	char pwline[264];
	int k = snprintf(pwline, sizeof(pwline), "%s\n", password ? password : "");
	if (k > 0) write_all_fd(in[1], pwline, (size_t)k < sizeof(pwline) ? (size_t)k : sizeof(pwline) - 1);
	explicit_bzero(pwline, sizeof(pwline));
	fcntl(out[0], F_SETFL, O_NONBLOCK);
	fcntl(err[0], F_SETFL, O_NONBLOCK);
	rs.pid = pid;
	rs.in_fd = in[1];
	rs.out_fd = out[0];
	rs.err_fd = err[0];
	rs.state = ROOT_UNLOCKING;
	rs.deadline = now_s() + 20;
	rs.last_used = now_s();
	if (after && after->used) rs.after_unlock = *after;
	else memset(&rs.after_unlock, 0, sizeof(rs.after_unlock));
	modal.err[0] = 0;
	request_redraw();
}

static void root_session_handle_line(const char *line) {
	if (rs.state == ROOT_UNLOCKING) {
		bool ready = false;
		if (json_get_bool(line, "ready", &ready) && ready) {
			char *sstate = json_get_string_alloc(line, "sudoers");
			if (sstate && *sstate) copy(rs.sudoers_state, sizeof(rs.sudoers_state), sstate);
			free(sstate);
			rs.state = ROOT_UNLOCKED;
			rs.last_used = now_s();
			rs.deadline = 0;
			modal.kind = M_NONE; modal.err[0] = 0;
			explicit_bzero(modal.a.buf, sizeof(modal.a.buf));
			explicit_bzero(&modal.pending, sizeof(modal.pending));
			if (rs.after_unlock.used) {
				struct pending next = rs.after_unlock;
				explicit_bzero(&rs.after_unlock, sizeof(rs.after_unlock));
				root_session_enqueue(-1, &next);
			}
			for (int i = 0; i < T_COUNT; i++) if (tables[i].needs_root) { tables[i].needs_root = false; tables[i].loaded = false; }
			toast_ok("Administrator access unlocked (auto-locks after 10 min idle)");
			load(T_ROOT, P_USER, 1, "root-status");
			refresh_page(true);
			request_redraw();
		}
		return;
	}
	if (rs.state == ROOT_UNLOCKED && rs.has_active) {
		int id = 0; bool ok = false;
		json_get_int(line, "id", &id);
		json_get_bool(line, "ok", &ok);
		if (id != rs.active_req_id) return;
		char *sout = json_get_string_alloc(line, "stdout");
		char *serr = json_get_string_alloc(line, "stderr");
		int tbl = rs.active_table;
		struct pending done_req = rs.active_req;
		rs.has_active = false;
		rs.active_table = -1;
		rs.deadline = 0;
		rs.last_used = now_s();
		complete_result(tbl, done_req.priv, done_req.chain, done_req.label, ok, sout ? sout : "", serr ? serr : "", NULL);
		free(sout); free(serr);
		root_session_send_next();
	}
}

static void root_session_read(void) {
	if (rs.state != ROOT_UNLOCKING && rs.state != ROOT_UNLOCKED) return;
	char buf[4096];
	bool closed = false;
	for (;;) {
		bool progress = false;
		if (rs.out_fd >= 0) {
			ssize_t n = read(rs.out_fd, buf, sizeof(buf));
			if (n > 0) {
				size_t room = rs.olen < MAX_JOB_OUT ? MAX_JOB_OUT - rs.olen : 0;
				size_t take = (size_t)n < room ? (size_t)n : room;
				if (take > 0) {
					if (rs.olen + take + 1 > rs.ocap) {
						size_t ncap = (rs.olen + take + 1) * 2;
						if (ncap > MAX_JOB_OUT + 1) ncap = MAX_JOB_OUT + 1;
						char *nb = realloc(rs.obuf, ncap);
						if (nb) { rs.obuf = nb; rs.ocap = ncap; } else take = 0;
					}
					if (take > 0 && rs.obuf) {
						memcpy(rs.obuf + rs.olen, buf, take);
						rs.olen += take;
						rs.obuf[rs.olen] = 0;
					}
				}
				progress = true;
			} else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
				close(rs.out_fd); rs.out_fd = -1; closed = true;
			}
		}
		if (rs.err_fd >= 0) {
			ssize_t n = read(rs.err_fd, buf, sizeof(buf));
			if (n > 0) {
				size_t room = sizeof(rs.ebuf) - 1 - rs.elen;
				if ((size_t)n > room) {
					size_t drop = (size_t)n - room;
					if (drop > rs.elen) drop = rs.elen;
					memmove(rs.ebuf, rs.ebuf + drop, rs.elen - drop); rs.elen -= drop;
					room = sizeof(rs.ebuf) - 1 - rs.elen;
				}
				size_t take = (size_t)n < room ? (size_t)n : room;
				memcpy(rs.ebuf + rs.elen, buf + n - take, take);
				rs.elen += take; rs.ebuf[rs.elen] = 0;
				progress = true;
			} else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
				close(rs.err_fd); rs.err_fd = -1;
			}
		}
		if (!progress) break;
	}
	/* Process complete JSON lines */
	while (rs.obuf && rs.olen > 0) {
		char *nl = memchr(rs.obuf, '\n', rs.olen);
		if (!nl) break;
		*nl = 0;
		size_t consumed = (size_t)(nl - rs.obuf) + 1;
		char *line = strdup(rs.obuf);
		memmove(rs.obuf, nl + 1, rs.olen - consumed);
		rs.olen -= consumed;
		rs.obuf[rs.olen] = 0;
		if (line) { root_session_handle_line(line); free(line); }
	}
	bool timed_out = rs.deadline > 0 && now_s() >= rs.deadline;
	int status = 0;
	bool exited = rs.pid > 0 && waitpid(rs.pid, &status, WNOHANG) == rs.pid;
	if (exited) rs.pid = 0;
	if (closed || exited || timed_out) {
		if (rs.state == ROOT_UNLOCKING) {
			char errcopy[2048]; copy(errcopy, sizeof(errcopy), rs.ebuf);
			struct pending pending_after = rs.after_unlock;
			root_session_reset_fds(true);
			rs.state = ROOT_LOCKED;
			if (helper_is_stale_err(errcopy)) {
				rs.legacy_fallback = true;
				rs.stale_helper = true;
				open_password_modal(&pending_after, "Installed helper predates persistent unlock; enter password again to run this action.");
			} else if (sudo_auth_failed(errcopy)) {
				open_password_modal(&pending_after, "Incorrect password — please try again.");
			} else {
				char line[256];
				open_password_modal(&pending_after, timed_out ? "Authentication timed out." :
					last_line(errcopy, line, sizeof(line))[0] ? line : "Administrator authentication failed.");
			}
		} else if (rs.state == ROOT_UNLOCKED) {
			if (rs.has_active) {
				int tbl = rs.active_table;
				struct pending act = rs.active_req;
				rs.has_active = false; rs.active_table = -1;
				complete_result(tbl, act.priv, act.chain, act.label, false, "", timed_out ? "timed out" : "administrator session closed", NULL);
			}
			root_session_lock(timed_out ? "Administrator command timed out; session locked" : "Administrator session ended");
		}
	}
}

static void job_finish(struct job *j, int status) {
	if (j->obuf) j->obuf[j->olen] = 0;
	if (j->timed_out && !j->elen) j->elen = (size_t)snprintf(j->ebuf, sizeof(j->ebuf), "timed out");
	j->ebuf[j->elen] = 0;
	bool ok = !j->timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
	char line[256];
	if (j->priv == P_LAUNCH) {
		if (!ok || j->elen) toast_err("Cannot launch %s: %s", j->label, last_line(j->ebuf, line, sizeof(line))[0] ? line : "process creation failed");
		free(j->obuf); memset(j, 0, sizeof(*j)); request_redraw(); return;
	}
	int tbl = j->table;
	enum priv pv = j->priv;
	enum chain ch = j->chain;
	char lbl[96]; copy(lbl, sizeof(lbl), j->label);
	struct pending retry = j->retry;
	char *out_buf = j->obuf;
	char err_buf[2048]; copy(err_buf, sizeof(err_buf), j->ebuf);
	memset(j, 0, sizeof(*j));
	complete_result(tbl, pv, ch, lbl, ok, out_buf ? out_buf : "", err_buf, retry.used ? &retry : NULL);
	explicit_bzero(&retry, sizeof(retry));
	free(out_buf);
}

static void job_reap(struct job *j) {
	if (j->reaped || j->pid <= 0) return;
	int status = 0;
	pid_t r = waitpid(j->pid, &status, WNOHANG);
	if (r == j->pid) { j->reaped = true; j->status = status; }
	else if (r < 0 && errno != EINTR) { j->reaped = true; j->status = 1; }
}

static void job_read(struct job *j) {
	char buf[4096];
	for (;;) {
		bool progress = false;
		if (j->out >= 0) {
			ssize_t n = read(j->out, buf, sizeof(buf));
			if (n > 0) {
				size_t room = j->olen < MAX_JOB_OUT ? MAX_JOB_OUT - j->olen : 0;
				size_t take = (size_t)n < room ? (size_t)n : room;
				if (take > 0) {
					if (j->olen + take + 1 > j->ocap) {
						size_t ncap = (j->olen + take + 1) * 2;
						if (ncap > MAX_JOB_OUT + 1) ncap = MAX_JOB_OUT + 1;
						char *nb = realloc(j->obuf, ncap);
						if (nb) { j->obuf = nb; j->ocap = ncap; }
						else take = 0;
					}
					if (take > 0 && j->obuf) { memcpy(j->obuf + j->olen, buf, take); j->olen += take; }
				}
				progress = true;
			} else if (n == 0 || (errno != EAGAIN && errno != EINTR)) { close(j->out); j->out = -1; }
		}
		if (j->err >= 0) {
			ssize_t n = read(j->err, buf, sizeof(buf));
			if (n > 0) {
				size_t room = sizeof(j->ebuf) - 1 - j->elen;
				if ((size_t)n > room) { // keep the tail: the reason is on the last line
					size_t drop = (size_t)n - room;
					if (drop > j->elen) drop = j->elen;
					memmove(j->ebuf, j->ebuf + drop, j->elen - drop); j->elen -= drop;
					room = sizeof(j->ebuf) - 1 - j->elen;
				}
				size_t take = (size_t)n < room ? (size_t)n : room;
				memcpy(j->ebuf + j->elen, buf + n - take, take); j->elen += take; progress = true;
			} else if (n == 0 || (errno != EAGAIN && errno != EINTR)) { close(j->err); j->err = -1; }
		}
		if (!progress) break;
	}
	job_reap(j);
	if (!j->timed_out && j->deadline > 0 && now_s() >= j->deadline) {
		j->timed_out = true;
		if (!j->reaped && j->pid > 0) {
			if (j->priv != P_LAUNCH) kill(-j->pid, SIGKILL);
			kill(j->pid, SIGKILL);
		}
		if (j->out >= 0) { close(j->out); j->out = -1; }
		if (j->err >= 0) { close(j->err); j->err = -1; }
	}
	if (j->out < 0 && j->err < 0) {
		job_reap(j);
		if (j->reaped) job_finish(j, j->status);
	}
}

// --------------------------------------------------------------- config files

#define MAXCFG 96
struct kv { char key[48]; char val[256]; };
static struct kv cfg_user[MAXCFG], cfg_sys[MAXCFG];
static int ncfg_user, ncfg_sys;
static struct kv cfg_prefs[MAXCFG];
static int ncfg_prefs;
static void cfg_preference(const char *key, const char *value, void *unused) {
	if (ncfg_prefs >= MAXCFG) return;
	copy(cfg_prefs[ncfg_prefs].key, sizeof(cfg_prefs[0].key), key);
	copy(cfg_prefs[ncfg_prefs++].val, sizeof(cfg_prefs[0].val), value);
}

static void user_config_path(char *buf, size_t cap) { snprintf(buf, cap, "%s/.config/whitecube/config", home_dir()); }
static void cfg_read(const char *path, struct kv *out, int *n) {
	*n = 0;
	FILE *f = fopen(path, "r");
	if (!f) return;
	char *line = NULL; size_t capacity = 0;
	while (getline(&line, &capacity, f) >= 0) {
		if (line[0] == '#' || !strchr(line, '=')) continue;
		line[strcspn(line, "\r\n")] = 0;
		char *eq = strchr(line, '='); *eq = 0;
		if (strlen(line) >= sizeof(out[0].key)) continue;
		int slot = 0;
		while (slot < *n && strcmp(out[slot].key, line)) slot++;
		if (slot >= MAXCFG) continue;
		copy(out[slot].key, sizeof(out[slot].key), line);
		copy(out[slot].val, sizeof(out[slot].val), eq + 1);
		if (slot == *n) (*n)++;
	}
	free(line); fclose(f);
}
static void cfg_load(void) {
	char path[512]; user_config_path(path, sizeof(path));
	cfg_read(path, cfg_user, &ncfg_user);
	cfg_read("/etc/whitecube/config", cfg_sys, &ncfg_sys);
	ncfg_prefs = 0; wc_prefs_visit(cfg_preference, NULL);
}
static const char *cfg_get(const char *key, const char *fallback) {
	for (int i = 0; i < ncfg_prefs; i++) if (!strcmp(cfg_prefs[i].key, key)) return cfg_prefs[i].val;
	for (int i = ncfg_user - 1; i >= 0; i--) if (!strcmp(cfg_user[i].key, key)) return cfg_user[i].val;
	for (int i = ncfg_sys - 1; i >= 0; i--) if (!strcmp(cfg_sys[i].key, key)) return cfg_sys[i].val;
	return fallback;
}
static const char *cfg_boolean(const char *key, const char *fallback) {
	const char *v = cfg_get(key, fallback);
	if (!strcmp(v, "true") || !strcmp(v, "1")) return "1";
	if (!strcmp(v, "false") || !strcmp(v, "0")) return "0";
	return fallback;
}
// Replace or append keys in the user config, keeping comments and other lines.
// Atomic rename, so whitecube's mtime check sees one complete file.
static bool cfg_set_many(int n, const char *const keys[], const char *const vals[]) {
	if (n < 1 || n > 32) return false;
	bool native = true;
	for (int i = 0; i < n; i++) {
		if (!keys[i] || !vals[i] || strpbrk(keys[i], "\r\n\t=") || strpbrk(vals[i], "\r\n\t")) {
			toast("Invalid setting value"); return false;
		}
		native &= wc_pref_known(keys[i]);
	}
	if (native) {
		if (any_action_running()) { toast("Wait for the current change to finish"); return false; }
		struct pending pending = make_pending("Preferences", P_PREFS, 1, "set-many");
		size_t used = 0;
		for (int i = 0; i < n; i++) {
			int len = snprintf(pending.input + used, sizeof(pending.input) - used, "%s\t%s\n", keys[i], vals[i]);
			if (len < 0 || (size_t)len >= sizeof(pending.input) - used) { toast("Settings are too long"); return false; }
			used += len;
		}
		bool launched = job_launch(-1, "Preferences", P_PREFS, C_NONE, pending.input, pending.nargs, pending.args);
		toast(launched ? "Saving preferences…" : "Cannot start settings writer");
		return launched;
	}
	char path[512], tmp[540], dir[512];
	user_config_path(path, sizeof(path));
	snprintf(dir, sizeof(dir), "%s/.config", home_dir());
	if (mkdir(dir, 0700) && errno != EEXIST) { toast("Cannot create settings directory"); return false; }
	snprintf(dir, sizeof(dir), "%s/.config/whitecube", home_dir());
	if (mkdir(dir, 0700) && errno != EEXIST) { toast("Cannot create Whitecube settings directory"); return false; }
	snprintf(tmp, sizeof(tmp), "%s.tmp-XXXXXX", path);
	FILE *in = fopen(path, "r");
	if (!in && errno != ENOENT) { toast("Cannot read settings; changes were not saved"); return false; }
	int fd = mkstemp(tmp);
	FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!out) { if (in) fclose(in); if (fd >= 0) { close(fd); unlink(tmp); } toast("Cannot save settings"); return false; }
	bool done[32] = {0}, ended = true;
	char *line = NULL; size_t cap = 0; ssize_t len;
	while (in && (len = getline(&line, &cap, in)) >= 0) {
		bool replaced = false;
		for (int i = 0; i < n; i++) {
			size_t kl = strlen(keys[i]);
			if (!strncmp(line, keys[i], kl) && line[kl] == '=') {
				if (!done[i]) { fprintf(out, "%s=%s\n", keys[i], vals[i]); ended = true; }
				done[i] = replaced = true;
			}
		}
		if (!replaced) { fputs(line, out); ended = len > 0 && line[len - 1] == '\n'; }
	}
	bool ok = !in || !ferror(in);
	free(line);
	for (int i = 0; i < n; i++) if (!done[i]) {
		if (!ended) fputc('\n', out);
		fprintf(out, "%s=%s\n", keys[i], vals[i]); ended = true;
	}
	if (in) fclose(in);
	ok = ok && !ferror(out) && fflush(out) == 0 && fsync(fileno(out)) == 0;
	ok &= fclose(out) == 0;
	if (!ok || rename(tmp, path)) { unlink(tmp); toast("Saving settings failed"); return false; }
	cfg_load(); request_redraw();
	return true;
}
static bool cfg_set(const char *key, const char *val) {
	const char *k[1] = {key}, *v[1] = {val};
	return cfg_set_many(1, k, v);
}

// accessibility.json, shared with whitecube-desktop and the compositor.
static struct { int ui_scale, terminal_scale; bool strong, reduced_motion; } acc = {100, 100, false, false};
static void state_path(char *buf, size_t cap, const char *name) {
	const char *state = getenv("XDG_STATE_HOME");
	if (state && *state) snprintf(buf, cap, "%s/whitecube/%s", state, name);
	else snprintf(buf, cap, "%s/.local/state/whitecube/%s", home_dir(), name);
}
static void acc_load(void) {
	char path[512]; state_path(path, sizeof(path), "accessibility.json");
	struct wc_accessibility settings = {1, 1, false, false};
	wc_accessibility_load(path, &settings);
	acc.ui_scale = (int)lround(settings.ui_scale * 100);
	acc.terminal_scale = (int)lround(settings.terminal_scale * 100);
	acc.strong = settings.strong; acc.reduced_motion = settings.reduced_motion;
}
static bool acc_save(void) {
	char path[512], tmp[540], dir[512];
	if (!wc_state_directory(dir, sizeof(dir))) { toast("Cannot create accessibility directory"); acc_load(); return false; }
	state_path(path, sizeof(path), "accessibility.json");
	snprintf(tmp, sizeof(tmp), "%s.tmp-XXXXXX", path);
	int fd = mkstemp(tmp);
	if (fd < 0) { toast("Cannot save accessibility settings"); acc_load(); return false; }
	char data[256];
	int n = snprintf(data, sizeof(data), "{\"ui_scale\": %.2f, \"terminal_scale\": %.2f, \"contrast\": \"%s\", \"reduced_motion\": %s}\n",
		acc.ui_scale / 100.0, acc.terminal_scale / 100.0, acc.strong ? "strong" : "normal", acc.reduced_motion ? "true" : "false");
	bool ok = write(fd, data, n) == n && fsync(fd) == 0;
	ok &= close(fd) == 0;
	if (!ok || rename(tmp, path)) { unlink(tmp); toast("Cannot save accessibility settings"); acc_load(); return false; }
	acc_load(); toast("Accessibility saved"); return true;
}

// --------------------------------------------------- wlr-output-management

struct omode { struct zwlr_output_mode_v1 *m; int w, h, refresh; bool preferred, live; };
struct ohead {
	struct zwlr_output_head_v1 *h; bool live;
	char name[64], desc[160], make[64], model[64];
	int pw, ph; bool enabled; int cur; int x, y, transform; double scale;
	struct omode modes[MAXMODES]; int nmodes;
	bool p_enabled; int p_mode, p_transform; double p_scale; struct field fx, fy; bool edited;
};
static struct {
	struct zwlr_output_manager_v1 *mgr; uint32_t serial; bool have_serial;
	struct ohead heads[MAXHEADS]; int n;
	struct ohead submitted[MAXHEADS]; int submitted_n;
	struct zwlr_output_configuration_v1 *pending_config;
} om;

static struct ohead *head_of(struct zwlr_output_head_v1 *h) {
	for (int i = 0; i < om.n; i++) if (om.heads[i].h == h) return &om.heads[i];
	return NULL;
}
static void head_reset_pending(struct ohead *hd) {
	hd->p_enabled = hd->enabled; hd->p_mode = hd->cur; hd->p_transform = hd->transform; hd->p_scale = hd->scale;
	snprintf(hd->fx.buf, sizeof(hd->fx.buf), "%d", hd->x); snprintf(hd->fy.buf, sizeof(hd->fy.buf), "%d", hd->y);
	hd->edited = false;
}
static void mode_size(void *d, struct zwlr_output_mode_v1 *m, int32_t w, int32_t h) {
	struct omode *mo = d; mo->w = w; mo->h = h;
}
static void mode_refresh(void *d, struct zwlr_output_mode_v1 *m, int32_t r) { ((struct omode *)d)->refresh = r; }
static void mode_preferred(void *d, struct zwlr_output_mode_v1 *m) { ((struct omode *)d)->preferred = true; }
static void mode_finished(void *d, struct zwlr_output_mode_v1 *m) {
	struct omode *mo = d; mo->live = false; zwlr_output_mode_v1_destroy(m); mo->m = NULL;
}
static const struct zwlr_output_mode_v1_listener mode_listener = { mode_size, mode_refresh, mode_preferred, mode_finished };

static void head_name(void *d, struct zwlr_output_head_v1 *h, const char *s) { struct ohead *hd = head_of(h); if (hd) copy(hd->name, sizeof(hd->name), s); }
static void head_desc(void *d, struct zwlr_output_head_v1 *h, const char *s) { struct ohead *hd = head_of(h); if (hd) copy(hd->desc, sizeof(hd->desc), s); }
static void head_phys(void *d, struct zwlr_output_head_v1 *h, int32_t w, int32_t ht) { struct ohead *hd = head_of(h); if (hd) { hd->pw = w; hd->ph = ht; } }
static void head_mode(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) {
	struct ohead *hd = head_of(h);
	if (!hd || hd->nmodes >= MAXMODES) { zwlr_output_mode_v1_destroy(m); return; }
	struct omode *mo = &hd->modes[hd->nmodes++];
	memset(mo, 0, sizeof(*mo)); mo->m = m; mo->live = true;
	zwlr_output_mode_v1_add_listener(m, &mode_listener, mo);
}
static void head_enabled(void *d, struct zwlr_output_head_v1 *h, int32_t e) { struct ohead *hd = head_of(h); if (hd) hd->enabled = e; }
static void head_current_mode(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) {
	struct ohead *hd = head_of(h);
	if (!hd) return;
	for (int i = 0; i < hd->nmodes; i++) if (hd->modes[i].m == m) hd->cur = i;
}
static void head_position(void *d, struct zwlr_output_head_v1 *h, int32_t x, int32_t y) { struct ohead *hd = head_of(h); if (hd) { hd->x = x; hd->y = y; } }
static void head_transform(void *d, struct zwlr_output_head_v1 *h, int32_t t) { struct ohead *hd = head_of(h); if (hd) hd->transform = t; }
static void head_scale(void *d, struct zwlr_output_head_v1 *h, wl_fixed_t s) { struct ohead *hd = head_of(h); if (hd) hd->scale = wl_fixed_to_double(s); }
static void head_finished(void *d, struct zwlr_output_head_v1 *h) {
	struct ohead *hd = head_of(h);
	if (!hd) return;
	for (int i = 0; i < hd->nmodes; i++) if (hd->modes[i].m) zwlr_output_mode_v1_destroy(hd->modes[i].m);
	zwlr_output_head_v1_destroy(h);
	int idx = (int)(hd - om.heads);
	memmove(&om.heads[idx], &om.heads[idx + 1], (om.n - idx - 1) * sizeof(om.heads[0]));
	om.n--;
	// Mode listeners point into the moved array; re-point them.
	for (int i = idx; i < om.n; i++)
		for (int k = 0; k < om.heads[i].nmodes; k++)
			if (om.heads[i].modes[k].m) wl_proxy_set_user_data((struct wl_proxy *)om.heads[i].modes[k].m, &om.heads[i].modes[k]);
	request_redraw();
}
static void head_make(void *d, struct zwlr_output_head_v1 *h, const char *s) { struct ohead *hd = head_of(h); if (hd) copy(hd->make, sizeof(hd->make), s); }
static void head_model(void *d, struct zwlr_output_head_v1 *h, const char *s) { struct ohead *hd = head_of(h); if (hd) copy(hd->model, sizeof(hd->model), s); }
static void head_serial(void *d, struct zwlr_output_head_v1 *h, const char *s) {}
static void head_adaptive(void *d, struct zwlr_output_head_v1 *h, uint32_t s) {}
static const struct zwlr_output_head_v1_listener head_listener = {
	head_name, head_desc, head_phys, head_mode, head_enabled, head_current_mode, head_position,
	head_transform, head_scale, head_finished, head_make, head_model, head_serial, head_adaptive,
};
static void mgr_head(void *d, struct zwlr_output_manager_v1 *m, struct zwlr_output_head_v1 *h) {
	if (om.n >= MAXHEADS) { zwlr_output_head_v1_destroy(h); return; }
	struct ohead *hd = &om.heads[om.n++];
	memset(hd, 0, sizeof(*hd)); hd->h = h; hd->live = true; hd->scale = 1;
	zwlr_output_head_v1_add_listener(h, &head_listener, NULL);
}
static void mgr_done(void *d, struct zwlr_output_manager_v1 *m, uint32_t serial) {
	om.serial = serial; om.have_serial = true;
	for (int i = 0; i < om.n; i++) if (!om.heads[i].edited) head_reset_pending(&om.heads[i]);
	request_redraw();
}
static void mgr_finished(void *d, struct zwlr_output_manager_v1 *m) { om.mgr = NULL; }
static const struct zwlr_output_manager_v1_listener mgr_listener = { mgr_head, mgr_done, mgr_finished };

static bool output_coordinate(const char *text, int *result) {
	if (!text || !*text) return false;
	char *end; errno = 0; long value = strtol(text, &end, 10);
	if (errno || end == text || *end || value < -32768 || value > 32767) return false;
	*result = (int)value; return true;
}
static bool outputs_valid(void) {
	bool any = false;
	for (int i = 0; i < om.n; i++) {
		struct ohead *hd = &om.heads[i]; if (!hd->live) continue;
		any |= hd->p_enabled;
		if (!hd->p_enabled) continue;
		int x, y;
		if (!output_coordinate(hd->fx.buf, &x) || !output_coordinate(hd->fy.buf, &y)) {
			toast("Display positions must be whole numbers from -32768 to 32767"); return false;
		}
		if (!isfinite(hd->p_scale) || hd->p_scale < .5 || hd->p_scale > 3 || hd->p_transform < 0 || hd->p_transform > 7) {
			toast("Invalid display scale or rotation"); return false;
		}
		if (hd->p_mode >= 0 && (hd->p_mode >= hd->nmodes || !hd->modes[hd->p_mode].live)) {
			toast("That display mode is no longer available"); return false;
		}
	}
	if (!any) toast("At least one screen must stay on");
	return any;
}
static bool save_outputs_file(void) {
	char path[512], tmp[540], directory[512];
	snprintf(directory, sizeof(directory), "%s/.config/whitecube", home_dir());
	if (g_mkdir_with_parents(directory, 0700)) return false;
	snprintf(path, sizeof(path), "%s/.config/whitecube/outputs", home_dir());
	snprintf(tmp, sizeof(tmp), "%s.tmp-XXXXXX", path);
	int fd = mkstemp(tmp); FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f) { if (fd >= 0) { close(fd); unlink(tmp); } return false; }
	fprintf(f, "# Written by cube-settings. NAME enabled= mode=WxH@mHz scale= transform= x= y=\n");
	for (int i = 0; i < om.submitted_n; i++) {
		struct ohead *hd = &om.submitted[i]; if (!hd->live) continue;
		struct omode *m = hd->p_mode >= 0 && hd->p_mode < hd->nmodes ? &hd->modes[hd->p_mode] : NULL;
		fprintf(f, "%s enabled=%d", hd->name, hd->p_enabled);
		if (m) fprintf(f, " mode=%dx%d@%d", m->w, m->h, m->refresh);
		fprintf(f, " scale=%.6f transform=%d x=%d y=%d\n", hd->p_scale, hd->p_transform, atoi(hd->fx.buf), atoi(hd->fy.buf));
	}
	bool ok = !ferror(f) && fflush(f) == 0 && fsync(fileno(f)) == 0;
	ok &= fclose(f) == 0;
	if (!ok || rename(tmp, path)) { unlink(tmp); return false; }
	return true;
}
static void config_succeeded(void *d, struct zwlr_output_configuration_v1 *c) {
	bool saved = save_outputs_file();
	zwlr_output_configuration_v1_destroy(c); om.pending_config = NULL;
	for (int i = 0; i < om.n; i++) head_reset_pending(&om.heads[i]);
	toast(saved ? "Display settings applied and saved" : "Display applied, but saving failed; it will not persist after login");
}
static void config_failed(void *d, struct zwlr_output_configuration_v1 *c) {
	zwlr_output_configuration_v1_destroy(c); om.pending_config = NULL;
	toast("The screen rejected those settings; nothing was changed");
}
static void config_cancelled(void *d, struct zwlr_output_configuration_v1 *c) {
	zwlr_output_configuration_v1_destroy(c); om.pending_config = NULL;
	toast("Screens changed while applying; check and apply again");
}
static const struct zwlr_output_configuration_v1_listener config_listener = { config_succeeded, config_failed, config_cancelled };

static void outputs_apply(void) {
	if (!om.mgr || !om.have_serial || om.pending_config) return;
	if (!outputs_valid()) return;
	struct zwlr_output_configuration_v1 *c = zwlr_output_manager_v1_create_configuration(om.mgr, om.serial);
	if (!c) { toast("Out of memory applying display settings"); return; }
	zwlr_output_configuration_v1_add_listener(c, &config_listener, NULL);
	for (int i = 0; i < om.n; i++) {
		struct ohead *hd = &om.heads[i];
		if (!hd->live) continue;
		if (!hd->p_enabled) { zwlr_output_configuration_v1_disable_head(c, hd->h); continue; }
		struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(c, hd->h);
		if (!ch) { zwlr_output_configuration_v1_destroy(c); toast("Out of memory configuring display"); return; }
		if (hd->p_mode >= 0 && hd->p_mode < hd->nmodes && hd->modes[hd->p_mode].m)
			zwlr_output_configuration_head_v1_set_mode(ch, hd->modes[hd->p_mode].m);
		zwlr_output_configuration_head_v1_set_position(ch, atoi(hd->fx.buf), atoi(hd->fy.buf));
		zwlr_output_configuration_head_v1_set_transform(ch, hd->p_transform);
		zwlr_output_configuration_head_v1_set_scale(ch, wl_fixed_from_double(hd->p_scale));
	}
	om.submitted_n = om.n; memcpy(om.submitted, om.heads, sizeof(om.heads));
	zwlr_output_configuration_v1_apply(c);
	om.pending_config = c;
}

// --------------------------------------------------------- wayland window

struct buffer { struct wl_buffer *wb; cairo_surface_t *cs; void *data; int w, h; bool busy; };
static struct {
	struct wl_display *display; struct wl_registry *registry;
	struct wl_compositor *compositor; struct wl_shm *shm; struct xdg_wm_base *wm_base;
	struct wl_seat *seat; struct wl_keyboard *kbd; struct wl_pointer *ptr;
	struct wl_surface *surface; struct xdg_surface *xsurf; struct xdg_toplevel *top;
	struct wl_cursor_theme *cursor_theme; struct wl_surface *cursor_surface;
	bool cursor_ready; int cursor_hx, cursor_hy;
	int w, h, pending_w, pending_h, opaque_w, opaque_h; bool configured, closed, dirty;
	struct buffer bufs[2];
	struct xkb_context *xkb; struct xkb_keymap *keymap; struct xkb_state *xstate;
	struct xkb_compose_state *compose;
	int repeat_rate, repeat_delay, repeat_fd; uint32_t repeat_key;
	double px, py; uint32_t ptr_serial;
	bool render_only, session_lock_available;
} g = { .w = 1100, .h = 760, .repeat_rate = 25, .repeat_delay = 600, .repeat_fd = -1 };

static void request_redraw(void) { g.dirty = true; }

static void buffer_release(void *d, struct wl_buffer *b) { ((struct buffer *)d)->busy = false; }
static const struct wl_buffer_listener buffer_listener = { buffer_release };
static struct buffer *get_buffer(void) {
	if (!g.shm || g.w <= 0 || g.h <= 0 || g.w > INT_MAX / 4 || (size_t)g.h > SIZE_MAX / (size_t)(g.w * 4)) return NULL;
	for (int i = 0; i < 2; i++) {
		struct buffer *b = &g.bufs[i];
		if (b->busy) continue;
		if (b->wb && (b->w != g.w || b->h != g.h)) {
			if (b->cs) { cairo_surface_destroy(b->cs); b->cs = NULL; }
			wl_buffer_destroy(b->wb); munmap(b->data, (size_t)b->w * b->h * 4); b->wb = NULL; b->data = NULL;
		}
		if (!b->wb) {
			int stride = g.w * 4; size_t size = (size_t)stride * g.h;
			int fd = memfd_create("cube-settings", MFD_CLOEXEC);
			if (fd < 0 || ftruncate(fd, (off_t)size) < 0) { if (fd >= 0) close(fd); return NULL; }
			b->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			if (b->data == MAP_FAILED) { b->data = NULL; close(fd); return NULL; }
			struct wl_shm_pool *pool = wl_shm_create_pool(g.shm, fd, (int32_t)size);
			if (!pool) { munmap(b->data, size); b->data = NULL; close(fd); return NULL; }
			b->wb = wl_shm_pool_create_buffer(pool, 0, g.w, g.h, stride, WL_SHM_FORMAT_XRGB8888);
			wl_shm_pool_destroy(pool); close(fd);
			if (!b->wb) { munmap(b->data, size); b->data = NULL; return NULL; }
			b->cs = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_RGB24, g.w, g.h, stride);
			if (cairo_surface_status(b->cs) != CAIRO_STATUS_SUCCESS) {
				cairo_surface_destroy(b->cs); b->cs = NULL;
				wl_buffer_destroy(b->wb); b->wb = NULL;
				munmap(b->data, size); b->data = NULL;
				return NULL;
			}
			wl_buffer_add_listener(b->wb, &buffer_listener, b);
			b->w = g.w; b->h = g.h;
		}
		return b;
	}
	return NULL;
}

// ------------------------------------------------------------------ UI core

enum page {
	PG_APPEARANCE, PG_DISPLAY, PG_KEYBOARD, PG_POINTER, PG_SOUND, PG_POWER,
	PG_NETWORK, PG_FIREWALL, PG_PRIVACY, PG_USERS,
	PG_SYSTEM, PG_KERNEL, PG_LOWLEVEL, PG_SERVICES, PG_BUS, PG_UPDATES, PG_ADVANCED,
	PG_COUNT
};
static const char *page_names[PG_COUNT] = {
	"Appearance", "Display", "Keyboard", "Mouse & touchpad", "Sound", "Power",
	"Network", "Firewall", "Privacy", "Users & Access",
	"System", "Kernel & Hardware", "Limits & Config", "Services", "Bus", "Updates", "Advanced"
};
static const char *page_keys[PG_COUNT] = {
	"appearance", "display", "keyboard", "pointer", "sound", "power",
	"network", "firewall", "privacy", "users",
	"system", "kernel", "lowlevel", "services", "bus", "updates", "advanced"
};
static const char *page_keywords[PG_COUNT] = {
	"theme colors colours palette dark light font scale accessibility clock wallpaper cosmos terminal launcher browser",
	"monitor screen resolution refresh rate scale rotation transform position multi-monitor",
	"layout variant xkb caps lock escape ctrl compose repeat rate delay console",
	"mouse touchpad pointer speed acceleration natural scroll left handed tap click disable while typing libinput",
	"audio volume mute alsa pipewire sound card mixer speaker",
	"battery charger brightness backlight gpu nvidia hybrid suspend lock reboot restart poweroff",
	"wifi wi-fi wireless network ssid scan connect dns gateway ipv4 adapter dongle",
	"ufw firewall rules ports allow deny limit lockdown net-off net-on nftables killswitch",
	"privacy titles hide layout clipboard lock timeout recent files thumbnails microphone firefox telemetry",
	"users accounts groups sudo wheel root access password sudoers admin administrator unlock",
	"computer hostname os kernel cpu processor memory ram uptime date time timezone chrony disks lsblk",
	"kernel sysctl vm swappiness dirty tcp bbr congestion qdisc ip_forward dmesg kptr bpf inotify cpu governor turbo epp smt modules modprobe blacklist swap zram grub boot cmdline",
	"systemd logind lid switch power key idle journald logs vacuum retention limits nofile nproc memlock core hosts etc whitecube config defaults",
	"services systemd units daemon start stop restart enable disable unmask logs journalctl chrony ssh cups tlp",
	"dbus session bus socket seccomp audit allowlist patterns",
	"updates apt upgrade packages software refresh",
	"advanced dconf gsettings overrides schema reset export import profile json",
};
static const char *sidebar_group_header(int p) {
	if (p == PG_APPEARANCE) return "DESKTOP";
	if (p == PG_NETWORK) return "NETWORK & SECURITY";
	if (p == PG_SYSTEM) return "SYSTEM & LOW-LEVEL";
	return NULL;
}
static double sidebar_w(void) { return 232 * S; }

enum hit_kind { H_BUTTON, H_FIELD, H_SLIDER, H_SIDEBAR };
struct hit { double x, y, w, h; int id; enum hit_kind kind; const char *tip; bool in_sidebar; struct field *field_ref; };
static struct {
	enum page page; int focus, idc, clicked, submit, active, released, key_step, hover_id, hover_widget;
	bool pointer_inside, scroll_drag, sb_hover;
	double drag_x, scroll_drag_off; struct field *edit; bool edit_password;
	struct hit hits[MAXHITS]; int nhits, modal_first;
	double scroll[PG_COUNT], content_h, view_top, view_h, sidebar_scroll;
	int privacy_section, kernel_section, lowlevel_section;
	struct field global_search; int global_search_id, root_pill_id;
	char toast[256]; double toast_until; enum toast_kind toast_kind;
	double toast_x, toast_y, toast_w, toast_h;
	bool page_dirty;
	cairo_t *cr; PangoLayout *layout; double frame_h; bool focus_visible;
	double cx, cy, cw; // flow cursor for the page content
	double row_x, row_h; bool in_row;
} ui = { .focus = -1, .clicked = -1, .submit = -1, .active = -1, .released = -1, .hover_id = -1, .hover_widget = -1 };

static struct hit *hit_at(double x, double y);
static void page_kernel(void);
static void page_lowlevel(void);

static void toast_v(enum toast_kind kind, double dur, const char *fmt, va_list ap) {
	vsnprintf(ui.toast, sizeof(ui.toast), fmt, ap);
	ui.toast_kind = kind;
	ui.toast_until = now_s() + dur;
	request_redraw();
}
static void toast(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt); toast_v(TOAST_INFO, 4.5, fmt, ap); va_end(ap);
}
static void toast_ok(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt); toast_v(TOAST_OK, 4.5, fmt, ap); va_end(ap);
}
static void toast_err(const char *fmt, ...) {
	va_list ap; va_start(ap, fmt); toast_v(TOAST_ERR, 7.5, fmt, ap); va_end(ap);
}

static void spawn_detached(const char *cmd) {
    char **argv = NULL;
    if (!g_shell_parse_argv(cmd, NULL, &argv, NULL) || !argv || !argv[0]) {
        toast("Cannot launch: invalid command"); return;
    }
    struct job *j = NULL;
    for (int i = 0; i < MAXJOBS; i++) if (!jobs[i].used) { j = &jobs[i]; break; }
    if (!j) { toast("Too many tasks running; try again"); g_strfreev(argv); return; }
    int errors[2];
    if (pipe2(errors, O_CLOEXEC) < 0) { toast("Cannot launch: %s", strerror(errno)); g_strfreev(argv); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(errors[0]);
        pid_t detached = fork();
        if (detached < 0) { dprintf(errors[1], "%s", strerror(errno)); _exit(127); }
        if (detached > 0) _exit(0);
        setsid();
        sigset_t empty; sigemptyset(&empty); sigprocmask(SIG_SETMASK, &empty, NULL);
        signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL);
        int null = open("/dev/null", O_RDONLY); if (null >= 0) { dup2(null, 0); if (null > 2) close(null); }
        execvp(argv[0], argv);
        dprintf(errors[1], "%s: %s", argv[0], strerror(errno)); _exit(127);
    }
    close(errors[1]);
    if (pid < 0) { close(errors[0]); toast("Cannot launch: %s", strerror(errno)); g_strfreev(argv); return; }
    fcntl(errors[0], F_SETFL, O_NONBLOCK);
    *j = (struct job){.used = true, .pid = pid, .out = -1, .err = errors[0], .table = -1, .priv = P_LAUNCH, .deadline = now_s() + 10};
    copy(j->label, sizeof(j->label), argv[0]); g_strfreev(argv);
}

// Palette: whitecube's light theme, or high contrast.
static double C_BG[3] = {.984, .984, .984}, C_INK[3] = {.05, .05, .05}, C_MUTED[3] = {.42, .42, .42},
	C_LINE[3] = {.82, .82, .82}, C_SIDE[3] = {.955, .955, .955}, C_GOOD[3] = {.10, .45, .22},
	C_BAD[3] = {.70, .12, .10}, C_WARN[3] = {.62, .42, .02}, C_WHITE3[3] = {1, 1, 1},
	C_SURFACE[3] = {1, 1, 1}, C_HOVER[3] = {.91, .91, .91};
static void color_from_hex(double out[3], const char *hex) {
	unsigned v = (unsigned)strtoul(hex, NULL, 16);
	for (int i = 0; i < 3; i++) out[i] = ((v >> (16 - 8 * i)) & 255) / 255.0;
}
static void settings_palette(void) {
	static char pal_bg[32], pal_tabbar[32];
	static int pal_strong = -1;
	const char *bg = cfg_get("bg", "fbfbfb"), *tb = cfg_get("tabbar", "f5f5f5");
	if (pal_strong == (int)acc.strong && !strcmp(pal_bg, bg) && !strcmp(pal_tabbar, tb)) return;
	copy(pal_bg, sizeof(pal_bg), bg); copy(pal_tabbar, sizeof(pal_tabbar), tb); pal_strong = (int)acc.strong;
	struct status_theme t; status_theme_defaults(&t);
	status_theme_color(t.background, bg);
	status_theme_color(t.bar, tb);
	status_theme_finish(&t, acc.strong);
	color_from_hex(C_BG, t.background); color_from_hex(C_SIDE, t.panel);
	color_from_hex(C_INK, t.ink); color_from_hex(C_MUTED, t.muted);
	color_from_hex(C_SURFACE, t.surface); color_from_hex(C_HOVER, t.hover);
	color_from_hex(C_LINE, acc.strong ? t.ink : t.muted);
	// Foreground for controls filled with the theme's ink.
	color_from_hex(C_WHITE3, t.background);
	bool dark = status_theme_luminance(t.background) < .18;
	color_from_hex(C_GOOD, dark ? "7bdca0" : "197338");
	color_from_hex(C_BAD, dark ? "ff9b98" : "b31f1a");
	color_from_hex(C_WARN, dark ? "ebc57b" : "875c02");
}
static void set_rgb(const double c[3]) { cairo_set_source_rgb(ui.cr, c[0], c[1], c[2]); }

static PangoFontDescription *font_cache[3][2];
static double font_cached_px[3][2];
static PangoFontDescription *font_for(double px, bool bold, bool mono) {
	int fam = mono ? 2 : 0;
	if (font_cache[fam][bold] && font_cached_px[fam][bold] == px) return font_cache[fam][bold];
	if (font_cache[fam][bold]) pango_font_description_free(font_cache[fam][bold]);
	PangoFontDescription *d = pango_font_description_from_string(mono ? "DejaVu Sans Mono" : "DejaVu Sans");
	pango_font_description_set_absolute_size(d, px * PANGO_SCALE);
	pango_font_description_set_weight(d, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
	font_cache[fam][bold] = d; font_cached_px[fam][bold] = px;
	return d;
}
static void fonts_free(void) {
	for (int f = 0; f < 3; f++)
		for (int b = 0; b < 2; b++)
			if (font_cache[f][b]) { pango_font_description_free(font_cache[f][b]); font_cache[f][b] = NULL; font_cached_px[f][b] = 0; }
}
// Draw (or just measure, when color is NULL) text; returns height; *w_out gets width.
static double text_ex(double x, double y, const char *s, double px, bool bold, bool mono, const double *color,
		      double maxw, bool wrap, double *w_out) {
	bool owned = ui.layout == NULL;
	PangoLayout *l = owned ? pango_cairo_create_layout(ui.cr) : ui.layout;
	pango_layout_set_font_description(l, font_for(px, bold, mono));
	pango_layout_set_text(l, s ? s : "", -1);
	if (maxw > 0) {
		pango_layout_set_width(l, (int)(maxw * PANGO_SCALE));
		if (wrap) {
			pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_NONE);
			pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
		} else {
			pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
		}
	} else {
		pango_layout_set_width(l, -1);
		pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_NONE);
	}
	int w, h; pango_layout_get_pixel_size(l, &w, &h);
	if (color && (ui.frame_h <= 0 || (y + h >= 0 && y <= ui.frame_h))) {
		set_rgb(color); cairo_move_to(ui.cr, x, y); pango_cairo_show_layout(ui.cr, l);
	}
	if (owned) g_object_unref(l);
	if (w_out) *w_out = w;
	return h;
}
static double text(double x, double y, const char *s, double px, bool bold, const double *color, double maxw) {
	return text_ex(x, y, s, px, bold, false, color, maxw, false, NULL);
}
static double text_w(const char *s, double px, bool bold) {
	if (!s || !*s) return 0;
	struct tw_ent { char key[64]; double px, w; bool bold, valid; };
	static struct tw_ent cache[128];
	size_t n = strlen(s);
	if (n < sizeof(cache[0].key)) {
		uint32_t h = bold ? 2166136261u ^ 0x9e3779b9u : 2166136261u;
		for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
		h ^= (uint32_t)lround(px * 16.0);
		struct tw_ent *e = &cache[h & 127u];
		if (e->valid && e->bold == bold && e->px == px && !strcmp(e->key, s)) return e->w;
		double w; text_ex(0, 0, s, px, bold, false, NULL, 0, false, &w);
		memcpy(e->key, s, n + 1); e->px = px; e->bold = bold; e->w = w; e->valid = true;
		return w;
	}
	double w; text_ex(0, 0, s, px, bold, false, NULL, 0, false, &w); return w;
}
static void rect(double x, double y, double w, double h, const double c[3]) {
	if (ui.frame_h > 0 && (y + h < 0 || y > ui.frame_h)) return;
	set_rgb(c); cairo_rectangle(ui.cr, x, y, w, h); cairo_fill(ui.cr);
}
static void frame_rect(double x, double y, double w, double h, const double c[3], double lw) {
	if (ui.frame_h > 0 && (y + h + lw < 0 || y - lw > ui.frame_h)) return;
	set_rgb(c); cairo_set_line_width(ui.cr, lw);
	cairo_rectangle(ui.cr, x + lw / 2, y + lw / 2, w - lw, h - lw); cairo_stroke(ui.cr);
}

static int add_hit_ex(double x, double y, double w, double h, enum hit_kind kind, const char *tip, bool in_sidebar, struct field *fref) {
	int id = ++ui.idc;
	if (ui.nhits < MAXHITS)
		ui.hits[ui.nhits++] = (struct hit){x, y, w, h, id, kind, tip, in_sidebar, fref};
	return id;
}
static int add_hit_tip(double x, double y, double w, double h, enum hit_kind kind, const char *tip) {
	return add_hit_ex(x, y, w, h, kind, tip, false, NULL);
}
static int add_hit(double x, double y, double w, double h, enum hit_kind kind) {
	return add_hit_tip(x, y, w, h, kind, NULL);
}
static bool is_focused(int id) { return ui.focus == id; }
static bool is_hovered(int id) { return !g.render_only && ui.pointer_inside && ui.hover_widget == id; }
static void focus_ring(double x, double y, double w, double h, int id) {
	if (!is_focused(id) || !ui.focus_visible) return;
	set_rgb(C_INK); cairo_set_line_width(ui.cr, 2);
	double d[] = {3, 3}; cairo_set_dash(ui.cr, d, 2, 0);
	cairo_rectangle(ui.cr, x - 3, y - 3, w + 6, h + 6); cairo_stroke(ui.cr);
	cairo_set_dash(ui.cr, NULL, 0, 0);
}

// ---- flow layout for page content

static double F(void) { return 14 * S; }          // body font
static double RH(void) { return 34 * S; }         // control height
static double GAP(void) { return 10 * S; }

static void flow_newline(void) {
	if (ui.in_row) { ui.cy += ui.row_h + GAP(); ui.in_row = false; }
}
static void place(double w, double h, double *x, double *y) {
	if (!ui.in_row) { ui.in_row = true; ui.row_x = ui.cx; ui.row_h = 0; }
	if (ui.row_x > ui.cx && ui.row_x + w > ui.cx + ui.cw) { ui.cy += ui.row_h + GAP(); ui.row_x = ui.cx; ui.row_h = 0; }
	*x = ui.row_x; *y = ui.cy;
	ui.row_x += w + GAP();
	if (h > ui.row_h) ui.row_h = h;
}
static void heading(const char *s) {
	flow_newline();
	ui.cy += 6 * S;
	ui.cy += text(ui.cx, ui.cy, s, 17 * S, true, C_INK, ui.cw);
	rect(ui.cx, ui.cy + 4 * S, ui.cw, 1.5, C_INK);
	ui.cy += 14 * S;
}
static void para(const char *s, const double *color) {
	flow_newline();
	ui.cy += text_ex(ui.cx, ui.cy, s, 13 * S, false, false, color ? color : C_MUTED, ui.cw, true, NULL) + 8 * S;
}
static void kv(const char *k, const char *v, const double *vcolor) {
	flow_newline();
	double lw = 190 * S;
	text(ui.cx, ui.cy, k, F(), false, C_MUTED, lw - 8);
	double h = text_ex(ui.cx + lw, ui.cy, v && *v ? v : "—", F(), false, false, vcolor ? vcolor : C_INK, ui.cw - lw, true, NULL);
	ui.cy += (h > 20 * S ? h : 20 * S) + 6 * S;
}
static void spacer(double h) { flow_newline(); ui.cy += h * S; }

// A cube: the checkbox/radio/bullet shape everywhere in whitecube.
static void cube(double x, double y, double s, bool filled) {
	frame_rect(x, y, s, s, C_INK, 1.5);
	if (filled) rect(x + 3.5, y + 3.5, s - 7, s - 7, C_INK);
}

static void badge(double x, double y, const char *label, const double *color) {
	double px = 11 * S;
	double tw = text_w(label, px, true);
	double bw = tw + 14 * S, bh = 20 * S;
	rect(x, y, bw, bh, C_SURFACE);
	frame_rect(x, y, bw, bh, color ? color : C_LINE, 1.2);
	text(x + 7 * S, y + (bh - px * 1.25) / 2, label, px, true, color ? color : C_MUTED, 0);
}
static void kv_badge(const char *k, const char *v, const double *vcolor) {
	flow_newline();
	double lw = 190 * S;
	text(ui.cx, ui.cy + 2 * S, k, F(), false, C_MUTED, lw - 8);
	badge(ui.cx + lw, ui.cy, v && *v ? v : "—", vcolor ? vcolor : C_INK);
	ui.cy += 26 * S;
}
static void subtabs(const char *const labels[], int count, int *active, enum page pg) {
	flow_newline();
	for (int i = 0; i < count; i++) {
		double tw = text_w(labels[i], F(), *active == i);
		double w = fmin(ui.cw, tw + 24 * S), h = 32 * S, x, y;
		place(w, h, &x, &y);
		int id = add_hit(x, y, w, h, H_BUTTON);
		bool sel = *active == i;
		if (ui.frame_h <= 0 || (y + h + 4 >= 0 && y - 4 <= ui.frame_h)) {
			rect(x, y, w, h, sel ? C_INK : is_hovered(id) ? C_HOVER : C_SURFACE);
			frame_rect(x, y, w, h, sel ? C_INK : C_LINE, 1.5);
			text(x + 12 * S, y + (h - F() * 1.25) / 2, labels[i], F(), sel, sel ? C_WHITE3 : C_INK, w - 24 * S);
			focus_ring(x, y, w, h, id);
		}
		if (ui.clicked == id) {
			ui.clicked = -1;
			if (*active != i) { *active = i; ui.scroll[pg] = 0; ui.focus = -1; request_redraw(); }
		}
	}
	flow_newline();
	rect(ui.cx, ui.cy - 4 * S, ui.cw, 1, C_LINE);
	ui.cy += 4 * S;
}

static bool button_ex_tip(const char *label, bool primary, bool danger, bool enabled, const char *tip) {
	double tw = text_w(label, F(), primary);
	double w = fmin(ui.cw, tw + 28 * S), h = RH(), x, y;
	place(w, h, &x, &y);
	int id = add_hit_tip(x, y, w, h, H_BUTTON, tip);
	if (ui.frame_h <= 0 || (y + h + 4 >= 0 && y - 4 <= ui.frame_h)) {
		bool hov = enabled && is_hovered(id);
		const double *fg = !enabled ? C_LINE : danger ? C_BAD : C_INK;
		if (primary && enabled) rect(x, y, w, h, danger ? C_BAD : C_INK);
		else rect(x, y, w, h, hov ? C_HOVER : C_SURFACE);
		frame_rect(x, y, w, h, fg, hov ? 2.0 : 1.5);
		text(x + 14 * S, y + (h - F() * 1.25) / 2, label, F(), primary, primary && enabled ? C_WHITE3 : fg, w - 28 * S);
		focus_ring(x, y, w, h, id);
	}
	bool hit = enabled && ui.clicked == id;
	if (hit) ui.clicked = -1;
	return hit;
}
static bool button_ex(const char *label, bool primary, bool danger, bool enabled) {
	return button_ex_tip(label, primary, danger, enabled, NULL);
}
static bool button(const char *label) { return button_ex(label, false, false, true); }

static bool toggle_ex(const char *label, bool on, bool enabled, const char *tip) {
	double s = 18 * S, tw = text_w(label, F(), false);
	double w = fmin(ui.cw, s + 10 * S + tw + 12 * S), h = RH(), x, y;
	place(w, h, &x, &y);
	int id = add_hit_tip(x, y, w, h, H_BUTTON, tip);
	if (ui.frame_h <= 0 || (y + h + 4 >= 0 && y - 4 <= ui.frame_h)) {
		if (enabled && is_hovered(id)) rect(x - 4 * S, y + 2 * S, w + 4 * S, h - 4 * S, C_HOVER);
		cube(x, y + (h - s) / 2, s, on);
		text(x + s + 10 * S, y + (h - F() * 1.25) / 2, label, F(), false, enabled ? C_INK : C_MUTED, w - s - 16 * S);
		focus_ring(x, y, w, h, id);
	}
	bool hit = enabled && ui.clicked == id;
	if (hit) ui.clicked = -1;
	return hit;
}
static bool toggle(const char *label, bool on, bool enabled) {
	return toggle_ex(label, on, enabled, NULL);
}
// Integer slider: live value in *v while dragging; returns true when committed.
static bool slider_ex(const char *label, int *v, int lo, int hi, const char *unit, bool enabled, const char *tip) {
	flow_newline();
	double lw = 190 * S, x = ui.cx + lw, y = ui.cy, w = fmin(ui.cw - lw - 80 * S, 420 * S), h = RH();
	int id = add_hit_tip(x, y, w, h, H_SLIDER, tip);
	bool commit = false;
	if (enabled && ui.active == id) {
		double t = (ui.drag_x - x) / w; t = t < 0 ? 0 : t > 1 ? 1 : t;
		*v = lo + (int)lround(t * (hi - lo));
	}
	if (enabled && ui.released == id) { commit = true; ui.released = -1; }
	if (enabled && is_focused(id) && ui.key_step) {
		*v += ui.key_step * ((hi - lo) >= 50 ? 5 : 1);
		ui.key_step = 0; commit = true;
	}
	if (*v < lo) *v = lo;
	if (*v > hi) *v = hi;
	if (ui.frame_h <= 0 || (y + h + 4 >= 0 && y - 4 <= ui.frame_h)) {
		text(ui.cx, y + (h - F() * 1.25) / 2, label, F(), false, C_MUTED, lw - 8);
		double t = hi > lo ? (double)(*v - lo) / (hi - lo) : 0;
		rect(x, y + h / 2 - 1, w, 2, enabled ? C_INK : C_LINE);
		double k = 16 * S, kx = x + t * w - k / 2;
		rect(kx, y + (h - k) / 2, k, k, enabled ? C_INK : C_LINE);
		char val[48]; snprintf(val, sizeof(val), "%d%s", *v, unit);
		text(x + w + 14 * S, y + (h - F() * 1.25) / 2, val, F(), true, enabled ? C_INK : C_MUTED, 0);
		focus_ring(x, y, w, h, id);
	}
	ui.cy += h + 6 * S;
	return commit;
}
static bool slider(const char *label, int *v, int lo, int hi, const char *unit, bool enabled) {
	return slider_ex(label, v, lo, hi, unit, enabled, NULL);
}
// "◀ value ▶" stepper; returns -1, 0 or +1.
static int stepper_ex(const char *label, const char *value, const char *tip) {
	flow_newline();
	double lw = 190 * S, h = RH(), b = h, x = ui.cx + lw, y = ui.cy;
	double tw = text_w(value, F(), true);
	double vw = fmax(tw + 24 * S, 150 * S);
	int r = 0;
	int idl = add_hit_tip(x, y, b, h, H_BUTTON, tip);
	int idr = add_hit_tip(x + b + vw - 3, y, b, h, H_BUTTON, tip);
	if (ui.frame_h <= 0 || (y + h + 4 >= 0 && y - 4 <= ui.frame_h)) {
		text(ui.cx, y + (h - F() * 1.25) / 2, label, F(), false, C_MUTED, lw - 8);
		rect(x, y, b, h, is_hovered(idl) ? C_HOVER : C_SURFACE);
		frame_rect(x, y, b, h, C_INK, 1.5);
		text(x + b / 2 - 5 * S, y + (h - F() * 1.25) / 2, "◀", F(), false, C_INK, 0);
		focus_ring(x, y, b, h, idl);
		rect(x + b - 1.5, y, vw, h, C_SURFACE);
		frame_rect(x + b - 1.5, y, vw, h, C_INK, 1.5);
		text(x + b + (vw - tw) / 2, y + (h - F() * 1.25) / 2, value, F(), true, C_INK, 0);
		rect(x + b + vw - 3, y, b, h, is_hovered(idr) ? C_HOVER : C_SURFACE);
		frame_rect(x + b + vw - 3, y, b, h, C_INK, 1.5);
		text(x + b + vw - 3 + b / 2 - 5 * S, y + (h - F() * 1.25) / 2, "▶", F(), false, C_INK, 0);
		focus_ring(x + b + vw - 3, y, b, h, idr);
	}
	if (ui.clicked == idl) { r = -1; ui.clicked = -1; }
	if (ui.clicked == idr) { r = 1; ui.clicked = -1; }
	ui.cy += h + 6 * S;
	return r;
}
static int stepper(const char *label, const char *value) {
	return stepper_ex(label, value, NULL);
}

static void field_sync(struct field *f) {
	int len = (int)strlen(f->buf);
	uint32_t h = field_hash(f->buf);
	if (!f->cursor_init || h != f->tracked_hash || f->cursor > len) {
		f->cursor = len;
		f->cursor_init = true;
		f->select_all = false;
		f->tracked_hash = h;
	}
	if (f->cursor < 0) f->cursor = 0;
}
static int utf8_prev(const char *s, int pos) {
	if (pos <= 0) return 0;
	pos--;
	while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80) pos--;
	return pos;
}
static int utf8_next(const char *s, int pos) {
	int len = (int)strlen(s);
	if (pos >= len) return len;
	pos++;
	while (pos < len && ((unsigned char)s[pos] & 0xC0) == 0x80) pos++;
	return pos;
}
// Draw a single-line editable text field with cursor, select-all, and horizontal scrolling.
static bool textfield_at(struct field *f, const char *placeholder, double x, double y, double w, double h,
			 bool password, bool in_sidebar, const char *tip) {
	field_sync(f);
	int id = add_hit_ex(x, y, w, h, H_FIELD, tip, in_sidebar, f);
	bool foc = is_focused(id);
	if (ui.frame_h <= 0 || (y + h + 4 >= 0 && y - 4 <= ui.frame_h)) {
		rect(x, y, w, h, C_SURFACE);
		frame_rect(x, y, w, h, foc ? C_INK : is_hovered(id) ? C_INK : C_MUTED, foc ? 2 : 1.2);
		char shown[FIELD_CAP];
		int cursor_shown = f->cursor;
		if (password) {
			size_t n = strlen(f->buf); n = n > 64 ? 64 : n;
			for (size_t i = 0; i < n; i++) shown[i] = '*';
			shown[n] = 0;
			if (cursor_shown > (int)n) cursor_shown = (int)n;
		} else {
			copy(shown, sizeof(shown), f->buf);
		}
		double px = in_sidebar ? 12.5 * S : F();
		double pad = 9 * S, inner = w - 2 * pad;
		double ty = y + (h - px * 1.25) / 2;
		if (!shown[0] && !foc) {
			text(x + pad, ty, placeholder, px, false, C_MUTED, inner);
		} else {
			double caret_x = 0, full_w = 0;
			int draw_scroll = 0;
			if (foc) {
				char prefix[FIELD_CAP];
				int cp = cursor_shown < (int)sizeof(prefix) - 1 ? cursor_shown : (int)sizeof(prefix) - 1;
				memcpy(prefix, shown, (size_t)cp); prefix[cp] = 0;
				text_ex(0, 0, prefix, px, false, false, NULL, 0, false, &caret_x);
				text_ex(0, 0, shown, px, false, false, NULL, 0, false, &full_w);
				if (inner > 12) {
					if (caret_x - f->scroll_px > inner - 4) f->scroll_px = (int)(caret_x - inner + 12);
					if (caret_x - f->scroll_px < 0) f->scroll_px = (int)fmax(0, caret_x - 12);
					if (full_w <= inner) f->scroll_px = 0;
				}
				draw_scroll = f->scroll_px;
			}
			cairo_save(ui.cr);
			cairo_rectangle(ui.cr, x + pad - 1, y + 2, inner + 2, h - 4);
			cairo_clip(ui.cr);
			if (foc && f->select_all && shown[0]) {
				rect(x + pad - draw_scroll, ty, fmin(full_w, inner + draw_scroll), px * 1.25, C_HOVER);
			}
			text_ex(x + pad - draw_scroll, ty, shown, px, false, false, C_INK, 0, false, NULL);
			if (foc) rect(x + pad + caret_x - draw_scroll, ty, 1.8, px * 1.25, C_INK);
			cairo_restore(ui.cr);
		}
	}
	if (foc) { ui.edit = f; ui.edit_password = password; }
	bool submit = ui.submit == id;
	if (submit) ui.submit = -1;
	return submit;
}
static bool textfield(struct field *f, const char *placeholder, double w, bool password) {
	double h = RH(), x, y;
	place(w, h, &x, &y);
	return textfield_at(f, placeholder, x, y, w, h, password, false, NULL);
}
// Selectable list row with optional right-hand detail; returns true when clicked.
static bool list_row_ex(const char *title, const char *detail, bool selected, const double *detail_color, const char *tip) {
	flow_newline();
	double h = 30 * S, x = ui.cx, y = ui.cy, w = ui.cw;
	int id = add_hit_tip(x, y, w, h, H_BUTTON, tip);
	if (ui.frame_h <= 0 || (y + h + 4 >= 0 && y - 4 <= ui.frame_h)) {
		if (selected) rect(x, y, w, h, C_INK);
		else {
			if (is_hovered(id)) rect(x, y, w, h - 1, C_HOVER);
			rect(x, y + h - 1, w, 1, C_LINE);
		}
		cube(x + 6 * S, y + (h - 12 * S) / 2, 12 * S, selected);
		if (selected) frame_rect(x + 6 * S, y + (h - 12 * S) / 2, 12 * S, 12 * S, C_WHITE3, 1.5);
		double dw = detail && *detail ? fmin(text_w(detail, 13 * S, false), w * .45) : 0;
		text(x + 28 * S, y + (h - F() * 1.25) / 2, title, F(), selected, selected ? C_WHITE3 : C_INK, w - 40 * S - dw);
		if (dw > 0) text(x + w - dw - 10 * S, y + (h - 13 * S * 1.25) / 2, detail, 13 * S, false,
				 selected ? C_WHITE3 : detail_color ? detail_color : C_MUTED, dw);
		focus_ring(x, y, w, h, id);
	}
	ui.cy += h;
	bool hit = ui.clicked == id;
	if (hit) ui.clicked = -1;
	return hit;
}
static bool list_row(const char *title, const char *detail, bool selected, const double *detail_color) {
	return list_row_ex(title, detail, selected, detail_color, NULL);
}
static void row_end(void) { flow_newline(); }
static void banner_root_needed(const char *detail) {
	flow_newline();
	double bx = ui.cx, by = ui.cy, bw = ui.cw;
	double msg_h = text_ex(0, 0, detail, 13 * S, false, false, NULL, bw - 28 * S, true, NULL);
	double bh = 14 * S + 20 * S + 6 * S + msg_h + 12 * S + RH() + 14 * S;
	rect(bx, by, bw, bh, C_SURFACE);
	frame_rect(bx, by, bw, bh, C_WARN, 1.5);
	rect(bx, by, 4 * S, bh, C_WARN);
	double save_cx = ui.cx, save_cw = ui.cw;
	ui.cx = bx + 16 * S; ui.cw = bw - 28 * S; ui.cy = by + 14 * S; ui.in_row = false;
	text(ui.cx, ui.cy, "Administrator access required", 15 * S, true, C_INK, ui.cw);
	ui.cy += 22 * S;
	ui.cy += text_ex(ui.cx, ui.cy, detail, 13 * S, false, false, C_MUTED, ui.cw, true, NULL) + 10 * S;
	if (button_ex("Unlock root access…", true, false, rs.state != ROOT_UNAVAILABLE && rs.state != ROOT_UNLOCKING))
		open_password_modal(NULL, NULL);
	if (button("Check root status")) { ui.page = PG_USERS; ui.focus = -1; refresh_page(true); }
	row_end();
	ui.cx = save_cx; ui.cw = save_cw;
	ui.cy = by + bh + 12 * S;
}
static void status_line(int t) {
	if (tables[t].loading && !tables[t].loaded) para("Loading…", NULL);
	else if (tables[t].needs_root) banner_root_needed(tables[t].err[0] ? tables[t].err : "Unlock administrator access to inspect and change these settings.");
	else if (tables[t].err[0]) para(tables[t].err, C_BAD);
}

// ------------------------------------------------------------- page state

static struct {
	// network
	bool scanned;
	// appearance
	struct field col[5], col_loaded[5]; bool col_init; struct field app_term, app_launcher, app_browser, apps_loaded[3];
	// keyboard
	struct field kb_filter, kb_test; char kb_layout[64], kb_variant[64]; bool kb_init; int rate, delay;
	char variants_for[64];
	char kb_loaded[2][64]; int rate_loaded, delay_loaded;
	// sound / power
	int vol, bright; bool vol_drag, bright_drag;
	// system
	struct field host, tz_filter; bool host_init;
	// users
	char selected_user[64];
	// firewall & net-switch
	int fw_action, fw_proto;
	struct field fw_port, fw_source;
	bool lockdown_persist, lockdown_loopback;
	// services
	struct field svc_filter;
	char svc_log_unit[96];
	// kernel & hardware
	struct field sysctl_filter, sysctl_val, sysctl_custom_key, sysctl_custom_val;
	char sysctl_selected[96], sysctl_loaded_val[128];
	struct field mod_filter, mod_name;
	struct field grub_timeout, grub_cmdline;
	char *grub_raw;
	// low-level: logind, journald, limits, hosts, sysconf
	int logind_idx[6], journald_idx[5];
	char *logind_raw, *journald_raw, *lim_raw;
	struct field lim_nofile, lim_nproc, lim_memlock, lim_core;
	struct field host_ip, host_names;
	struct field sysconf_filter, sysconf_val;
	char sysconf_selected[64], sysconf_loaded_val[256];
} st = { .vol = -1, .bright = -1, .lockdown_loopback = true };

static const char *COLOR_KEYS[5] = {"bg", "grid", "tabbar", "border", "unfocused"};
static const char *COLOR_NAMES[5] = {"Desktop background", "Grid lines", "Tab bar", "Focused border", "Unfocused tabs"};
static const struct { const char *name; const char *c[5]; } THEMES[] = {
	{"White cube", {"fbfbfb", "e0e0e0", "f5f5f5", "0d0d0d", "d4d4d4"}},
	{"Space", {"06080d", "0c0f15", "090c12", "697c99", "8995a8"}},
	{"Graphite", {"1b1b1b", "262626", "202020", "e6e6e6", "5a5a5a"}},
	{"Paper", {"f4efe6", "e3dccf", "ece6da", "2b2620", "cfc6b6"}},
};

static void refresh_page(bool force) {
	double age_limit = force ? 0 : 3;
	#define STALE(t) (force || !tables[t].loaded || now_s() - tables[t].stamp > age_limit)
	enum priv read_priv = (root_has_full_access() && !rs.stale_helper) ? P_PASS : P_USER;
	switch (ui.page) {
	case PG_PRIVACY: if (STALE(T_PRIVACY)) load(T_PRIVACY, P_PRIVACY, 1, "status"); break;
	case PG_NETWORK: if (STALE(T_NET)) load(T_NET, P_USER, 1, "net"); break;
	case PG_SOUND: if (STALE(T_SOUND) && !st.vol_drag) load(T_SOUND, P_USER, 1, "sound"); break;
	case PG_POWER: if (STALE(T_POWER) && !st.bright_drag) load(T_POWER, P_USER, 1, "power"); break;
	case PG_FIREWALL: if (force || !tables[T_FW].loaded) load(T_FW, P_FREE, 1, "firewall"); break;
	case PG_SERVICES:
		if (force || !tables[T_SERVICES].loaded) load(T_SERVICES, P_FREE, 1, "services");
		if (force && st.svc_log_unit[0]) load(T_SVCLOG, P_PASS, 2, "service-log", st.svc_log_unit);
		break;
	case PG_USERS:
		if (force || !tables[T_USERS].loaded) load(T_USERS, P_USER, 1, "users");
		if (force || !tables[T_ROOT].loaded) load(T_ROOT, P_USER, 1, "root-status");
		break;
	case PG_UPDATES: if (force || !tables[T_UPDATES].loaded) load(T_UPDATES, P_USER, 1, "updates"); break;
	case PG_KEYBOARD: if (!tables[T_LAYOUTS].loaded) load(T_LAYOUTS, P_USER, 1, "layouts"); break;
	case PG_BUS: if (force || !tables[T_BUS].loaded) load(T_BUS, P_USER, 1, "bus"); break;
	case PG_KERNEL: if (force || !tables[T_KERNEL].loaded) load(T_KERNEL, read_priv, 1, "kernel"); break;
	case PG_LOWLEVEL: if (force || !tables[T_LOWLEVEL].loaded) load(T_LOWLEVEL, read_priv, 1, "lowlevel"); break;
	case PG_SYSTEM:
		if (STALE(T_SYS)) load(T_SYS, P_USER, 1, "system");
		if (force || !tables[T_DISKS].loaded) load(T_DISKS, P_USER, 1, "disks");
		if (!tables[T_ZONES].loaded) load(T_ZONES, P_USER, 1, "timezones");
		break;
	default: break;
	}
	#undef STALE
}

// ------------------------------------------------------------------ pages

static void page_network(void) {
	heading("Wi-Fi");
	status_line(T_NET);
	const char *present = tv(T_NET, "net", "present"), *state = tv(T_NET, "net", "association_state");
	bool have = yes(present);
	const char *svc = tv(T_NET, "net", "service");
	kv("Adapter", tables[T_NET].loaded ? (have ? tv(T_NET, "net", "interface") : "D-Link dongle not plugged in") : "", have ? NULL : C_BAD);
	kv("Connection", state, !strcmp(state, "connected") || !strcmp(state, "completed") ? C_GOOD : NULL);
	const char *sig = tv(T_NET, "net", "signal_dbm");
	char sigtxt[64] = "";
	if (*sig) { int d = atoi(sig); snprintf(sigtxt, sizeof(sigtxt), "%s dBm (%s)", sig, d > -55 ? "excellent" : d > -67 ? "good" : d > -75 ? "fair" : "weak"); }
	kv("Signal", sigtxt, NULL);
	kv("IPv4 address", tv(T_NET, "net", "ipv4_address"), NULL);
	kv("Gateway", tv(T_NET, "net", "default_route"), NULL);
	kv("DNS servers", tv(T_NET, "net", "dns_servers"), NULL);
	const char *inet = tv(T_NET, "net", "connectivity_ok");
	kv("Internet", !*inet ? "" : yes(inet) ? "reachable" : "not reachable", !*inet ? NULL : yes(inet) ? C_GOOD : C_BAD);
	kv("Wi-Fi service", svc, !strcmp(svc, "enabled") ? NULL : C_WARN);
	const char *summary = tv(T_NET, "net", "summary");
	if (*summary) para(summary, NULL);
	if (button("Scan for networks")) { st.scanned = true; load(T_SCAN, P_FREE, 1, "net-scan"); }
	if (button("Add network…")) {
		modal.kind = M_ADD_WIFI; field_set(&modal.a, ""); field_set(&modal.b, ""); modal.err[0] = 0; modal.need_focus = true; ui.focus = -1;
		copy(modal.title, sizeof(modal.title), "Add a Wi-Fi network");
		copy(modal.text, sizeof(modal.text), "WPA2 personal. The passphrase is hashed and stored root-only in /etc/whitecube/network.");
		copy(modal.ok_label, sizeof(modal.ok_label), "Save and connect");
	}
	if (button("Restart Wi-Fi")) action("Restart Wi-Fi", P_FREE, 1, "net-reconnect");
	if (strcmp(svc, "enabled") && tables[T_NET].loaded && button_ex("Turn Wi-Fi service on", true, false, true))
		action("Enable Wi-Fi service", P_PASS, 3, "service", "enable", "whitecube-network.service");
	row_end();

	heading("Saved networks");
	int saved = 0;
	for (int i = 0; i < tables[T_NET].n; i++) {
		struct row *r = &tables[T_NET].rows[i];
		if (strcmp(r->f[0], "profile")) continue;
		saved++;
		flow_newline();
		text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, r->f[2], F(), true, C_INK, ui.cw * .5);
		ui.in_row = true; ui.row_x = ui.cx + ui.cw * .5; ui.row_h = RH();
		if (button("Connect")) action("Connect", P_FREE, 2, "net-connect", r->f[1]);
		if (button("Forget")) {
			char t[160]; snprintf(t, sizeof(t), "Forget %s? Its passphrase is removed from this computer.", r->f[2]);
			struct pending p = make_pending("Forget network", P_PASS, 2, "net-forget", r->f[1]);
			confirm("Forget network", t, "Forget", true, &p);
		}
		row_end();
	}
	if (!saved && tables[T_NET].loaded) para("No saved networks. Scan, or use Add network.", NULL);

	if (st.scanned) {
		heading("Networks in range");
		status_line(T_SCAN);
		if (tables[T_SCAN].loading) para("Scanning…", NULL);
		for (int i = 0; i < tables[T_SCAN].n; i++) {
			struct row *r = &tables[T_SCAN].rows[i];
			if (strcmp(r->f[0], "ap")) continue;
			int dbm = atoi(r->f[2]);
			char detail[96]; snprintf(detail, sizeof(detail), "%s  ·  %s  ·  %s GHz", r->f[4],
				dbm > -55 ? "▮▮▮▮" : dbm > -67 ? "▮▮▮▯" : dbm > -75 ? "▮▮▯▯" : "▮▯▯▯", atoi(r->f[3]) > 4000 ? "5" : "2.4");
			if (list_row(r->f[1], detail, false, NULL)) {
				const char *id = NULL;
				for (int k = 0; k < tables[T_NET].n; k++)
					if (!strcmp(tables[T_NET].rows[k].f[0], "profile") && !strcmp(tables[T_NET].rows[k].f[2], r->f[1])) id = tables[T_NET].rows[k].f[1];
				if (id) action("Connect", P_FREE, 2, "net-connect", id);
				else if (!strcmp(r->f[4], "open")) toast("Open networks are not supported by cube-net (WPA2 only)");
				else {
					modal.kind = M_ADD_WIFI; field_set(&modal.a, r->f[1]); field_set(&modal.b, ""); modal.err[0] = 0; modal.need_focus = true; ui.focus = -1;
					copy(modal.title, sizeof(modal.title), "Connect to Wi-Fi");
					copy(modal.text, sizeof(modal.text), "Enter the WPA2 passphrase. It is hashed and stored root-only.");
					copy(modal.ok_label, sizeof(modal.ok_label), "Save and connect");
				}
			}
		}
	}
}

static const char *transform_name(int t) {
	static const char *n[] = {"Normal", "90°", "180°", "270°", "Flipped", "Flipped 90°", "Flipped 180°", "Flipped 270°"};
	return t >= 0 && t < 8 ? n[t] : "?";
}
static void page_display(void) {
	if (!om.mgr) {
		heading("Displays");
		para(g.render_only ? "Display settings are read live from the compositor; open the panel inside whitecube."
			: "This compositor does not offer output management. Log out and back in after updating whitecube.", C_WARN);
		return;
	}
	for (int i = 0; i < om.n; i++) {
		struct ohead *hd = &om.heads[i];
		if (!hd->live) continue;
		char title[256];
		snprintf(title, sizeof(title), "%s  %s %s", hd->name, hd->make, hd->model);
		heading(title);
		if (hd->pw > 0) { char size[64]; snprintf(size, sizeof(size), "%d × %d mm (%.1f\")", hd->pw, hd->ph, sqrt(hd->pw * hd->pw + hd->ph * hd->ph) / 25.4); kv("Physical size", size, NULL); }
		if (toggle("Screen on", hd->p_enabled, true)) { hd->p_enabled = !hd->p_enabled; hd->edited = true; }
		row_end();
		if (!hd->p_enabled) continue;
		char mode[64] = "auto";
		if (hd->p_mode >= 0 && hd->p_mode < hd->nmodes) {
			struct omode *m = &hd->modes[hd->p_mode];
			snprintf(mode, sizeof(mode), "%d × %d @ %.2f Hz%s", m->w, m->h, m->refresh / 1000.0, m->preferred ? " ★" : "");
		}
		int d = stepper("Resolution", mode);
		if (d && hd->nmodes) { hd->p_mode = (hd->p_mode + d + hd->nmodes) % hd->nmodes; hd->edited = true; }
		char scale[16]; snprintf(scale, sizeof(scale), "%.2f×", hd->p_scale);
		d = stepper("Scale", scale);
		if (d) { hd->p_scale = fmin(3, fmax(.5, round((hd->p_scale + d * .25) * 4) / 4)); hd->edited = true; }
		d = stepper("Rotation", transform_name(hd->p_transform));
		if (d) { hd->p_transform = (hd->p_transform + d + 8) % 8; hd->edited = true; }
		flow_newline();
		text(ui.cx, ui.cy + 8 * S, "Position (x, y)", F(), false, C_MUTED, 0);
		ui.in_row = true; ui.row_x = ui.cx + 190 * S; ui.row_h = 0;
		char orig_x[24], orig_y[24];
		snprintf(orig_x, sizeof(orig_x), "%d", hd->x);
		snprintf(orig_y, sizeof(orig_y), "%d", hd->y);
		textfield(&hd->fx, "0", 100 * S, false);
		textfield(&hd->fy, "0", 100 * S, false);
		if (strcmp(hd->fx.buf, orig_x) || strcmp(hd->fy.buf, orig_y)) hd->edited = true;
		row_end();
	}
	if (!om.n) para("No screens reported yet.", NULL);
	spacer(6);
	bool edited = false;
	for (int i = 0; i < om.n; i++) edited |= om.heads[i].edited;
	if (edited) ui.page_dirty = true;
	if (button_ex(om.pending_config ? "Applying…" : "Apply", true, false, edited && !om.pending_config)) outputs_apply();
	if (button_ex("Revert", false, false, edited && !om.pending_config)) for (int i = 0; i < om.n; i++) head_reset_pending(&om.heads[i]);
	row_end();
	para("Applied settings are saved to ~/.config/whitecube/outputs and restored at login. Scale also resizes whitecube's tabs and grid.", NULL);
}

static bool valid_hex(const char *s) {
	if (*s == '#') s++;
	if (strlen(s) != 6) return false;
	for (int i = 0; i < 6; i++) if (!isxdigit((unsigned char)s[i])) return false;
	return true;
}
static void page_appearance(void) {
	if (!st.col_init) {
		for (int i = 0; i < 5; i++) copy(st.col[i].buf, sizeof(st.col[i].buf), cfg_get(COLOR_KEYS[i], ""));
		copy(st.app_term.buf, 256, cfg_get("terminal", "")); copy(st.app_launcher.buf, 256, cfg_get("launcher", ""));
		copy(st.app_browser.buf, 256, cfg_get("browser_cmd", ""));
		for (int i = 0; i < 5; i++) st.col_loaded[i] = st.col[i];
		st.apps_loaded[0] = st.app_term; st.apps_loaded[1] = st.app_launcher; st.apps_loaded[2] = st.app_browser;
		st.col_init = true;
	}
	for (int i = 0; i < 5; i++) {
		const char *current = cfg_get(COLOR_KEYS[i], THEMES[0].c[i]);
		if (!strcmp(st.col[i].buf, st.col_loaded[i].buf)) copy(st.col[i].buf, 256, current);
		copy(st.col_loaded[i].buf, 256, current);
	}
	struct field *app_fields[] = {&st.app_term, &st.app_launcher, &st.app_browser};
	const char *app_keys[] = {"terminal", "launcher", "browser_cmd"};
	for (int i = 0; i < 3; i++) {
		const char *current = cfg_get(app_keys[i], "");
		if (!strcmp(app_fields[i]->buf, st.apps_loaded[i].buf)) copy(app_fields[i]->buf, 256, current);
		copy(st.apps_loaded[i].buf, 256, current);
	}
	heading("Theme");
	para("Applies to whitecube within a second. Presets set all five colours.", NULL);
	for (size_t t = 0; t < sizeof(THEMES) / sizeof(THEMES[0]); t++) {
		bool current = true;
		for (int i = 0; i < 5; i++) current &= !strcasecmp(cfg_get(COLOR_KEYS[i], ""), THEMES[t].c[i]);
		if (button_ex(THEMES[t].name, current, false, true)) {
			bool queued = cfg_set_many(5, COLOR_KEYS, THEMES[t].c);
			for (int i = 0; i < 5; i++) copy(st.col[i].buf, 256, THEMES[t].c[i]);
			if (queued) toast("Saving theme %s…", THEMES[t].name);
		}
	}
	row_end();
	heading("Colours");
	bool submit = false;
	for (int i = 0; i < 5; i++) {
		flow_newline();
		double y = ui.cy, sw = RH();
		unsigned r = 128, gg = 128, b = 128;
		const char *hx = st.col[i].buf[0] == '#' ? st.col[i].buf + 1 : st.col[i].buf;
		bool ok = valid_hex(st.col[i].buf) && sscanf(hx, "%02x%02x%02x", &r, &gg, &b) == 3;
		cairo_set_source_rgb(ui.cr, r / 255.0, gg / 255.0, b / 255.0);
		cairo_rectangle(ui.cr, ui.cx, y, sw, sw); cairo_fill(ui.cr);
		frame_rect(ui.cx, y, sw, sw, C_INK, 1.5);
		text(ui.cx + sw + 12 * S, y + (RH() - F() * 1.25) / 2, COLOR_NAMES[i], F(), false, C_INK, 0);
		ui.in_row = true; ui.row_x = ui.cx + 230 * S; ui.row_h = RH();
		submit |= textfield(&st.col[i], "rrggbb", 140 * S, false);
		if (!ok) text(ui.row_x, y + (RH() - F() * 1.25) / 2, "6 hex digits", 13 * S, false, C_BAD, 0);
		row_end();
	}
	if (button_ex("Apply colours", true, false, true) || submit) {
		bool all = true;
		for (int i = 0; i < 5; i++) all &= valid_hex(st.col[i].buf);
		if (!all) toast("Each colour needs 6 hex digits, like fbfbfb");
		else {
			const char *vals[5]; char clean[5][8];
			for (int i = 0; i < 5; i++) { copy(clean[i], 8, st.col[i].buf[0] == '#' ? st.col[i].buf + 1 : st.col[i].buf); vals[i] = clean[i]; }
			if (cfg_set_many(5, COLOR_KEYS, vals)) toast("Saving colours…");
		}
	}
	row_end();

	heading("Tabs and grid");
	char v[32];
	int tw = atoi(cfg_get("tab_w", "180")), th = atoi(cfg_get("tab_h", "40")), gs = atoi(cfg_get("grid_step", "64"));
	snprintf(v, sizeof(v), "%d px", tw);
	int d = stepper("Tab width", v);
	if (d) { snprintf(v, sizeof(v), "%d", tw + d * 10 < 60 ? 60 : tw + d * 10 > 400 ? 400 : tw + d * 10); cfg_set("tab_w", v); }
	snprintf(v, sizeof(v), "%d px", th);
	d = stepper("Tab bar height", v);
	if (d) { snprintf(v, sizeof(v), "%d", th + d * 2 < 20 ? 20 : th + d * 2 > 80 ? 80 : th + d * 2); cfg_set("tab_h", v); }
	snprintf(v, sizeof(v), "%d px", gs);
	d = stepper("Grid spacing", v);
	if (d) { snprintf(v, sizeof(v), "%d", gs + d * 8 < 16 ? 16 : gs + d * 8 > 256 ? 256 : gs + d * 8); cfg_set("grid_step", v); }

	heading("Accessibility");
	if (slider("Interface scale", &acc.ui_scale, 80, 160, " %", true)) { acc_save(); S = acc.ui_scale / 100.0; }
	if (slider("Terminal text scale", &acc.terminal_scale, 80, 200, " %", true)) acc_save();
	if (toggle("Strong contrast", acc.strong, true)) { acc.strong = !acc.strong; acc_save(); }
	if (toggle("Reduce motion", acc.reduced_motion, true)) { acc.reduced_motion = !acc.reduced_motion; acc_save(); }
	row_end();

	heading("Clock");
	bool twelve = !strcmp(cfg_get("clock_format", "24h"), "12h");
	if (button_ex("24-hour", !twelve, false, !any_action_running())) cfg_set("clock_format", "24h");
	if (button_ex("12-hour", twelve, false, !any_action_running())) cfg_set("clock_format", "12h");
	row_end();
	bool seconds = !strcmp(cfg_boolean("clock_seconds", "0"), "1");
	if (toggle("Show seconds", seconds, !any_action_running())) cfg_set("clock_seconds", seconds ? "0" : "1");
	row_end();

	heading("Wallpaper");
	para("The wallpaper is the living cube field (cube-ca).", NULL);
	bool cosmos = !strcmp(cfg_boolean("cosmos", "0"), "1");
	if (toggle_ex("Cosmic zoom (next login)", cosmos, !any_action_running(),
		"Start cube-ca with the cosmic-zoom journey instead of the plain cube field. This is more visually rich but more CPU-intensive; the saved choice is applied the next time the wallpaper starts.") )
		cfg_set("cosmos", cosmos ? "0" : "1");
	row_end();
	if (button("Next wallpaper")) spawn_detached("whitecube-next-wallpaper");
	if (button("Field controls…")) spawn_detached("/usr/bin/whitecube-terminal -T 'Cube field controls' cube-ca --menu");
	row_end();

	heading("Applications");
	struct { const char *label, *key; struct field *f; } apps[] = {
		{"Terminal (Alt+Enter)", "terminal", &st.app_term}, {"Launcher (Alt+D)", "launcher", &st.app_launcher},
		{"Browser (Alt+W)", "browser_cmd", &st.app_browser},
	};
	for (int i = 0; i < 3; i++) {
		flow_newline();
		text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, apps[i].label, F(), false, C_MUTED, 0);
		ui.in_row = true; ui.row_x = ui.cx + 190 * S; ui.row_h = RH();
		if (textfield(apps[i].f, "command", fmin(ui.cw - 190 * S, 560 * S), false) && apps[i].f->buf[0]) {
			if (cfg_set(apps[i].key, apps[i].f->buf)) toast("Saving %s…", apps[i].label);
		}
		row_end();
	}
	para("Press Enter in a field to save it.", NULL);
}

static const struct { const char *option, *label; } KB_OPTIONS[] = {
	{"caps:escape", "Caps Lock is Escape"}, {"ctrl:nocaps", "Caps Lock is Ctrl"},
	{"compose:ralt", "Right Alt is Compose"}, {"grp:alt_shift_toggle", "Alt+Shift switches layout"},
	{"altwin:swap_alt_win", "Swap Alt and Super"},
};
static bool option_on(const char *opts, const char *o) {
	size_t n = strlen(o);
	for (const char *p = opts; (p = strstr(p, o)); p += n)
		if ((p == opts || p[-1] == ',') && (p[n] == 0 || p[n] == ',')) return true;
	return false;
}
static void option_toggle(char *opts, size_t cap, const char *o) {
	char out[256] = ""; bool had = option_on(opts, o);
	char tmp[256]; copy(tmp, sizeof(tmp), opts);
	for (char *save = NULL, *t = strtok_r(tmp, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
		if (!strcmp(t, o) || (!had && ((!strcmp(o, "caps:escape") && !strcmp(t, "ctrl:nocaps")) || (!strcmp(o, "ctrl:nocaps") && !strcmp(t, "caps:escape"))))) continue;
		if (out[0]) strncat(out, ",", sizeof(out) - strlen(out) - 1);
		strncat(out, t, sizeof(out) - strlen(out) - 1);
	}
	if (!had) { if (out[0]) strncat(out, ",", sizeof(out) - strlen(out) - 1); strncat(out, o, sizeof(out) - strlen(out) - 1); }
	copy(opts, cap, out);
}
static void page_keyboard(void) {
	if (!st.kb_init) {
		copy(st.kb_layout, sizeof(st.kb_layout), cfg_get("xkb_layout", ""));
		copy(st.kb_variant, sizeof(st.kb_variant), cfg_get("xkb_variant", ""));
		st.rate = atoi(cfg_get("repeat_rate", "25")); st.delay = atoi(cfg_get("repeat_delay", "600"));
		copy(st.kb_loaded[0], 64, st.kb_layout); copy(st.kb_loaded[1], 64, st.kb_variant);
		st.rate_loaded = st.rate; st.delay_loaded = st.delay;
		st.kb_init = true;
	}
	if (!strcmp(st.kb_layout, st.kb_loaded[0]) && !strcmp(st.kb_variant, st.kb_loaded[1])) {
		copy(st.kb_layout, sizeof(st.kb_layout), cfg_get("xkb_layout", ""));
		copy(st.kb_variant, sizeof(st.kb_variant), cfg_get("xkb_variant", ""));
	}
	if (st.rate == st.rate_loaded) st.rate = atoi(cfg_get("repeat_rate", "25"));
	if (st.delay == st.delay_loaded) st.delay = atoi(cfg_get("repeat_delay", "600"));
	copy(st.kb_loaded[0], 64, cfg_get("xkb_layout", "")); copy(st.kb_loaded[1], 64, cfg_get("xkb_variant", ""));
	st.rate_loaded = atoi(cfg_get("repeat_rate", "25")); st.delay_loaded = atoi(cfg_get("repeat_delay", "600"));
	const char *layout = cfg_get("xkb_layout", ""), *variant = cfg_get("xkb_variant", "");
	char opts[256]; copy(opts, sizeof(opts), cfg_get("xkb_options", ""));
	heading("Layout");
	char cur[160]; snprintf(cur, sizeof(cur), "%s%s%s", *layout ? layout : "us (default)", *variant ? " / " : "", variant);
	kv("In use", cur, NULL);
	status_line(T_LAYOUTS);
	flow_newline();
	textfield(&st.kb_filter, "Filter layouts, e.g. german or fr", fmin(ui.cw, 420 * S), false);
	row_end();
	int shown = 0;
	for (int i = 0; i < tables[T_LAYOUTS].n && shown < 8; i++) {
		struct row *r = &tables[T_LAYOUTS].rows[i];
		if (st.kb_filter.buf[0] ? !strcasestr(r->f[2], st.kb_filter.buf) && strcasecmp(r->f[1], st.kb_filter.buf)
		                        : strcmp(r->f[1], st.kb_layout) != 0) continue;
		shown++;
		if (list_row(r->f[2], r->f[1], !strcmp(r->f[1], st.kb_layout), NULL)) {
			copy(st.kb_layout, sizeof(st.kb_layout), r->f[1]); st.kb_variant[0] = 0;
		}
	}
	if (!st.kb_filter.buf[0]) para("Type in the filter to choose another layout.", NULL);
	if (st.kb_layout[0] && !strchr(st.kb_layout, ',') && strcmp(st.variants_for, st.kb_layout)) {
		copy(st.variants_for, sizeof(st.variants_for), st.kb_layout);
		table_set(&tables[T_VARIANTS], "");
		load(T_VARIANTS, P_USER, 2, "variants", st.kb_layout);
	}
	if (st.kb_layout[0] && !strchr(st.kb_layout, ',')) {
		heading("Variant");
		if (list_row("Default", "", !st.kb_variant[0], NULL)) st.kb_variant[0] = 0;
		int nv = 0;
		for (int i = 0; i < tables[T_VARIANTS].n && nv < 40; i++, nv++) {
			struct row *r = &tables[T_VARIANTS].rows[i];
			if (list_row(r->f[2], r->f[1], !strcmp(r->f[1], st.kb_variant), NULL))
				copy(st.kb_variant, sizeof(st.kb_variant), r->f[1]);
		}
	}
	heading("Options");
	for (size_t i = 0; i < sizeof(KB_OPTIONS) / sizeof(KB_OPTIONS[0]); i++) {
		if (toggle(KB_OPTIONS[i].label, option_on(opts, KB_OPTIONS[i].option), true)) {
			option_toggle(opts, sizeof(opts), KB_OPTIONS[i].option);
			cfg_set("xkb_options", opts);
		}
		row_end();
	}
	heading("Key repeat");
	slider("Repeat rate (0 = off)", &st.rate, 0, 100, " /s", true);
	slider("Delay before repeat", &st.delay, 100, 2000, " ms", true);
	spacer(4);
	bool changed = strcmp(st.kb_layout, layout) || strcmp(st.kb_variant, variant) ||
		st.rate != atoi(cfg_get("repeat_rate", "25")) || st.delay != atoi(cfg_get("repeat_delay", "600"));
	if (changed) ui.page_dirty = true;
	if (button_ex("Apply to desktop", true, false, changed)) {
		char rate[16], delay[16];
		snprintf(rate, sizeof(rate), "%d", st.rate); snprintf(delay, sizeof(delay), "%d", st.delay);
		const char *k[4] = {"xkb_layout", "xkb_variant", "repeat_rate", "repeat_delay"};
		const char *v[4] = {st.kb_layout, st.kb_variant, rate, delay};
		if (cfg_set_many(4, k, v)) toast("Saving keyboard preferences…");
	}
	if (button_ex("Also use for text consoles…", false, false, st.kb_layout[0] != 0))
		action("Console keyboard", P_PASS, 3, "console-keyboard", st.kb_layout, st.kb_variant);
	row_end();
	heading("Try it");
	flow_newline();
	textfield(&st.kb_test, "Type here to test the layout", fmin(ui.cw, 560 * S), false);
	row_end();
}

/* These controls share the same dconf keys as the Advanced editor. */
static void native_toggle(const char *key, const char *label, const char *fallback) {
	bool on = !strcmp(cfg_boolean(key, fallback), "1");
	if (toggle(label, on, !any_action_running())) cfg_set(key, on ? "0" : "1");
	row_end();
}
static void page_pointer(void) {
	heading("Mouse & touchpad");
	para("Changes apply to supported devices within one second in the updated compositor, including devices connected later. Devices without a capability keep their own behaviour.", NULL);
	static int speed; static bool dragging;
	if (!dragging) speed = atoi(cfg_get("pointer_speed", "0"));
	int before = speed;
	bool commit = slider("Pointer speed", &speed, -100, 100, " %", !any_action_running());
	dragging = ui.active >= 0 && (dragging || speed != before);
	if (commit) { char value[16]; snprintf(value, sizeof(value), "%d", speed); cfg_set("pointer_speed", value); dragging = false; }
	native_toggle("natural_scroll", "Natural scrolling", "0");
	native_toggle("left_handed", "Left-handed buttons", "0");
	heading("Touchpad");
	native_toggle("tap_to_click", "Tap to click", "0");
	native_toggle("disable_while_typing", "Disable while typing", "1");
	para("Advanced shows which values you have overridden. Resetting an input preference restores the device default unless your config file specifies a value.", NULL);
}

static struct {
	struct field search, value;
	char selected[64], last_value[256], last_search[256];
	bool modified_only;
	int offset;
} advanced;
static int pref_compare(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static const char *pref_origin(const char *key) {
	for (int i = 0; i < ncfg_prefs; i++) if (!strcmp(cfg_prefs[i].key, key)) return "Your dconf override";
	for (int i = 0; i < ncfg_user; i++) if (!strcmp(cfg_user[i].key, key)) return "Your Whitecube config file";
	for (int i = 0; i < ncfg_sys; i++) if (!strcmp(cfg_sys[i].key, key)) return "System Whitecube config file";
	return "Built-in / input-device default";
}
// ---------------------------------------------------------------- bus page
static void bus_field(const char *label, struct field *f, const char *placeholder, bool *submit) {
	flow_newline();
	ui.cy += 4 * S;
	text(ui.cx, ui.cy, label, F(), false, C_MUTED, ui.cw);
	ui.cy += F() * 1.25 + 6 * S;
	*submit |= textfield(f, placeholder, fmin(ui.cw, 460 * S), false);
	flow_newline();
}

static void page_bus(void) {
	static struct {
		char *raw;
		struct field socket, allow_file, allows, file_patterns;
		int audit, seccomp, insecure;
		char orig_socket[FIELD_CAP], orig_allow_file[FIELD_CAP], orig_allows[FIELD_CAP], orig_patterns[FIELD_CAP];
		int orig_audit, orig_seccomp, orig_insecure;
	} bs;
	struct table *t = &tables[T_BUS];
	status_line(T_BUS);
	if (t->loaded && t->data && (!bs.raw || strcmp(bs.raw, t->data))) {
		for (int i = 0; i < t->n; i++) {
			struct row *r = &t->rows[i];
			if (r->n < 2 || strcmp(r->f[0], "bus")) continue;
			if (!strcmp(r->f[1], "config") && r->n >= 7) {
				field_set(&bs.socket, r->f[2]);
				bs.audit = atoi(r->f[3]) ? 1 : 0;
				bs.seccomp = !strcmp(r->f[4], "errno") ? 1 : !strcmp(r->f[4], "off") ? 2 : 0;
				bs.insecure = atoi(r->f[5]) ? 1 : 0;
				field_set(&bs.allow_file, r->f[6]);
				field_set(&bs.allows, r->n > 7 ? r->f[7] : "");
				copy(bs.orig_socket, sizeof(bs.orig_socket), bs.socket.buf);
				copy(bs.orig_allow_file, sizeof(bs.orig_allow_file), bs.allow_file.buf);
				copy(bs.orig_allows, sizeof(bs.orig_allows), bs.allows.buf);
				bs.orig_audit = bs.audit; bs.orig_seccomp = bs.seccomp; bs.orig_insecure = bs.insecure;
			} else if (!strcmp(r->f[1], "allow-file-patterns") && r->n >= 2) {
				field_set(&bs.file_patterns, r->n > 2 ? r->f[2] : "");
				copy(bs.orig_patterns, sizeof(bs.orig_patterns), bs.file_patterns.buf);
			}
		}
		free(bs.raw); bs.raw = strdup(t->data);
	}
	heading("Session bus");
	const char *bstate = tv(T_BUS, "bus", "service");
	if (*bstate) kv_badge("Service status", bstate, !strcmp(bstate, "active") ? C_GOOD : C_WARN);
	para("whitecube-bus is the active session bus, started by the whitecube-bus user service. Saving restarts it.", NULL);
	heading("Connection");
	bool submit = false;
	bus_field("Socket path (empty = $XDG_RUNTIME_DIR/bus)", &bs.socket, "/run/user/1000/bus", &submit);
	bus_field("Allow-file path", &bs.allow_file, "/etc/whitecube/bus-allow.conf", &submit);
	heading("Security");
	if (toggle("Audit routing log", bs.audit, true)) bs.audit = !bs.audit;
	const char *modes[3] = { "kill", "errno", "off" };
	const char *descs[3] = { "kill process on policy violation (default)", "return EPERM errno on violation", "no syscall filter" };
	for (int i = 0; i < 3; i++)
		if (list_row(modes[i], descs[i], bs.seccomp == i, NULL)) bs.seccomp = i;
	if (toggle("Allow insecure socket directory (testing only)", bs.insecure, true)) bs.insecure = !bs.insecure;
	heading("Name allowlists");
	para("Well-known D-Bus names these patterns permit, space separated. 'foo.*' matches the foo prefix.", NULL);
	bus_field("Extra --allow patterns", &bs.allows, "org.example.*", &submit);
	bus_field("Allow-file patterns", &bs.file_patterns, "org.chromium.Chromium.*", &submit);
	row_end();
	if (bs.raw && (strcmp(bs.socket.buf, bs.orig_socket) || strcmp(bs.allow_file.buf, bs.orig_allow_file) ||
	    strcmp(bs.allows.buf, bs.orig_allows) || strcmp(bs.file_patterns.buf, bs.orig_patterns) ||
	    bs.audit != bs.orig_audit || bs.seccomp != bs.orig_seccomp || bs.insecure != bs.orig_insecure))
		ui.page_dirty = true;
	if (button_ex("Save bus settings", true, false, true) || submit) {
		char audit[2], insecure[2];
		snprintf(audit, sizeof(audit), "%d", bs.audit);
		snprintf(insecure, sizeof(insecure), "%d", bs.insecure);
		action("Save bus settings", P_PASS, 8, "bus-set", bs.socket.buf, audit, modes[bs.seccomp], insecure,
		       bs.allow_file.buf, bs.allows.buf, bs.file_patterns.buf);
	}
}

struct pref_meta {
	const char *key;
	char *title, *desc, *fallback, *range_str;
	char config[64];
	bool is_bool;
};
static struct pref_meta *pref_metas;
static gsize pref_meta_count;

static void pref_metas_free(void) {
	if (!pref_metas) return;
	for (gsize i = 0; i < pref_meta_count; i++) {
		g_free(pref_metas[i].title);
		g_free(pref_metas[i].desc);
		g_free(pref_metas[i].fallback);
		g_free(pref_metas[i].range_str);
	}
	free(pref_metas);
	pref_metas = NULL;
	pref_meta_count = 0;
}

static void pref_metas_ensure(void) {
	if (pref_metas) return;
	gsize count = g_strv_length(wc_pref_keys);
	qsort(wc_pref_keys, count, sizeof(char *), pref_compare);
	pref_metas = calloc(count ? count : 1, sizeof(*pref_metas));
	if (!pref_metas) return;
	for (gsize i = 0; i < count; i++) {
		GSettingsSchemaKey *sk = g_settings_schema_get_key(wc_schema, wc_pref_keys[i]);
		GVariant *def = g_settings_schema_key_get_default_value(sk);
		GVariant *rng = g_settings_schema_key_get_range(sk);
		pref_metas[i].key = wc_pref_keys[i];
		pref_metas[i].title = g_strdup(g_settings_schema_key_get_summary(sk));
		pref_metas[i].desc = g_strdup(g_settings_schema_key_get_description(sk));
		pref_metas[i].fallback = wc_pref_text(def);
		pref_metas[i].range_str = rng ? g_variant_print(rng, FALSE) : g_strdup("");
		pref_metas[i].is_bool = g_variant_is_of_type(def, G_VARIANT_TYPE_BOOLEAN);
		copy(pref_metas[i].config, sizeof(pref_metas[i].config), wc_pref_keys[i]);
		for (char *p = pref_metas[i].config; *p; p++) if (*p == '-') *p = '_';
		if (rng) g_variant_unref(rng);
		g_variant_unref(def);
		g_settings_schema_key_unref(sk);
	}
	pref_meta_count = count;
}

static void page_advanced(void) {
	if (!wc_prefs_init()) { para("The Whitecube settings schema is missing. Reinstall the Whitecube bundle.", C_BAD); return; }
	para("Whitecube preferences. Changes apply live in the updated desktop. Reset removes only the selected override and restores the inherited config or device default.", NULL);
	if (button_ex_tip("Export profile…", false, false, !any_action_running(), "Save all explicit dconf overrides to a private JSON file (0600).")) {
		modal.kind = M_PROFILE_EXPORT; field_set(&modal.a, "~/whitecube-settings.json"); modal.err[0] = 0; modal.need_focus = true;
		copy(modal.title, sizeof(modal.title), "Export settings profile");
		copy(modal.text, sizeof(modal.text), "Write your explicit desktop preference overrides to a private JSON file (mode 0600).");
		copy(modal.ok_label, sizeof(modal.ok_label), "Export");
		modal.danger = false;
	}
	if (button_ex_tip("Import profile…", false, false, !any_action_running(), "Validate and merge preferences from a Whitecube JSON profile.")) {
		modal.kind = M_PROFILE_IMPORT; field_set(&modal.a, "~/whitecube-settings.json"); modal.err[0] = 0; modal.need_focus = true;
		copy(modal.title, sizeof(modal.title), "Import settings profile");
		copy(modal.text, sizeof(modal.text), "Validate and apply preference overrides from a JSON profile. Keys absent from the file keep their current values.");
		copy(modal.ok_label, sizeof(modal.ok_label), "Import");
		modal.danger = false;
	}
	row_end();
	textfield(&advanced.search, "Search by name, key or description", ui.cw, false); row_end();
	if (strcmp(advanced.search.buf, advanced.last_search)) {
		advanced.offset = 0; copy(advanced.last_search, sizeof(advanced.last_search), advanced.search.buf);
	}
	if (toggle("Only my overrides", advanced.modified_only, true)) { advanced.modified_only = !advanced.modified_only; advanced.offset = 0; }
	row_end();
	pref_metas_ensure();
	int matches = 0;
	const struct pref_meta *sel_meta = NULL;
	for (gsize i = 0; i < pref_meta_count; i++) {
		const struct pref_meta *pm = &pref_metas[i];
		bool text_ok = !advanced.search.buf[0] ||
			strcasestr(pm->key, advanced.search.buf) || strcasestr(pm->title, advanced.search.buf) || strcasestr(pm->desc, advanced.search.buf);
		GVariant *ov = g_settings_get_user_value(wc_prefs, pm->key);
		bool is_over = ov != NULL;
		if (ov) g_variant_unref(ov);
		bool match = text_ok && (!advanced.modified_only || is_over);
		if (match && matches++ >= advanced.offset && matches <= advanced.offset + 6) {
			char det[96]; snprintf(det, sizeof(det), "%s%s", pm->key, is_over ? "  ·  overridden" : "");
			if (list_row_ex(pm->title, det, !strcmp(pm->key, advanced.selected), is_over ? C_WARN : NULL, pm->desc)) {
				copy(advanced.selected, sizeof(advanced.selected), pm->key);
				advanced.value.buf[0] = advanced.last_value[0] = 0;
			}
		}
		if (!strcmp(pm->key, advanced.selected)) sel_meta = pm;
	}
	char total[80]; snprintf(total, sizeof(total), "%d preferences · showing %d–%d", matches,
		matches ? advanced.offset + 1 : 0, matches < advanced.offset + 6 ? matches : advanced.offset + 6);
	para(total, NULL);
	if (button_ex("Previous", false, false, advanced.offset > 0)) advanced.offset = advanced.offset < 6 ? 0 : advanced.offset - 6;
	if (button_ex("Next", false, false, matches > advanced.offset + 6)) advanced.offset += 6;
	row_end();
	if (!advanced.selected[0] || !sel_meta) { para("Select a preference to edit its value or reset it.", NULL); return; }
	const char *effective = cfg_get(sel_meta->config, sel_meta->fallback);
	/* Follow external edits only while the field has no unsaved draft. */
	if (!strcmp(advanced.value.buf, advanced.last_value)) copy(advanced.value.buf, sizeof(advanced.value.buf), effective);
	copy(advanced.last_value, sizeof(advanced.last_value), effective);
	heading(sel_meta->title);
	para(sel_meta->desc, NULL);
	kv("Storage", "/org/whitecube/desktop/", NULL);
	kv("Key", advanced.selected, NULL);
	kv("Type / range", sel_meta->range_str && *sel_meta->range_str ? sel_meta->range_str : (sel_meta->is_bool ? "boolean" : "string"), NULL);
	kv("Source", pref_origin(sel_meta->config), NULL);
	kv("Current value", effective[0] ? effective : "(empty)", NULL);
	bool writable = g_settings_is_writable(wc_prefs, advanced.selected) && !any_action_running();
	if (sel_meta->is_bool) {
		if (toggle("Enabled", !strcmp(effective, "1"), writable)) cfg_set(sel_meta->config, !strcmp(effective, "1") ? "0" : "1");
	} else {
		bool submit = textfield(&advanced.value, "Value", ui.cw, false); row_end();
		if (strcmp(advanced.value.buf, effective)) ui.page_dirty = true;
		if ((button_ex("Save value", true, false, writable && strcmp(advanced.value.buf, effective)) || submit) && writable)
			cfg_set(sel_meta->config, advanced.value.buf);
	}
	GVariant *override = g_settings_get_user_value(wc_prefs, advanced.selected);
	if (button_ex("Use inherited value", false, false, writable && override != NULL)) {
		action("Reset preference", P_PREFS, 2, "reset", advanced.selected);
		copy(advanced.value.buf, sizeof(advanced.value.buf), effective);
	}
	row_end();
	if (!g_settings_is_writable(wc_prefs, advanced.selected)) para("This preference is locked by the administrator.", C_WARN);
	if (override) g_variant_unref(override);
}

static void page_sound(void) {
	heading("Output");
	status_line(T_SOUND);
	const char *vol = tv(T_SOUND, "sound", "volume");
	bool usable = *vol && strcmp(vol, "?") && strcmp(vol, "none");
	if (!st.vol_drag && usable) st.vol = atoi(vol);
	if (st.vol < 0) st.vol = 0;
	int before = st.vol;
	bool commit = slider("Volume", &st.vol, 0, 100, " %", usable);
	st.vol_drag = ui.active >= 0 && st.vol != before ? true : st.vol_drag && ui.active >= 0;
	if (commit) { char v[8]; snprintf(v, sizeof(v), "%d", st.vol); action("Volume", P_USER, 2, "volume", v); st.vol_drag = false; }
	bool muted = yes(tv(T_SOUND, "sound", "muted"));
	if (toggle("Muted", muted, usable)) action("Mute", P_USER, 1, "mute");
	row_end();
	kv("Controlled by", tv(T_SOUND, "sound", "backend"), NULL);
	heading("Sound system");
	const char *mode = cfg_get("audio", "alsa");
	bool pw = !strcmp(mode, "pipewire");
	if (list_row_ex("ALSA direct", "no sound server; one app at a time", !pw, NULL,
		"Use the kernel ALSA mixer without a sound server. This has less overhead, but mixing is limited and some applications may not produce sound.") && pw) {
		if (cfg_set("audio", "alsa")) toast("ALSA direct from next login");
	}
	if (list_row_ex("PipeWire in the session", "mixing; needed for Firefox audio", pw, NULL,
		"Run PipeWire inside the Whitecube session for mixing and broader application compatibility. It starts with Whitecube at the next login.") && !pw) {
		if (cfg_set("audio", "pipewire")) toast("PipeWire starts with whitecube from next login");
	}
	para("PipeWire runs as your user inside the whitecube session (started by whitecube-session), never as a system service. Changes take effect at next login.", NULL);
	heading("Sound cards");
	for (int i = 0; i < tables[T_SOUND].n; i++) {
		struct row *r = &tables[T_SOUND].rows[i];
		if (!strcmp(r->f[0], "card")) { char k[32]; snprintf(k, sizeof(k), "Card %s (%s)", r->f[1], r->f[2]); kv(k, r->f[3], NULL); }
	}
}

static void page_power(void) {
	heading("Battery");
	status_line(T_POWER);
	int nbatteries = 0;
	for (int i = 0; i < tables[T_POWER].n; i++)
		if (!strcmp(tables[T_POWER].rows[i].f[0], "battery")) nbatteries++;
	for (int i = 0; i < tables[T_POWER].n; i++) {
		struct row *r = &tables[T_POWER].rows[i];
		if (!strcmp(r->f[0], "battery")) {
			int pct = atoi(r->f[2]);
			if (pct < 0) pct = 0;
			if (pct > 100) pct = 100;
			flow_newline();
			double w = fmin(ui.cw, 520 * S), h = 30 * S;
			frame_rect(ui.cx, ui.cy, w, h, C_INK, 1.5);
			rect(ui.cx + 4, ui.cy + 4, (w - 8) * pct / 100.0, h - 8, pct < 15 ? C_BAD : C_INK);
			char t[96];
			if (nbatteries > 1 && r->f[1][0]) snprintf(t, sizeof(t), "%s: %d%%  %s", r->f[1], pct, r->f[3]);
			else snprintf(t, sizeof(t), "%d%%  %s", pct, r->f[3]);
			text(ui.cx + w + 14 * S, ui.cy + (h - F() * 1.25) / 2, t, F(), true, C_INK, 0);
			ui.cy += h + 10 * S;
			if (atof(r->f[5]) > 0) {
				char hl[64]; snprintf(hl, sizeof(hl), "%.0f%% of design capacity", 100 * atof(r->f[4]) / atof(r->f[5]));
				kv("Battery health", hl, NULL);
			}
		} else if (!strcmp(r->f[0], "ac")) kv("Charger", !strcmp(r->f[2], "online") ? "plugged in" : "unplugged", NULL);
	}
	heading("Screen");
	const char *b = "";
	for (int i = 0; i < tables[T_POWER].n; i++) {
		if (!strcmp(tables[T_POWER].rows[i].f[0], "backlight")) {
			b = tables[T_POWER].rows[i].f[2];
			break;
		}
	}
	if (!st.bright_drag && *b) st.bright = atoi(b);
	if (st.bright < 1) st.bright = 1;
	int before = st.bright;
	bool commit = slider("Brightness", &st.bright, 1, 100, " %", *b != 0);
	st.bright_drag = ui.active >= 0 && st.bright != before ? true : st.bright_drag && ui.active >= 0;
	if (commit) { char v[8]; snprintf(v, sizeof(v), "%d", st.bright); action("Brightness", P_FREE, 2, "brightness", v); st.bright_drag = false; }
	if (!*b && tables[T_POWER].loaded) para("No adjustable backlight found.", NULL);
	heading("Performance");
	bool gpu_save = !strcmp(cfg_boolean("gpu_power_save", "1"), "1");
	if (toggle_ex("GPU power saving (next login)", gpu_save, !any_action_running(),
		"At login, leave a disconnected NVIDIA GPU closed on hybrid graphics systems so it can power down. This can reduce idle power use, but a display connected later may require another login. Explicit WLR_DRM_DEVICES or WLR_BACKENDS settings override it.") )
		cfg_set("gpu_power_save", gpu_save ? "0" : "1");
	row_end();

	heading("Session");
	if (button("Lock screen")) spawn_detached("swaylock -f -c ffffff");
	if (button("Suspend")) action("Suspend", P_SUSPEND, 0);
	if (button("Restart…")) { struct pending p = make_pending("Restart", P_FREE, 2, "power-action", "reboot"); confirm("Restart", "Restart the computer now? Open windows will close.", "Restart", true, &p); }
	if (button_ex("Power off…", false, true, true)) { struct pending p = make_pending("Power off", P_FREE, 2, "power-action", "poweroff"); confirm("Power off", "Power off now? Disks are synced and unmounted cleanly first.", "Power off", true, &p); }
	row_end();
	para("Power off and restart go through systemd, so the encrypted disks are unmounted cleanly (no journal recovery at next boot).", NULL);
}

// ------------------------------------------------------------------ privacy

static const char *privacy_sections[] = {"Overview", "Desktop", "Activity", "Devices", "Browser"};
static const char *privacy_section_keys[] = {"overview", "desktop", "activity", "devices", "browser"};
static const char *privacy_detail(const char *kind, const char *key) {
	for (int i = 0; i < tables[T_PRIVACY].n; i++) {
		struct row *r = &tables[T_PRIVACY].rows[i];
		if (!strcmp(r->f[0], kind) && !strcmp(r->f[1], key)) return r->f[3];
	}
	return "";
}
// Explicit choices preserve the distinction between Off and unmanaged/unavailable.
static int privacy_choice(const char *label, const char *detail, const char *value, bool enabled) {
	flow_newline();
	bool known = !strcmp(value, "0") || !strcmp(value, "1");
	double available = ui.cw - 144 * S;
	bool compact = available < 260 * S;
	double title_h = text_ex(ui.cx, ui.cy + 7 * S, label, F(), true, false, C_INK,
		compact ? ui.cw : available, true, NULL);
	if (compact) ui.cy += title_h + 14 * S;
	ui.in_row = true; ui.row_x = compact ? ui.cx : ui.cx + ui.cw - 134 * S;
	ui.row_h = fmax(RH(), compact ? 0 : title_h + 7 * S);
	int selected = -1;
	if (button_ex("On", known && !strcmp(value, "1"), false, enabled)) selected = 1;
	if (button_ex("Off", known && !strcmp(value, "0"), false, enabled)) selected = 0;
	row_end();
	if (!known) {
		char state[160]; snprintf(state, sizeof(state), "Status: %s", *value ? value : "checking…");
		para(state, enabled ? C_MUTED : C_WARN);
	}
	para(detail, NULL);
	rect(ui.cx, ui.cy, ui.cw, 0.5, C_LINE); ui.cy += 10 * S;
	return selected;
}
static void privacy_native(const char *key, const char *label, const char *detail, const char *fallback) {
	int choice = privacy_choice(label, detail, cfg_boolean(key, fallback), !any_action_running());
	if (choice >= 0 && cfg_set(key, choice ? "1" : "0")) toast("Saving %s…", label);
}
static void privacy_external(const char *key, const char *label, const char *detail) {
	const char *state = tv(T_PRIVACY, "setting", key);
	bool ready = tables[T_PRIVACY].loaded && !tables[T_PRIVACY].loading && !tables[T_PRIVACY].err[0] &&
		*state && strcmp(state, "unsupported") && strcmp(state, "error") && !any_action_running();
	int choice = privacy_choice(label, detail, state, ready);
	if (!ready && *privacy_detail("setting", key)) para(privacy_detail("setting", key), C_MUTED);
	if (choice >= 0) action(label, P_PRIVACY, 3, "set", key, choice ? "1" : "0");
}
static void privacy_clear(const char *key, const char *label, const char *description) {
	bool ready = tables[T_PRIVACY].loaded && !tables[T_PRIVACY].loading && !tables[T_PRIVACY].err[0] &&
		!strcmp(tv(T_PRIVACY, "action", key), "available") && !any_action_running();
	if (button_ex(label, false, true, ready)) {
		struct pending p = make_pending(label, P_PRIVACY, 2, "clear", key);
		confirm(label, description, "Clear", true, &p);
	}
	row_end();
	para(privacy_detail("action", key), NULL);
}
static void page_privacy(void) {
	para("Choose what your desktop shows, remembers and shares.", NULL);
	subtabs(privacy_sections, 5, &ui.privacy_section, PG_PRIVACY);
	status_line(T_PRIVACY);
	switch (ui.privacy_section) {
	case 0:
		heading("Your privacy controls");
		para("15 preferences across your desktop, saved activity, microphone and Firefox. Changes are saved per user; clearing data always asks first.", NULL);
		if (list_row("Desktop visibility & locking", "7 controls", false, NULL)) { ui.privacy_section = 1; request_redraw(); }
		if (list_row("Activity & cleanup", "Recent files and caches", false, NULL)) { ui.privacy_section = 2; request_redraw(); }
		if (list_row("Microphone", "Capture mute", false, NULL)) { ui.privacy_section = 3; request_redraw(); }
		if (list_row("Firefox", "6 controls", false, NULL)) { ui.privacy_section = 4; request_redraw(); }
		heading("Current session");
		kv("Lock screen support", g.session_lock_available ? "Available in this session" : g.display ? "Restart Whitecube to enable the new lock support" : "Checked when opened on your desktop", g.session_lock_available ? C_GOOD : C_MUTED);
		kv("Title visibility", !strcmp(cfg_boolean("privacy_hide_titles", "0"), "1") ? "Application names only" : "Window titles visible", NULL);
		kv("Saved layouts", !strcmp(cfg_boolean("privacy_remember_layout", "1"), "1") ? "Remembered" : "Disabled", NULL);
		kv("Network names", !strcmp(cfg_boolean("privacy_hide_network", "0"), "1") ? "Hidden in the top bar" : "Visible", NULL);
		para("Desktop controls require the updated Whitecube session. Once running, changes are picked up automatically. Browser preferences take effect after Firefox restarts.", NULL);
		if (button("Refresh status")) refresh_page(true);
		if (button_ex("Lock now", false, false, g.session_lock_available)) spawn_detached("swaylock -f -c 090c12");
		row_end();
		break;
	case 1: {
		if (g.display && !g.session_lock_available) para("Log out and back in to activate the new compositor privacy controls. Your choices are saved now.", C_WARN);
		heading("Visible information");
		privacy_native("privacy_hide_titles", "Hide window titles", "Show application names in the tab bar instead of document, conversation and page titles.", "0");
		privacy_native("privacy_hide_network", "Hide network names", "Conceal connected and saved Wi-Fi names in the top bar and quick settings. Network settings still show names so you can manage connections.", "0");
		heading("Remembering your workspace");
		privacy_native("privacy_remember_layout", "Remember window layouts", "Save and restore window positions and workspace placement. Turning this off removes Whitecube's saved native layout.", "1");
		privacy_native("privacy_save_titles", "Save titles in layouts", "Include window titles when matching saved windows. Turning this off removes titles from stored layout records.", "1");
		heading("Clipboard & locking");
		privacy_native("privacy_clipboard", "Allow clipboard sharing", "Allow applications to provide the Wayland clipboard. Turning this off clears it and rejects new selections; apps can still copy within their own windows.", "1");
		privacy_native("privacy_clear_clipboard_on_lock", "Clear clipboard when locking", "Drop the compositor's clipboard selection when the screen locks. Applications may retain their own copies.", "1");
		para("Automatic screen lock after no keyboard or pointer activity:", C_INK);
		const int minutes[] = {0, 1, 5, 10, 15, 30};
		int current = atoi(cfg_get("privacy_lock_minutes", "0"));
		for (unsigned i = 0; i < sizeof(minutes) / sizeof(minutes[0]); i++) {
			char name[24], value[16];
			if (minutes[i]) snprintf(name, sizeof(name), "%d min", minutes[i]); else copy(name, sizeof(name), "Never");
			if (button_ex(name, current == minutes[i], false, true)) {
				snprintf(value, sizeof(value), "%d", minutes[i]);
				if (cfg_set("privacy_lock_minutes", value)) toast("Saving automatic lock: %s…", name);
			}
		}
		row_end();
		para("Automatic lock needs the updated compositor and swaylock. Locking protects this graphical session; console logins have their own access rules.", NULL);
		break;
	}
	case 2:
		heading("Recent activity");
		privacy_external("remember_recent", "Remember recent files", "Allow GTK 3 and GTK 4 applications to record recently opened files. Restart those applications after changing this. Existing history is kept until you clear it.");
		heading("Clear local data");
		para("These actions remove only the selected local records. They do not delete your documents or browser history.", NULL);
		privacy_clear("recent", "Clear recent file history…", "Remove this account's recently-used file list? Your documents are kept. Open apps may create new records.");
		privacy_clear("thumbnails", "Clear thumbnail cache…", "Remove cached image thumbnails? Original files are kept and previews may be generated again.");
		privacy_clear("clipboard", "Clear clipboard…", "Clear the current Wayland clipboard? Applications may keep their own copies of previously copied data.");
		break;
	case 3:
		heading("Microphone");
		privacy_external("microphone_muted", "Mute microphone capture", "Mute the default PipeWire microphone or the detected ALSA capture controls. This is an audio mute, not a per-application permission or hardware disconnect.");
		para(privacy_detail("setting", "microphone_muted"), NULL);
		para("The current capture state is checked while this page is open. Other applications can change audio controls. Separate devices may have their own mute switches.", NULL);
		break;
	case 4:
		heading("Firefox preferences");
		para(privacy_detail("scope", "firefox"), NULL);
		para("Applied to your detected default Firefox profile(s). Restart Firefox after changes. Unmanaged means Whitecube has not configured that preference; it is not a measurement of the browser's live state.", NULL);
		privacy_external("firefox_telemetry", "Send Firefox telemetry", "Allow Firefox telemetry and health-report uploads. Turn off to write explicit preferences disabling the supported reporting features.");
		privacy_external("firefox_https_only", "HTTPS-only browsing", "Require secure connections in normal and private windows. Firefox can ask before making an exception for an HTTP site.");
		privacy_external("firefox_tracking_strict", "Strict tracking protection", "Use Firefox's strict tracking-protection preset. Some websites may need an exception in Firefox.");
		privacy_external("firefox_suggestions", "Online search suggestions", "Send typed search text for suggestions from your search provider. Turn off to disable search suggestions in the search and address bars.");
		privacy_external("firefox_prefetch", "Speculative connections", "Allow Firefox to predictively fetch pages, DNS records and connections before you follow links.");
		privacy_external("firefox_session_restore", "Restore browser session", "Reopen the previous browser session at startup. Turning this off selects the home page and disables automatic recovery after a crash; it does not erase session files.");
		break;
	}
}

static void page_firewall(void) {
	heading("Firewall (ufw)");
	status_line(T_FW);
	const char *s = tv(T_FW, "fw", "status");
	bool active = !strcmp(s, "active");
	kv_badge("Status", *s ? (active ? "ACTIVE" : "INACTIVE") : "CHECKING", active ? C_GOOD : C_BAD);
	kv("Defaults", tv(T_FW, "fw", "default"), NULL);
	if (tables[T_FW].loaded && !tables[T_FW].needs_root && !active && button_ex("Turn firewall on", true, false, true))
		action("Firewall on", P_PASS, 2, "firewall-set", "enable");
	if (active && button_ex("Turn firewall off…", false, true, true)) {
		struct pending p = make_pending("Firewall off", P_PASS, 2, "firewall-set", "disable");
		confirm("Turn the firewall off", "Incoming connections will no longer be filtered.", "Turn off", true, &p);
	}
	if (button("Deny incoming by default")) action("Deny incoming", P_PASS, 2, "firewall-set", "deny-incoming");
	if (button("Allow incoming by default")) {
		struct pending p = make_pending("Allow incoming", P_PASS, 2, "firewall-set", "allow-incoming");
		confirm("Allow incoming", "Every listening service becomes reachable from the network.", "Allow", true, &p);
	}
	row_end();

	heading("Add firewall rule");
	const char *acts[3] = {"allow", "deny", "limit"};
	const char *protos[3] = {"tcp", "udp", "any"};
	for (int i = 0; i < 3; i++)
		if (button_ex(acts[i], st.fw_action == i, i == 1, true)) st.fw_action = i;
	if (ui.in_row) ui.row_x += 16 * S;
	for (int i = 0; i < 3; i++)
		if (button_ex(protos[i], st.fw_proto == i, false, true)) st.fw_proto = i;
	row_end();
	bool add_rule = textfield(&st.fw_port, "Port or range (e.g. 22 or 8000:8010)", 250 * S, false);
	add_rule |= textfield(&st.fw_source, "Source IP/CIDR (optional)", 230 * S, false);
	if (button_ex("Add rule", true, false, st.fw_port.buf[0] != 0) || (add_rule && st.fw_port.buf[0])) {
		action("Add firewall rule", P_PASS, 5, "firewall-rule", acts[st.fw_action], st.fw_port.buf, protos[st.fw_proto], st.fw_source.buf);
		field_set(&st.fw_port, ""); field_set(&st.fw_source, "");
	}
	row_end();

	heading("Rules");
	int num_count = 0;
	for (int i = 0; i < tables[T_FW].n; i++) {
		struct row *r = &tables[T_FW].rows[i];
		if (strcmp(r->f[0], "ufw_num")) continue;
		num_count++;
		flow_newline();
		rect(ui.cx, ui.cy - 2 * S, ui.cw, 0.5, C_LINE);
		char line[256]; snprintf(line, sizeof(line), "[%s]  %s", r->f[1], r->f[2]);
		text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, line, F(), false, C_INK, ui.cw - 110 * S);
		ui.in_row = true; ui.row_x = ui.cx + ui.cw - 96 * S; ui.row_h = RH();
		if (button_ex("Delete", false, true, true)) {
			char msg[256]; snprintf(msg, sizeof(msg), "Delete UFW rule #%s (%s)?", r->f[1], r->f[2]);
			struct pending p = make_pending("Delete firewall rule", P_PASS, 5, "firewall-rule", "delete", r->f[1], "any", "");
			confirm("Delete firewall rule", msg, "Delete", true, &p);
		}
		row_end();
	}
	if (!num_count) {
		int n = 0;
		for (int i = 0; i < tables[T_FW].n; i++) if (!strcmp(tables[T_FW].rows[i].f[0], "rule")) { para(tables[T_FW].rows[i].f[1], C_INK); n++; }
		if (!n && tables[T_FW].loaded && !tables[T_FW].needs_root) para("No rules. With incoming denied, nothing can connect in.", NULL);
	}

	heading("IP network lockdown (whitecube-net-switch)");
	const char *ld_state = "unavailable", *ld_persist = "no", *ld_detail = "";
	for (int i = 0; i < tables[T_FW].n; i++) {
		struct row *r = &tables[T_FW].rows[i];
		if (!strcmp(r->f[0], "lockdown")) { ld_state = r->f[1]; ld_persist = r->f[2]; ld_detail = r->f[4]; break; }
	}
	bool locked = !strcmp(ld_state, "locked");
	bool ld_avail = !strcmp(ld_state, "locked") || !strcmp(ld_state, "open");
	kv_badge("Lockdown state", locked ? "IP BLOCKED" : !strcmp(ld_state, "open") ? "OPEN (NORMAL)" : ld_state,
		locked ? C_BAD : !strcmp(ld_state, "open") ? C_GOOD : C_MUTED);
	kv("Boot persistence", yes(ld_persist) ? "Armed for next boot" : "Off", yes(ld_persist) ? C_WARN : NULL);
	if (*ld_detail) para(ld_detail, NULL);
	if (ld_avail) {
		if (toggle_ex("Persist lockdown across reboots", st.lockdown_persist, !locked,
			"Write /var/lib/whitecube/net-lockdown.json so whitecube-net-lockdown.service restores the IP block before networking starts at boot."))
			st.lockdown_persist = !st.lockdown_persist;
		if (toggle_ex("Allow loopback (localhost)", st.lockdown_loopback, !locked,
			"Keep 127.0.0.1 and ::1 allowed so local IPC and desktop services continue working during lockdown."))
			st.lockdown_loopback = !st.lockdown_loopback;
		row_end();
		if (!locked) {
			if (button_ex("Block all IP traffic…", false, true, true)) {
				struct pending p = make_pending("Enable IP lockdown", P_PASS, 4, "net-lockdown", "off",
					st.lockdown_persist ? "1" : "0", st.lockdown_loopback ? "1" : "0");
				confirm("Enable IP network lockdown",
					"Drop all IPv4/IPv6 input, output, and forwarding immediately via nftables? UFW rules and Wi-Fi credentials remain untouched.",
					"Block IP traffic", true, &p);
			}
		} else {
			if (button_ex("Restore IP traffic (net-on)", true, false, true))
				action("Disable IP lockdown", P_PASS, 4, "net-lockdown", "on", "0", "1");
		}
		row_end();
	}
}

static void page_services(void) {
	heading("System services");
	para("Manage system units and inspect live journald logs. Protected services keep the desktop running and are read-only.", NULL);
	status_line(T_SERVICES);
	textfield(&st.svc_filter, "Filter services by name or description", fmin(ui.cw, 420 * S), false);
	row_end();
	for (int i = 0; i < tables[T_SERVICES].n; i++) {
		struct row *r = &tables[T_SERVICES].rows[i];
		if (strcmp(r->f[0], "service")) continue;
		if (st.svc_filter.buf[0] && !strcasestr(r->f[1], st.svc_filter.buf) && !strcasestr(r->f[2], st.svc_filter.buf))
			continue;
		bool enabled = !strcmp(r->f[3], "enabled"), running = !strcmp(r->f[4], "active"), prot = !strcmp(r->f[5], "protected");
		bool masked = !strncmp(r->f[3], "masked", 6);
		bool failed = !strcmp(r->f[4], "failed");
		flow_newline();
		rect(ui.cx, ui.cy - 4 * S, ui.cw, 1, C_LINE);
		ui.cy += 4 * S;
		text(ui.cx, ui.cy, r->f[2], F(), true, C_INK, ui.cw * .38);
		text(ui.cx, ui.cy + 20 * S, r->f[1], 12 * S, false, C_MUTED, ui.cw * .38);
		char btxt[64]; snprintf(btxt, sizeof(btxt), "%s · %s", r->f[3], *r->f[4] ? r->f[4] : "unknown");
		badge(ui.cx + ui.cw * .39, ui.cy + 7 * S, btxt, failed ? C_BAD : running ? C_GOOD : C_MUTED);
		double save_cx = ui.cx, save_cw = ui.cw;
		ui.cx = save_cx + ui.cw * .60; ui.cw = save_cw * .40;
		ui.in_row = true; ui.row_x = ui.cx; ui.row_h = 0;
		if (prot) {
			badge(ui.cx, ui.cy + 7 * S, "PROTECTED", C_MUTED);
			ui.row_x += 98 * S;
		} else if (masked) {
			if (button("Unmask")) action("Unmask service", P_PASS, 3, "service", "unmask", r->f[1]);
		} else {
			if (button(running ? "Stop" : "Start")) action(running ? "Stop service" : "Start service", P_PASS, 3, "service", running ? "stop" : "start", r->f[1]);
			if (running && button("Restart")) action("Restart service", P_PASS, 3, "service", "restart", r->f[1]);
			if (button(enabled ? "Disable" : "Enable")) action(enabled ? "Disable service" : "Enable service", P_PASS, 3, "service", enabled ? "disable" : "enable", r->f[1]);
		}
		bool sel_log = !strcmp(st.svc_log_unit, r->f[1]);
		if (button_ex("Logs", sel_log, false, true)) {
			if (sel_log) { st.svc_log_unit[0] = 0; }
			else {
				copy(st.svc_log_unit, sizeof(st.svc_log_unit), r->f[1]);
				tables[T_SVCLOG].loaded = false;
				load(T_SVCLOG, P_PASS, 2, "service-log", st.svc_log_unit);
			}
		}
		ui.row_h = fmax(ui.row_h, 40 * S);
		row_end();
		ui.cx = save_cx; ui.cw = save_cw;
	}
	if (st.svc_log_unit[0]) {
		char hdr[160]; snprintf(hdr, sizeof(hdr), "Service details & logs — %s", st.svc_log_unit);
		heading(hdr);
		status_line(T_SVCLOG);
		for (int i = 0; i < tables[T_SVCLOG].n; i++) {
			struct row *r = &tables[T_SVCLOG].rows[i];
			if (!strcmp(r->f[0], "svcdetail")) kv(r->f[2], r->f[3], NULL);
		}
		int nlogs = 0;
		for (int i = 0; i < tables[T_SVCLOG].n; i++) {
			struct row *r = &tables[T_SVCLOG].rows[i];
			if (strcmp(r->f[0], "svclog")) continue;
			nlogs++;
			flow_newline();
			ui.cy += text_ex(ui.cx + 4 * S, ui.cy, r->f[2], 11.5 * S, false, true, C_INK, ui.cw - 8 * S, true, NULL) + 3 * S;
		}
		if (!nlogs && tables[T_SVCLOG].loaded && !tables[T_SVCLOG].err[0]) para("No recent journal entries for this unit.", NULL);
		if (button("Close logs")) st.svc_log_unit[0] = 0;
		row_end();
	}
}

static void page_users(void) {
	heading("Administrator & root access");
	status_line(T_ROOT);
	const char *rstate = "Checking…";
	const double *rcol = C_MUTED;
	switch (rs.state) {
	case ROOT_DIRECT:      rstate = "ACTIVE (RUNNING AS ROOT)"; rcol = C_GOOD; break;
	case ROOT_NOPASSWD:    rstate = "READY (PASSWORDLESS SUDO)"; rcol = C_GOOD; break;
	case ROOT_UNLOCKED:    rstate = "UNLOCKED (SESSION ACTIVE)"; rcol = C_GOOD; break;
	case ROOT_UNLOCKING:   rstate = "AUTHENTICATING…"; rcol = C_WARN; break;
	case ROOT_LOCKED:      rstate = "LOCKED (PASSWORD REQUIRED)"; rcol = C_WARN; break;
	case ROOT_UNAVAILABLE: rstate = "UNAVAILABLE"; rcol = C_BAD; break;
	default: break;
	}
	kv_badge("Root session", rstate, rcol);
	const char *hstate = tv(T_ROOT, "root", "helper_state");
	kv("Root helper", !strcmp(hstate, "ok") ? "/usr/libexec/whitecube/cube-settings-helper (root-owned, verified)"
		: !strcmp(hstate, "insecure") ? "INSECURE PERMISSIONS on helper" : *hstate ? hstate : "checking…",
		!strcmp(hstate, "ok") ? C_GOOD : C_BAD);
	if (rs.stale_helper)
		para("The installed /usr/libexec/whitecube/cube-settings-helper is older than this build. Reinstall whitecube-desktop (or install the updated helper) to use all low-level root actions.", C_WARN);
	const char *ag = tv(T_ROOT, "root", "admin_groups");
	kv("Admin groups", *ag ? ag : yes(tv(T_ROOT, "root", "in_sudo_group")) ? "root" : "none (not in sudo/wheel)",
		yes(tv(T_ROOT, "root", "in_sudo_group")) ? C_GOOD : C_BAD);
	const char *sstate = rs.sudoers_state[0] ? rs.sudoers_state : tv(T_ROOT, "root", "sudoers_state");
	const char *sdesc = !strcmp(sstate, "hardened") ? "Hardened rule installed (pinned CUBE_FREE)"
		: !strcmp(sstate, "legacy") ? "Legacy rule installed (broad wildcards — upgrade recommended)"
		: !strcmp(sstate, "absent") ? "Not installed (password prompt or global sudo used)"
		: !strcmp(sstate, "restricted") ? "Restricted (unlock root to inspect)"
		: *sstate ? sstate : "checking…";
	kv("Sudoers policy", sdesc, !strcmp(sstate, "hardened") ? C_GOOD : !strcmp(sstate, "legacy") ? C_WARN : NULL);
	if (rs.state == ROOT_LOCKED || rs.state == ROOT_UNKNOWN) {
		if (button_ex("Unlock root access…", true, false, true)) open_password_modal(NULL, NULL);
	} else if (rs.state == ROOT_UNLOCKED) {
		if (button_ex("Lock root session now", false, false, true)) root_session_lock("Administrator access locked");
	}
	if (yes(tv(T_ROOT, "root", "visudo_ok")) && strcmp(sstate, "hardened") != 0 && rs.state != ROOT_UNAVAILABLE) {
		if (button_ex_tip("Install hardened sudoers rule…", !strcmp(sstate, "legacy"), false, true,
			"Validates with visudo -c, backs up any existing rule to /var/backups/whitecube, and atomically installs /etc/sudoers.d/whitecube-settings (0440).")) {
			struct pending p = make_pending("Install hardened sudoers", P_PASS, 1, "sudoers-install");
			confirm("Install hardened sudoers rule",
				"Validate with visudo and install /etc/sudoers.d/whitecube-settings (mode 0440)? Existing rules are backed up to /var/backups/whitecube.",
				"Install", false, &p);
		}
	}
	if (button("Re-check root access")) load(T_ROOT, P_USER, 1, "root-status");
	row_end();

	heading("Accounts");
	status_line(T_USERS);
	const char *groups = "";
	for (int i = 0; i < tables[T_USERS].n; i++) if (!strcmp(tables[T_USERS].rows[i].f[0], "groups")) groups = tables[T_USERS].rows[i].f[1];
	const char *me = getenv("USER") ? getenv("USER") : "";
	if (!st.selected_user[0]) copy(st.selected_user, sizeof(st.selected_user), me);
	for (int i = 0; i < tables[T_USERS].n; i++) {
		struct row *r = &tables[T_USERS].rows[i];
		if (strcmp(r->f[0], "user")) continue;
		char title[160]; snprintf(title, sizeof(title), "%s%s", r->f[1], !strcmp(r->f[1], me) ? "  (you)" : "");
		char detail[96]; snprintf(detail, sizeof(detail), "uid %s · %s", r->f[2], r->f[4]);
		if (list_row(title, detail, !strcmp(st.selected_user, r->f[1]), NULL)) copy(st.selected_user, sizeof(st.selected_user), r->f[1]);
		if (strcmp(st.selected_user, r->f[1]) || atoi(r->f[2]) < 1000) continue;
		spacer(6);
		para("Group membership (takes effect at next login):", NULL);
		char gl[256]; copy(gl, sizeof(gl), groups);
		for (char *save = NULL, *gname = strtok_r(gl, " ", &save); gname; gname = strtok_r(NULL, " ", &save)) {
			char mine[512]; snprintf(mine, sizeof(mine), " %s ", r->f[5]);
			char needle[64]; snprintf(needle, sizeof(needle), " %s ", gname);
			bool member = strstr(mine, needle) != NULL;
			if (toggle(gname, member, true)) {
				if (!strcmp(gname, "sudo")) {
					char msg[256];
					snprintf(msg, sizeof(msg), member
						? "Remove administrator (sudo) privileges from %s?"
						: "Grant full administrator (sudo) privileges to %s? They will be able to run commands as root.", r->f[1]);
					struct pending p = make_pending(member ? "Remove sudo group" : "Grant sudo group",
						P_PASS, 4, "group", member ? "remove" : "add", r->f[1], gname);
					confirm(member ? "Remove sudo access" : "Grant sudo access", msg, member ? "Remove" : "Grant sudo", true, &p);
				} else {
					action(member ? "Leave group" : "Join group", P_PASS, 4, "group", member ? "remove" : "add", r->f[1], gname);
				}
			}
		}
		row_end();
		spacer(6);
	}
	heading("Password");
	if (button("Change my password…")) spawn_detached("/usr/bin/whitecube-terminal -T 'Change password' sh -c 'passwd; printf \"\\nPress Enter to close\"; read -r _'");
	row_end();
}

// --------------------------------------------------- Kernel & Hardware page

static void page_kernel(void) {
	static const char *const tabs[] = {"Sysctl", "CPU & Hardware", "Modules", "Swap & Boot"};
	subtabs(tabs, 4, &ui.kernel_section, PG_KERNEL);
	status_line(T_KERNEL);
	if (!root_has_full_access() && rs.state != ROOT_UNKNOWN)
		para("Read-only view (unlock administrator access to apply live kernel changes and persist to /etc).", C_WARN);

	switch (ui.kernel_section) {
	case 0: { // Sysctl
		heading("Quick tuning presets");
		para("Applies validated kernel parameters live via sysctl -w and persists atomically to /etc/sysctl.d/99-whitecube.conf.", NULL);
		if (button_ex_tip("Balanced", false, false, true, "Desktop defaults: swappiness=60, fq_codel, syncookies=1, inotify=524288."))
			action("Apply Balanced sysctl", P_PASS, 2, "sysctl-preset", "balanced");
		if (button_ex_tip("Low-latency", false, false, true, "Responsive desktop: swappiness=10, vfs_cache_pressure=50, dirty_ratio=10, fq."))
			action("Apply Low-latency sysctl", P_PASS, 2, "sysctl-preset", "lowlatency");
		if (button_ex_tip("Hardened", false, false, true, "Security posture: kptr_restrict=2, dmesg_restrict=1, unprivileged_bpf=1, sysrq=0, ip_forward=0."))
			action("Apply Hardened sysctl", P_PASS, 2, "sysctl-preset", "hardened");
		row_end();

		heading("Kernel parameters");
		textfield(&st.sysctl_filter, "Filter sysctl keys (e.g. vm, tcp, inotify, kptr)", fmin(ui.cw, 460 * S), false);
		row_end();
		const char *sel_live = "", *sel_pers = "", *sel_desc = "";
		for (int i = 0; i < tables[T_KERNEL].n; i++) {
			struct row *r = &tables[T_KERNEL].rows[i];
			if (strcmp(r->f[0], "sysctl")) continue;
			if (st.sysctl_filter.buf[0] && !strcasestr(r->f[1], st.sysctl_filter.buf) && !strcasestr(r->f[5], st.sysctl_filter.buf))
				continue;
			bool sel = !strcmp(st.sysctl_selected, r->f[1]);
			bool unavail = !strcmp(r->f[2], "unavailable");
			char det[128];
			snprintf(det, sizeof(det), "%s%s", r->f[2], r->f[3][0] ? "  ·  persisted" : "");
			if (list_row_ex(r->f[1], det, sel, unavail ? C_MUTED : r->f[3][0] ? C_WARN : C_GOOD, r->f[5])) {
				copy(st.sysctl_selected, sizeof(st.sysctl_selected), r->f[1]);
				field_set(&st.sysctl_val, unavail ? "" : r->f[2]);
				copy(st.sysctl_loaded_val, sizeof(st.sysctl_loaded_val), r->f[2]);
			}
			if (sel) { sel_live = r->f[2]; sel_pers = r->f[3]; sel_desc = r->f[5]; }
		}
		if (st.sysctl_selected[0]) {
			if (!strcmp(st.sysctl_val.buf, st.sysctl_loaded_val) && strcmp(sel_live, "unavailable")) {
				field_set(&st.sysctl_val, sel_live);
				copy(st.sysctl_loaded_val, sizeof(st.sysctl_loaded_val), sel_live);
			}
			heading(st.sysctl_selected);
			if (*sel_desc) para(sel_desc, NULL);
			kv("Live kernel value", sel_live, !strcmp(sel_live, "unavailable") ? C_MUTED : C_GOOD);
			kv("Persisted (99-whitecube.conf)", *sel_pers ? sel_pers : "(none — kernel/system default)", NULL);
			if (!strcmp(st.sysctl_selected, "net.ipv4.tcp_congestion_control")) {
				for (int i = 0; i < tables[T_KERNEL].n; i++)
					if (!strcmp(tables[T_KERNEL].rows[i].f[0], "cc_avail") && tables[T_KERNEL].rows[i].f[1][0]) {
						kv("Available algorithms", tables[T_KERNEL].rows[i].f[1], NULL);
						break;
					}
			}
			bool can_edit = strcmp(sel_live, "unavailable") != 0;
			bool sub = textfield(&st.sysctl_val, "Value", 240 * S, false);
			if (can_edit && strcmp(st.sysctl_val.buf, sel_live)) ui.page_dirty = true;
			if ((button_ex("Apply & persist", true, false, can_edit && st.sysctl_val.buf[0]) || (sub && can_edit && st.sysctl_val.buf[0])))
				action("Set sysctl", P_PASS, 3, "sysctl-set", st.sysctl_selected, st.sysctl_val.buf);
			if (button_ex("Remove Whitecube override", false, false, sel_pers[0] != 0))
				action("Reset sysctl", P_PASS, 2, "sysctl-reset", st.sysctl_selected);
			row_end();
		}

		heading("Custom sysctl key");
		para("Apply and persist any supported vm.*, net.*, kernel.*, or fs.* sysctl exposed in /proc/sys.", NULL);
		bool csub = textfield(&st.sysctl_custom_key, "Key (e.g. vm.min_free_kbytes)", 280 * S, false);
		csub |= textfield(&st.sysctl_custom_val, "Value", 180 * S, false);
		if (button_ex("Set custom", false, false, st.sysctl_custom_key.buf[0] && st.sysctl_custom_val.buf[0]) ||
		    (csub && st.sysctl_custom_key.buf[0] && st.sysctl_custom_val.buf[0])) {
			action("Set custom sysctl", P_PASS, 3, "sysctl-set", st.sysctl_custom_key.buf, st.sysctl_custom_val.buf);
			field_set(&st.sysctl_custom_key, ""); field_set(&st.sysctl_custom_val, "");
		}
		row_end();
		break;
	}
	case 1: { // CPU & Hardware
		heading("CPU frequency & power");
		const char *gov = tv(T_KERNEL, "cpu", "governor"), *govs = tv(T_KERNEL, "cpu", "governors");
		const char *epp = tv(T_KERNEL, "cpu", "epp"), *epps = tv(T_KERNEL, "cpu", "epps");
		const char *turbo = tv(T_KERNEL, "cpu", "turbo"), *smt = tv(T_KERNEL, "cpu", "smt");
		const char *khz = tv(T_KERNEL, "cpu", "cur_khz");
		kv("Scaling governor", gov, strcmp(gov, "unavailable") ? C_GOOD : C_MUTED);
		if (*khz) { char fbuf[64]; snprintf(fbuf, sizeof(fbuf), "%.0f MHz", atof(khz) / 1000.0); kv("Current clock (cpu0)", fbuf, NULL); }
		if (*govs) {
			char gbuf[256]; copy(gbuf, sizeof(gbuf), govs);
			for (char *sv = NULL, *tok = strtok_r(gbuf, " ", &sv); tok; tok = strtok_r(NULL, " ", &sv))
				if (button_ex(tok, !strcmp(tok, gov), false, true)) action("Set CPU governor", P_PASS, 3, "cpu-set", "governor", tok);
			row_end();
		}
		kv("Energy preference (EPP)", epp, strcmp(epp, "unavailable") ? NULL : C_MUTED);
		if (*epps) {
			char ebuf[256]; copy(ebuf, sizeof(ebuf), epps);
			for (char *sv = NULL, *tok = strtok_r(ebuf, " ", &sv); tok; tok = strtok_r(NULL, " ", &sv))
				if (button_ex(tok, !strcmp(tok, epp), false, true)) action("Set CPU EPP", P_PASS, 3, "cpu-set", "epp", tok);
			row_end();
		}
		kv("Turbo boost", turbo, !strcmp(turbo, "on") ? C_GOOD : C_MUTED);
		if (!strcmp(turbo, "on") || !strcmp(turbo, "off")) {
			if (toggle("Enable CPU turbo boost", !strcmp(turbo, "on"), true))
				action("Toggle turbo", P_PASS, 3, "cpu-set", "turbo", !strcmp(turbo, "on") ? "off" : "on");
			row_end();
		}
		kv("SMT (Simultaneous Multithreading)", smt, !strcmp(smt, "on") ? C_GOOD : C_MUTED);
		if (!strcmp(smt, "on") || !strcmp(smt, "off")) {
			if (toggle("Enable SMT / Hyper-Threading", !strcmp(smt, "on"), true))
				action("Toggle SMT", P_PASS, 3, "cpu-set", "smt", !strcmp(smt, "on") ? "off" : "on");
			row_end();
		}

		heading("CPU security mitigations");
		int nvuln = 0;
		for (int i = 0; i < tables[T_KERNEL].n; i++) {
			struct row *r = &tables[T_KERNEL].rows[i];
			if (strcmp(r->f[0], "vuln")) continue;
			nvuln++;
			const double *vc = strstr(r->f[2], "Vulnerable") ? C_BAD : strstr(r->f[2], "Not affected") ? C_GOOD : NULL;
			kv(r->f[1], r->f[2], vc);
		}
		if (!nvuln && tables[T_KERNEL].loaded) para("CPU vulnerability telemetry is not exposed by this kernel.", NULL);
		break;
	}
	case 2: { // Kernel modules
		heading("Load, autoload, or blacklist module");
		bool msub = textfield(&st.mod_name, "Module name (e.g. wireguard, v4l2loopback)", 320 * S, false);
		if ((button_ex("Load (modprobe)", true, false, st.mod_name.buf[0]) || (msub && st.mod_name.buf[0]))) {
			action("Load kernel module", P_PASS, 3, "module-action", "load", st.mod_name.buf);
			field_set(&st.mod_name, "");
		}
		if (button_ex("Autoload at boot", false, false, st.mod_name.buf[0])) {
			action("Autoload module", P_PASS, 3, "module-action", "autoload-add", st.mod_name.buf);
			field_set(&st.mod_name, "");
		}
		if (button_ex("Blacklist…", false, true, st.mod_name.buf[0])) {
			char msg[192]; snprintf(msg, sizeof(msg), "Blacklist kernel module '%s' in /etc/modprobe.d/whitecube-blacklist.conf?", st.mod_name.buf);
			struct pending p = make_pending("Blacklist module", P_PASS, 3, "module-action", "blacklist-add", st.mod_name.buf);
			confirm("Blacklist kernel module", msg, "Blacklist", true, &p);
		}
		row_end();

		heading("Autoloaded modules (/etc/modules-load.d/whitecube.conf)");
		int nal = 0;
		for (int i = 0; i < tables[T_KERNEL].n; i++) {
			struct row *r = &tables[T_KERNEL].rows[i];
			if (strcmp(r->f[0], "modload")) continue;
			nal++;
			flow_newline();
			text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, r->f[1], F(), true, C_INK, ui.cw - 120 * S);
			ui.in_row = true; ui.row_x = ui.cx + ui.cw - 110 * S; ui.row_h = RH();
			if (button("Remove")) action("Remove autoload", P_PASS, 3, "module-action", "autoload-remove", r->f[1]);
			row_end();
		}
		if (!nal) para("No Whitecube-managed autoload modules.", NULL);

		heading("Blacklisted modules (/etc/modprobe.d/whitecube-blacklist.conf)");
		int nbl = 0;
		for (int i = 0; i < tables[T_KERNEL].n; i++) {
			struct row *r = &tables[T_KERNEL].rows[i];
			if (strcmp(r->f[0], "modblack")) continue;
			nbl++;
			flow_newline();
			text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, r->f[1], F(), true, C_WARN, ui.cw - 130 * S);
			ui.in_row = true; ui.row_x = ui.cx + ui.cw - 120 * S; ui.row_h = RH();
			if (button("Unblacklist")) action("Unblacklist module", P_PASS, 3, "module-action", "blacklist-remove", r->f[1]);
			row_end();
		}
		if (!nbl) para("No Whitecube-managed blacklisted modules.", NULL);

		heading("Loaded kernel modules (/proc/modules)");
		textfield(&st.mod_filter, "Filter loaded modules", fmin(ui.cw, 360 * S), false);
		row_end();
		int shown = 0;
		for (int i = 0; i < tables[T_KERNEL].n && shown < 40; i++) {
			struct row *r = &tables[T_KERNEL].rows[i];
			if (strcmp(r->f[0], "mod")) continue;
			if (st.mod_filter.buf[0] && !strcasestr(r->f[1], st.mod_filter.buf)) continue;
			shown++;
			flow_newline();
			rect(ui.cx, ui.cy - 2 * S, ui.cw, 0.5, C_LINE);
			char info[128]; snprintf(info, sizeof(info), "%s bytes · refs %s%s%s", r->f[2], r->f[3], r->f[4][0] ? " · " : "", r->f[4]);
			text(ui.cx, ui.cy + 4 * S, r->f[1], F(), true, C_INK, ui.cw * .32);
			text(ui.cx + ui.cw * .33, ui.cy + 6 * S, info, 12.5 * S, false, C_MUTED, ui.cw * .45);
			ui.in_row = true; ui.row_x = ui.cx + ui.cw * .80; ui.row_h = RH();
			bool in_use = atoi(r->f[3]) > 0;
			if (button_ex("Unload", false, true, !in_use)) {
				char msg[192]; snprintf(msg, sizeof(msg), "Unload module '%s' (modprobe -r)?", r->f[1]);
				struct pending p = make_pending("Unload module", P_PASS, 3, "module-action", "unload", r->f[1]);
				confirm("Unload kernel module", msg, "Unload", true, &p);
			}
			row_end();
		}
		if (!shown) para("No matching loaded modules.", NULL);
		break;
	}
	case 3: { // Swap & Boot (GRUB)
		heading("Swap & ZRAM");
		int nswap = 0;
		for (int i = 0; i < tables[T_KERNEL].n; i++) {
			struct row *r = &tables[T_KERNEL].rows[i];
			if (strcmp(r->f[0], "swap")) continue;
			nswap++;
			char val[160]; snprintf(val, sizeof(val), "%s · %s used of %s · priority %s", r->f[2], r->f[4], r->f[3], r->f[5]);
			kv(r->f[1], val, NULL);
		}
		if (!nswap && tables[T_KERNEL].loaded) para("No active swap devices or ZRAM configured on this kernel.", NULL);

		heading("Active kernel command line (/proc/cmdline)");
		const char *live_cmd = tv(T_KERNEL, "boot", "cmdline");
		flow_newline();
		ui.cy += text_ex(ui.cx, ui.cy, *live_cmd ? live_cmd : "(unavailable)", 12 * S, false, true, C_INK, ui.cw, true, NULL) + 10 * S;

		heading("GRUB boot configuration (/etc/default/grub)");
		bool grub_ok = yes(tv(T_KERNEL, "boot", "grub_avail"));
		const char *gt = tv(T_KERNEL, "boot", "grub_timeout");
		const char *gc = tv(T_KERNEL, "boot", "grub_cmdline");
		if (tables[T_KERNEL].loaded && tables[T_KERNEL].data && (!st.grub_raw || strcmp(st.grub_raw, tables[T_KERNEL].data))) {
			field_set(&st.grub_timeout, *gt ? gt : "5");
			field_set(&st.grub_cmdline, gc);
			free(st.grub_raw); st.grub_raw = strdup(tables[T_KERNEL].data);
		}
		if (!grub_ok) {
			para("GRUB or update-grub is not available on this system.", C_MUTED);
		} else {
			para("Edits GRUB_TIMEOUT and GRUB_CMDLINE_LINUX_DEFAULT atomically, runs update-grub, and rolls back automatically if update-grub fails.", NULL);
			flow_newline();
			text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, "GRUB timeout (0–60 s)", F(), false, C_MUTED, 200 * S);
			ui.in_row = true; ui.row_x = ui.cx + 210 * S; ui.row_h = RH();
			textfield(&st.grub_timeout, "5", 100 * S, false);
			row_end();
			text(ui.cx, ui.cy, "GRUB_CMDLINE_LINUX_DEFAULT", F(), false, C_MUTED, ui.cw);
			ui.cy += 22 * S;
			textfield(&st.grub_cmdline, "quiet splash", ui.cw, false);
			row_end();
			bool gdirty = strcmp(st.grub_timeout.buf, *gt ? gt : "5") || strcmp(st.grub_cmdline.buf, gc);
			if (gdirty) ui.page_dirty = true;
			if (button_ex("Save & run update-grub…", true, true, gdirty)) {
				struct pending p = make_pending("Update GRUB", P_PASS, 3, "grub-set", st.grub_timeout.buf, st.grub_cmdline.buf);
				confirm("Update GRUB boot parameters",
					"Write /etc/default/grub and run update-grub? Invalid kernel parameters can affect the next boot (automatically rolled back if update-grub fails).",
					"Save & update-grub", true, &p);
			}
			if (button_ex("Revert", false, false, gdirty)) {
				field_set(&st.grub_timeout, *gt ? gt : "5");
				field_set(&st.grub_cmdline, gc);
			}
			row_end();
		}
		break;
	}
	}
}

// -------------------------------------------- Limits & Config (low-level) page

static int find_choice(const char *const arr[], int n, const char *val) {
	for (int i = 0; i < n; i++) if (!strcmp(arr[i], val ? val : "")) return i;
	return 0;
}

static void page_lowlevel(void) {
	static const char *const tabs[] = {"Logind", "Journald", "Resource Limits", "Hosts & Config"};
	subtabs(tabs, 4, &ui.lowlevel_section, PG_LOWLEVEL);
	status_line(T_LOWLEVEL);
	if (!root_has_full_access() && rs.state != ROOT_UNKNOWN)
		para("Unlock administrator access to read protected drop-in files and save system configuration.", C_WARN);

	switch (ui.lowlevel_section) {
	case 0: { // systemd-logind
		static const char *const acts[] = {"default", "ignore", "poweroff", "reboot", "halt", "suspend", "hibernate", "hybrid-sleep", "lock"};
		static const char *const iacts[] = {"default", "ignore", "lock", "suspend", "hibernate", "poweroff"};
		static const char *const isecs[] = {"default", "5min", "10min", "15min", "30min", "1h", "2h"};
		static const char *const lkeys[6] = {"HandleLidSwitch", "HandleLidSwitchExternalPower", "HandlePowerKey",
			"HandleSuspendKey", "IdleAction", "IdleActionSec"};
		static const char *const llabels[6] = {"Lid switch (battery)", "Lid switch (AC power)", "Power button",
			"Suspend key", "System idle action", "Idle delay"};
		if (tables[T_LOWLEVEL].loaded && tables[T_LOWLEVEL].data && (!st.logind_raw || strcmp(st.logind_raw, tables[T_LOWLEVEL].data))) {
			for (int i = 0; i < 4; i++) st.logind_idx[i] = find_choice(acts, 9, tv(T_LOWLEVEL, "logind", lkeys[i]));
			st.logind_idx[4] = find_choice(iacts, 6, tv(T_LOWLEVEL, "logind", lkeys[4]));
			st.logind_idx[5] = find_choice(isecs, 7, tv(T_LOWLEVEL, "logind", lkeys[5]));
			free(st.logind_raw); st.logind_raw = strdup(tables[T_LOWLEVEL].data);
		}
		heading("systemd-logind power & lid policy");
		para("Written atomically to /etc/systemd/logind.conf.d/99-whitecube.conf and reloaded with SIGHUP.", NULL);
		for (int i = 0; i < 4; i++) {
			int d = stepper(llabels[i], acts[st.logind_idx[i]]);
			if (d) st.logind_idx[i] = (st.logind_idx[i] + d + 9) % 9;
		}
		int d4 = stepper(llabels[4], iacts[st.logind_idx[4]]);
		if (d4) st.logind_idx[4] = (st.logind_idx[4] + d4 + 6) % 6;
		int d5 = stepper(llabels[5], isecs[st.logind_idx[5]]);
		if (d5) st.logind_idx[5] = (st.logind_idx[5] + d5 + 7) % 7;
		spacer(4);
		if (button_ex("Apply logind policy", true, false, true))
			action("Save logind policy", P_PASS, 7, "logind-set",
				acts[st.logind_idx[0]], acts[st.logind_idx[1]], acts[st.logind_idx[2]], acts[st.logind_idx[3]],
				iacts[st.logind_idx[4]], isecs[st.logind_idx[5]]);
		row_end();
		break;
	}
	case 1: { // systemd-journald
		static const char *const stor[] = {"auto", "persistent", "volatile", "none"};
		static const char *const maxu[] = {"", "50M", "100M", "250M", "500M", "1G", "2G", "4G"};
		static const char *const rmax[] = {"", "32M", "64M", "128M", "256M", "512M"};
		static const char *const ret[]  = {"", "0", "3day", "7day", "14day", "30day", "90day"};
		static const char *const comp[] = {"yes", "no"};
		if (tables[T_LOWLEVEL].loaded && tables[T_LOWLEVEL].data && (!st.journald_raw || strcmp(st.journald_raw, tables[T_LOWLEVEL].data))) {
			st.journald_idx[0] = find_choice(stor, 4, tv(T_LOWLEVEL, "journald", "Storage"));
			st.journald_idx[1] = find_choice(maxu, 8, tv(T_LOWLEVEL, "journald", "SystemMaxUse"));
			st.journald_idx[2] = find_choice(rmax, 6, tv(T_LOWLEVEL, "journald", "RuntimeMaxUse"));
			st.journald_idx[3] = find_choice(ret,  7, tv(T_LOWLEVEL, "journald", "MaxRetentionSec"));
			st.journald_idx[4] = find_choice(comp, 2, tv(T_LOWLEVEL, "journald", "Compress"));
			free(st.journald_raw); st.journald_raw = strdup(tables[T_LOWLEVEL].data);
		}
		heading("systemd-journald storage & limits");
		kv("Current disk usage", tv(T_LOWLEVEL, "journald", "disk_usage"), NULL);
		para("Written atomically to /etc/systemd/journald.conf.d/99-whitecube.conf and restarts systemd-journald.", NULL);
		int d;
		d = stepper("Storage mode", stor[st.journald_idx[0]]);
		if (d) st.journald_idx[0] = (st.journald_idx[0] + d + 4) % 4;
		d = stepper("Disk cap (SystemMaxUse)", maxu[st.journald_idx[1]][0] ? maxu[st.journald_idx[1]] : "(default)");
		if (d) st.journald_idx[1] = (st.journald_idx[1] + d + 8) % 8;
		d = stepper("RAM cap (RuntimeMaxUse)", rmax[st.journald_idx[2]][0] ? rmax[st.journald_idx[2]] : "(default)");
		if (d) st.journald_idx[2] = (st.journald_idx[2] + d + 6) % 6;
		d = stepper("Retention (MaxRetentionSec)", ret[st.journald_idx[3]][0] ? ret[st.journald_idx[3]] : "(default)");
		if (d) st.journald_idx[3] = (st.journald_idx[3] + d + 7) % 7;
		if (toggle("Compress journal files", st.journald_idx[4] == 0, true))
			st.journald_idx[4] = st.journald_idx[4] == 0 ? 1 : 0;
		row_end();
		if (button_ex("Apply journald config", true, false, true))
			action("Save journald config", P_PASS, 6, "journald-set",
				stor[st.journald_idx[0]], maxu[st.journald_idx[1]], rmax[st.journald_idx[2]],
				ret[st.journald_idx[3]], comp[st.journald_idx[4]]);
		if (button("Vacuum to 100M")) action("Vacuum journal (100M)", P_PASS, 2, "journal-vacuum", "100M");
		if (button("Vacuum to 50M")) action("Vacuum journal (50M)", P_PASS, 2, "journal-vacuum", "50M");
		row_end();
		break;
	}
	case 2: { // PAM Resource Limits
		if (tables[T_LOWLEVEL].loaded && tables[T_LOWLEVEL].data && (!st.lim_raw || strcmp(st.lim_raw, tables[T_LOWLEVEL].data))) {
			field_set(&st.lim_nofile, tv(T_LOWLEVEL, "limit", "nofile"));
			field_set(&st.lim_nproc, tv(T_LOWLEVEL, "limit", "nproc"));
			field_set(&st.lim_memlock, tv(T_LOWLEVEL, "limit", "memlock"));
			field_set(&st.lim_core, tv(T_LOWLEVEL, "limit", "core"));
			free(st.lim_raw); st.lim_raw = strdup(tables[T_LOWLEVEL].data);
		}
		heading("Active session limits (rlimit)");
		for (int i = 0; i < tables[T_LOWLEVEL].n; i++) {
			struct row *r = &tables[T_LOWLEVEL].rows[i];
			if (strcmp(r->f[0], "limit")) continue;
			char cur[128]; snprintf(cur, sizeof(cur), "soft %s / hard %s", r->f[4], r->f[5]);
			kv(r->f[1], cur, NULL);
		}
		heading("Configured overrides (/etc/security/limits.d/99-whitecube.conf)");
		para("Leave blank to inherit system defaults. Changes take effect at the next login.", NULL);
		struct { const char *lbl, *ph; struct field *f; } lrows[4] = {
			{"Open files (nofile)", "e.g. 65536 (1024..1048576)", &st.lim_nofile},
			{"Max processes (nproc)", "e.g. 32768 (256..262144)", &st.lim_nproc},
			{"Locked memory (memlock)", "unlimited or KiB", &st.lim_memlock},
			{"Core dumps (core)", "0 or unlimited", &st.lim_core},
		};
		bool lsub = false;
		for (int i = 0; i < 4; i++) {
			flow_newline();
			text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, lrows[i].lbl, F(), false, C_MUTED, 210 * S);
			ui.in_row = true; ui.row_x = ui.cx + 220 * S; ui.row_h = RH();
			lsub |= textfield(lrows[i].f, lrows[i].ph, fmin(ui.cw - 220 * S, 280 * S), false);
			row_end();
		}
		if (button_ex("Save resource limits", true, false, true) || lsub)
			action("Save resource limits", P_PASS, 5, "limits-set",
				st.lim_nofile.buf, st.lim_nproc.buf, st.lim_memlock.buf, st.lim_core.buf);
		row_end();
		break;
	}
	case 3: { // Hosts & /etc/whitecube/config
		heading("Static hosts (/etc/hosts)");
		para("Standard loopback entries are protected. Custom entries are saved atomically.", NULL);
		bool hsub = textfield(&st.host_ip, "IP address (e.g. 192.168.1.50)", 220 * S, false);
		hsub |= textfield(&st.host_names, "Hostnames (space-separated)", 260 * S, false);
		if (button_ex("Add host", true, false, st.host_ip.buf[0] && st.host_names.buf[0]) ||
		    (hsub && st.host_ip.buf[0] && st.host_names.buf[0])) {
			action("Add hosts entry", P_PASS, 3, "hosts-add", st.host_ip.buf, st.host_names.buf);
			field_set(&st.host_ip, ""); field_set(&st.host_names, "");
		}
		row_end();
		for (int i = 0; i < tables[T_LOWLEVEL].n; i++) {
			struct row *r = &tables[T_LOWLEVEL].rows[i];
			if (strcmp(r->f[0], "host")) continue;
			bool prot = yes(r->f[3]);
			flow_newline();
			rect(ui.cx, ui.cy - 2 * S, ui.cw, 0.5, C_LINE);
			text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, r->f[1], F(), true, C_INK, 180 * S);
			text(ui.cx + 190 * S, ui.cy + (RH() - F() * 1.25) / 2, r->f[2], F(), false, C_MUTED, ui.cw - 310 * S);
			ui.in_row = true; ui.row_x = ui.cx + ui.cw - 104 * S; ui.row_h = RH();
			if (prot) badge(ui.row_x, ui.cy + 7 * S, "PROTECTED", C_MUTED);
			else if (button_ex("Remove", false, true, true)) {
				char first[128] = "";
				sscanf(r->f[2], "%127s", first);
				action("Remove hosts entry", P_PASS, 3, "hosts-remove", r->f[1], first);
			}
			row_end();
		}

		heading("System Whitecube defaults (/etc/whitecube/config)");
		para("Precedence: your dconf override > ~/.config/whitecube/config > /etc/whitecube/config. Editing here updates the system-wide default layer.", NULL);
		textfield(&st.sysconf_filter, "Filter system config keys", fmin(ui.cw, 360 * S), false);
		row_end();
		const char *sc_cur = "";
		for (int i = 0; i < tables[T_LOWLEVEL].n; i++) {
			struct row *r = &tables[T_LOWLEVEL].rows[i];
			if (strcmp(r->f[0], "sysconf")) continue;
			if (st.sysconf_filter.buf[0] && !strcasestr(r->f[1], st.sysconf_filter.buf) && !strcasestr(r->f[2], st.sysconf_filter.buf))
				continue;
			bool sel = !strcmp(st.sysconf_selected, r->f[1]);
			if (list_row(r->f[1], r->f[2], sel, NULL)) {
				copy(st.sysconf_selected, sizeof(st.sysconf_selected), r->f[1]);
				field_set(&st.sysconf_val, r->f[2]);
				copy(st.sysconf_loaded_val, sizeof(st.sysconf_loaded_val), r->f[2]);
			}
			if (sel) sc_cur = r->f[2];
		}
		if (st.sysconf_selected[0]) {
			if (!strcmp(st.sysconf_val.buf, st.sysconf_loaded_val)) {
				field_set(&st.sysconf_val, sc_cur);
				copy(st.sysconf_loaded_val, sizeof(st.sysconf_loaded_val), sc_cur);
			}
			spacer(6);
			text(ui.cx, ui.cy, st.sysconf_selected, F(), true, C_INK, ui.cw);
			ui.cy += 22 * S;
			bool scsub = textfield(&st.sysconf_val, "System default value", fmin(ui.cw, 440 * S), false);
			row_end();
			if (button_ex("Save system default", true, false, strcmp(st.sysconf_val.buf, sc_cur) != 0) || scsub)
				action("Save /etc/whitecube/config", P_PASS, 3, "sysconf-set", st.sysconf_selected, st.sysconf_val.buf);
			if (button_ex("Remove from /etc/whitecube/config", false, true, true))
				action("Remove system default", P_PASS, 2, "sysconf-reset", st.sysconf_selected);
			row_end();
		}
		break;
	}
	}
}

static void page_updates(void) {
	heading("Software updates");
	status_line(T_UPDATES);
	if (tables[T_UPDATES].loading) para("Checking…", NULL);
	kv("Package lists refreshed", tv(T_UPDATES, "updates", "refreshed"), NULL);
	const char *count = tv(T_UPDATES, "updates", "count");
	kv("Updates available", count, atoi(count) ? C_WARN : C_GOOD);
	if (button_ex("Update now…", true, false, true))
		spawn_detached("/usr/bin/whitecube-terminal -T 'System update' sh -c 'sudo apt update && sudo apt full-upgrade; printf \"\\nPress Enter to close\"; read -r _'");
	if (button("Check again")) load(T_UPDATES, P_USER, 1, "updates");
	row_end();
	para("Updates run in a terminal so you can read and answer apt's questions. The package lists shown here are as of the last refresh.", NULL);
	char list[4096] = ""; int n = 0;
	for (int i = 0; i < tables[T_UPDATES].n; i++) {
		struct row *r = &tables[T_UPDATES].rows[i];
		if (strcmp(r->f[0], "package")) continue;
		if (n++) strncat(list, ",  ", sizeof(list) - strlen(list) - 1);
		strncat(list, r->f[1], sizeof(list) - strlen(list) - 1);
	}
	if (n) { heading("Packages"); para(list, C_INK); }
}

static void page_system(void) {
	heading("This computer");
	status_line(T_SYS);
	if (!st.host_init && tables[T_SYS].loaded) { copy(st.host.buf, sizeof(st.host.buf), tv(T_SYS, "sys", "hostname")); st.host_init = true; }
	flow_newline();
	text(ui.cx, ui.cy + (RH() - F() * 1.25) / 2, "Hostname", F(), false, C_MUTED, 0);
	ui.in_row = true; ui.row_x = ui.cx + 190 * S; ui.row_h = RH();
	bool set = textfield(&st.host, "hostname", 240 * S, false);
	set |= button_ex("Rename", false, false, st.host.buf[0] && strcmp(st.host.buf, tv(T_SYS, "sys", "hostname")));
	if (set) action("Rename computer", P_PASS, 2, "hostname", st.host.buf);
	row_end();
	kv("System", tv(T_SYS, "sys", "os"), NULL);
	kv("Kernel", tv(T_SYS, "sys", "kernel"), NULL);
	kv("Processor", tv(T_SYS, "sys", "cpu"), NULL);
	kv("Memory", tv(T_SYS, "sys", "memory"), NULL);
	kv("Up for", tv(T_SYS, "sys", "uptime"), NULL);

	heading("Date and time");
	kv("Now", tv(T_SYS, "sys", "time"), NULL);
	kv("Time zone", tv(T_SYS, "sys", "timezone"), NULL);
	const char *sync = tv(T_SYS, "sys", "time_sync");
	kv("Clock sync (chrony)", sync, !strcmp(sync, "Normal") ? C_GOOD : C_WARN);
	flow_newline();
	textfield(&st.tz_filter, "Find a time zone, e.g. Toronto", fmin(ui.cw, 420 * S), false);
	row_end();
	if (st.tz_filter.buf[0]) {
		int shown = 0;
		for (int i = 0; i < tables[T_ZONES].n && shown < 10; i++) {
			const char *z = tables[T_ZONES].rows[i].f[1];
			if (!strcasestr(z, st.tz_filter.buf)) continue;
			shown++;
			if (list_row(z, "", !strcmp(z, tv(T_SYS, "sys", "timezone")), NULL)) action("Time zone", P_PASS, 2, "timezone", z);
		}
		if (!shown) para("No matching time zone.", NULL);
	}

	heading("Disks");
	status_line(T_DISKS);
	for (int i = 0; i < tables[T_DISKS].n; i++) {
		struct row *r = &tables[T_DISKS].rows[i];
		if (strcmp(r->f[0], "disk") || !strcmp(r->f[2], "loop") || !strcmp(r->f[2], "rom")) continue;
		char d[256]; snprintf(d, sizeof(d), "%s  %s  %s%s%s%s%s", r->f[3], r->f[4], r->f[5], *r->f[6] ? "  on " : "", r->f[6],
			*r->f[7] ? "  " : "", *r->f[7] ? r->f[7] : "");
		char k[96]; snprintf(k, sizeof(k), "%s (%s)", r->f[1], !strcmp(r->f[2], "crypt") ? "unlocked" : r->f[2]);
		kv(k, d, NULL);
	}
}

// ---------------------------------------------------------------- frame

static void expand_tilde_path(const char *in, char *out, size_t cap) {
	if (in[0] == '~' && (in[1] == '/' || in[1] == 0))
		snprintf(out, cap, "%s%s", home_dir(), in + 1);
	else
		copy(out, cap, in);
}

static void draw_modal(double W, double H) {
	ui.modal_first = ui.idc + 1;
	cairo_set_source_rgba(ui.cr, 0, 0, 0, .42); cairo_paint(ui.cr);
	double w = fmin(W - 40, 560 * S), cw = w - 48 * S;
	double title_h = text_ex(0, 0, modal.title, 18 * S, true, false, NULL, cw, false, NULL);
	double desc_h = text_ex(0, 0, modal.text, 13 * S, false, false, NULL, cw, true, NULL);
	double err_h = modal.err[0] ? text_ex(0, 0, modal.err, 13 * S, true, false, NULL, cw, true, NULL) + 10 * S : 0;
	int nfields = modal.kind == M_ADD_WIFI ? 2 :
		(modal.kind == M_PASSWORD || modal.kind == M_PROFILE_EXPORT || modal.kind == M_PROFILE_IMPORT ? 1 : 0);
	double content_h = 20 * S + title_h + 8 * S + desc_h + 14 * S + err_h + nfields * (RH() + 10 * S) + 12 * S + RH() + 20 * S;
	double h = fmin(H - 40, fmax(220 * S, content_h));
	double x = (W - w) / 2, y = (H - h) / 2;
	rect(x, y, w, h, C_BG); frame_rect(x, y, w, h, C_INK, 2);
	double save_cx = ui.cx, save_cy = ui.cy, save_cw = ui.cw, save_top = ui.view_top, save_vh = ui.view_h;
	ui.cx = x + 24 * S; ui.cy = y + 20 * S; ui.cw = cw; ui.in_row = false; ui.view_top = 0; ui.view_h = H;
	ui.cy += text(ui.cx, ui.cy, modal.title, 18 * S, true, C_INK, ui.cw) + 8 * S;
	ui.cy += text_ex(ui.cx, ui.cy, modal.text, 13 * S, false, false, C_MUTED, ui.cw, true, NULL) + 14 * S;
	if (modal.err[0]) {
		ui.cy += text_ex(ui.cx, ui.cy, modal.err, 13 * S, true, false, C_BAD, ui.cw, true, NULL) + 10 * S;
	}
	bool submit = false;
	int first_field_id = -1;
	bool unlocking = modal.kind == M_PASSWORD && rs.state == ROOT_UNLOCKING;
	if (modal.kind == M_PASSWORD) {
		first_field_id = ui.idc + 1;
		submit |= textfield(&modal.a, "Password", ui.cw, true); row_end();
	} else if (modal.kind == M_ADD_WIFI) {
		first_field_id = ui.idc + 1;
		submit |= textfield(&modal.a, "Network name (SSID)", ui.cw, false); row_end();
		submit |= textfield(&modal.b, "Passphrase (8-63 characters)", ui.cw, true); row_end();
	} else if (modal.kind == M_PROFILE_EXPORT || modal.kind == M_PROFILE_IMPORT) {
		first_field_id = ui.idc + 1;
		submit |= textfield(&modal.a, "~/whitecube-settings.json", ui.cw, false); row_end();
	}
	ui.cy = fmax(ui.cy + 4 * S, y + h - RH() - 20 * S);
	int ok_id = ui.idc + 1;
	bool ok = (button_ex(unlocking ? "Authenticating…" : modal.ok_label, true, modal.danger, !unlocking) || (submit && !unlocking));
	bool cancel = button("Cancel");
	row_end();
	if (modal.need_focus) {
		modal.need_focus = false;
		ui.focus = first_field_id > 0 ? first_field_id : ok_id;
		ui.focus_visible = (first_field_id < 0);
		if (first_field_id > 0) request_redraw();
	}
	if (ok) {
		if (modal.kind == M_PASSWORD) {
			if (!modal.a.buf[0]) {
				copy(modal.err, sizeof(modal.err), "Enter your password to continue.");
				modal.need_focus = true;
			} else {
				char pw[256]; copy(pw, sizeof(pw), modal.a.buf);
				explicit_bzero(modal.a.buf, sizeof(modal.a.buf));
				field_set(&modal.a, "");
				struct pending p = modal.pending;
				root_session_unlock(pw, p.used ? &p : NULL);
				explicit_bzero(pw, sizeof(pw));
			}
		} else if (modal.kind == M_CONFIRM) {
			struct pending p = modal.pending;
			explicit_bzero(&modal.pending, sizeof(modal.pending));
			modal.kind = M_NONE; ui.focus = -1;
			run_pending(&p);
		} else if (modal.kind == M_ADD_WIFI) {
			size_t pl = strlen(modal.b.buf);
			if (!modal.a.buf[0] || strlen(modal.a.buf) > 32) copy(modal.err, sizeof(modal.err), "The network name must be 1-32 characters.");
			else if (pl < 8 || pl > 63) copy(modal.err, sizeof(modal.err), "The passphrase must be 8-63 characters.");
			else {
				struct pending p = make_pending("Save network", P_PASS, 1, "net-add");
				p.chain = C_CONNECT_ADDED;
				snprintf(p.input, sizeof(p.input), "%s\n%s\n", modal.a.buf, modal.b.buf);
				explicit_bzero(modal.b.buf, sizeof(modal.b.buf));
				modal.kind = M_NONE; ui.focus = -1;
				run_pending(&p);
			}
		} else if (modal.kind == M_PROFILE_EXPORT || modal.kind == M_PROFILE_IMPORT) {
			if (!modal.a.buf[0]) {
				copy(modal.err, sizeof(modal.err), "Enter a destination file path.");
			} else {
				char full[PATH_MAX]; expand_tilde_path(modal.a.buf, full, sizeof(full));
				bool is_exp = modal.kind == M_PROFILE_EXPORT;
				modal.kind = M_NONE; ui.focus = -1;
				action(is_exp ? "Export profile" : "Import profile", P_PREFS, 2, is_exp ? "export" : "import", full);
			}
		}
		request_redraw();
	}
	if (cancel) {
		if (modal.kind == M_PASSWORD && rs.state == ROOT_UNLOCKING) root_session_lock(NULL);
		explicit_bzero(modal.a.buf, sizeof(modal.a.buf)); explicit_bzero(modal.b.buf, sizeof(modal.b.buf));
		explicit_bzero(&modal.pending, sizeof(modal.pending));
		modal.err[0] = 0; modal.kind = M_NONE; ui.focus = -1;
		request_redraw();
	}
	ui.cx = save_cx; ui.cy = save_cy; ui.cw = save_cw; ui.view_top = save_top; ui.view_h = save_vh;
}

static bool page_matches_query(int p, const char *q) {
	if (!q || !*q) return true;
	return strcasestr(page_names[p], q) || strcasestr(page_keys[p], q) || strcasestr(page_keywords[p], q);
}

static void draw_tooltip(double W, double H) {
	if (g.render_only || ui.active >= 0 || ui.scroll_drag || modal.kind != M_NONE || !ui.pointer_inside) return;
	// Hit IDs are layout-local and can change between frames. The pointer
	// position and current hit determine the tooltip; hover_id is only a
	// redraw hint, not the tooltip's identity.
	struct hit *hit = hit_at(g.px, g.py);
	if (!hit || !hit->tip || !*hit->tip) return;
	double maxw = fmin(380 * S, W - 40 * S);
	if (maxw < 80 * S) return;
	double natural_w = 0;
	text_ex(0, 0, hit->tip, 13 * S, false, false, NULL, 0, false, &natural_w);
	double w = fmin(maxw, natural_w + 24 * S), text_width = w - 24 * S;
	double th = text_ex(0, 0, hit->tip, 13 * S, false, false, NULL, text_width, true, NULL);
	double h = th + 20 * S;
	double x = hit->x + hit->w + 12 * S, y = hit->y;
	if (x + w > W - 8 * S) x = hit->x - w - 12 * S;
	x = fmax(8 * S, fmin(x, W - w - 8 * S));
	y = fmax(8 * S, fmin(y, H - h - 8 * S));
	rect(x, y, w, h, C_INK);
	frame_rect(x, y, w, h, C_LINE, 1);
	text_ex(x + 12 * S, y + 10 * S, hit->tip, 13 * S, false, false, C_WHITE3, text_width, true, NULL);
}

static void draw(cairo_t *cr, double W, double H) {
	ui.cr = cr; ui.frame_h = H; ui.layout = pango_cairo_create_layout(cr);
	ui.idc = 0; ui.nhits = 0; ui.edit = NULL; ui.modal_first = 1 << 30;
	ui.page_dirty = false;
	settings_palette();
	rect(0, 0, W, H, C_BG);
	// Sidebar
	double sw = sidebar_w();
	rect(0, 0, sw, H, C_SIDE);
	rect(sw - 1.5, 0, 1.5, H, C_INK);
	text(16 * S, 14 * S, "SETTINGS", 13 * S, true, C_INK, 0);
	double vw = text_w(WHITECUBE_VERSION, 11 * S, false);
	text(sw - vw - 14 * S, 15 * S, WHITECUBE_VERSION, 11 * S, false, C_MUTED, 0);

	double side_top = 74 * S, side_bottom = H - 68 * S;
	bool filtering = ui.global_search.buf[0] != 0;
	double item_y[PG_COUNT] = {0};
	double total_side_h = 0;
	int first_match = -1;
	for (int p = 0; p < PG_COUNT; p++) {
		if (!page_matches_query(p, ui.global_search.buf)) { item_y[p] = -1; continue; }
		if (first_match < 0) first_match = p;
		if (!filtering && sidebar_group_header(p)) total_side_h += (p == 0 ? 16 : 20) * S;
		item_y[p] = total_side_h;
		total_side_h += 31.5 * S;
	}
	double side_max = fmax(0, total_side_h - (side_bottom - side_top));
	int track_p = (ui.focus_visible && ui.focus >= 1 && ui.focus <= PG_COUNT && !filtering) ? (ui.focus - 1) : -1;
	if (track_p >= 0 && item_y[track_p] >= 0) {
		double fy = item_y[track_p];
		if (fy < ui.sidebar_scroll) ui.sidebar_scroll = fy;
		if (fy + 30 * S > ui.sidebar_scroll + side_bottom - side_top)
			ui.sidebar_scroll = fy + 30 * S - (side_bottom - side_top);
	}
	ui.sidebar_scroll = fmax(0, fmin(ui.sidebar_scroll, side_max));
	cairo_save(cr); cairo_rectangle(cr, 0, side_top, sw - 2, side_bottom - side_top); cairo_clip(cr);
	double y = side_top - ui.sidebar_scroll;
	int shown_pages = 0;
	for (int p = 0; p < PG_COUNT; p++) {
		if (item_y[p] < 0) continue;
		shown_pages++;
		const char *grp = !filtering ? sidebar_group_header(p) : NULL;
		if (grp) {
			if (p > 0) y += 4 * S;
			text(16 * S, y + 1 * S, grp, 10 * S, true, C_MUTED, sw - 24 * S);
			y += 16 * S;
		}
		double h = 30 * S;
		int id = add_hit_ex(0, y, sw - 2, h, H_SIDEBAR, NULL, true, NULL);
		bool sel = (int)ui.page == p;
		if (sel) rect(8 * S, y, sw - 16 * S, h, C_INK);
		else if (is_hovered(id)) rect(8 * S, y, sw - 16 * S, h, C_HOVER);
		cube(18 * S, y + (h - 11 * S) / 2, 11 * S, sel);
		if (sel) frame_rect(18 * S, y + (h - 11 * S) / 2, 11 * S, 11 * S, C_WHITE3, 1.5);
		text(38 * S, y + (h - 13.5 * S * 1.25) / 2, page_names[p], 13.5 * S, sel, sel ? C_WHITE3 : C_INK, sw - 48 * S);
		focus_ring(8 * S, y, sw - 16 * S, h, id);
		if (ui.clicked == id) {
			ui.clicked = -1;
			if ((int)ui.page != p) { ui.page = p; ui.focus = -1; refresh_page(false); }
		}
		y += h + 1.5 * S;
	}
	if (!shown_pages) text(18 * S, side_top + 10 * S, "No matching pages", 12.5 * S, false, C_MUTED, sw - 28 * S);
	cairo_restore(cr);
	if (side_max > 0) {
		double track = side_bottom - side_top, thumb = fmax(24 * S, track * track / total_side_h);
		rect(sw - 5 * S, side_top + (track - thumb) * ui.sidebar_scroll / side_max, 2.5 * S, thumb, C_MUTED);
	}

	// Global search box in sidebar header (registered after page items so sidebar IDs remain 1..PG_COUNT)
	ui.global_search_id = ui.idc + 1;
	if (textfield_at(&ui.global_search, "Search… (Ctrl+K)", 10 * S, 38 * S, sw - 20 * S, 28 * S, false, true,
			 "Filter settings pages by name or keyword (e.g. sysctl, ufw, grub, sudo, wifi). Press Enter to jump.") && first_match >= 0) {
		ui.page = first_match; ui.focus = -1; refresh_page(false);
	}

	// Root status pill pinned in sidebar footer
	rect(0, H - 64 * S, sw - 1.5, 1, C_LINE);
	const char *rlabel = "Root: Checking…";
	const char *rtip = "Administrator access status. Click to unlock or manage root access.";
	const double *rcol = C_MUTED;
	switch (rs.state) {
	case ROOT_DIRECT:      rlabel = "Root: Active (uid 0)"; rcol = C_GOOD; rtip = "Running directly as root."; break;
	case ROOT_NOPASSWD:    rlabel = "Root: Ready (sudo)";   rcol = C_GOOD; rtip = "Passwordless sudo is active. Click to inspect root & sudoers settings."; break;
	case ROOT_UNLOCKED:    rlabel = "Root: Unlocked · Lock";rcol = C_GOOD; rtip = "Administrator session is unlocked (auto-locks after 10 min idle). Click to lock now."; break;
	case ROOT_UNLOCKING:   rlabel = "Root: Unlocking…";     rcol = C_WARN; rtip = "Authenticating administrator session…"; break;
	case ROOT_LOCKED:      rlabel = "Root: Locked · Unlock";rcol = C_WARN; rtip = "Click to unlock administrator access once for this session."; break;
	case ROOT_UNAVAILABLE: rlabel = "Root: Unavailable";    rcol = C_BAD;  rtip = "sudo or root helper is unavailable. Click to view diagnostics."; break;
	default: break;
	}
	double px = 10 * S, py = H - 56 * S, pw = sw - 20 * S, ph = 28 * S;
	ui.root_pill_id = add_hit_ex(px, py, pw, ph, H_BUTTON, rtip, true, NULL);
	rect(px, py, pw, ph, is_hovered(ui.root_pill_id) ? C_HOVER : C_SURFACE);
	frame_rect(px, py, pw, ph, rcol, 1.3);
	rect(px + 8 * S, py + (ph - 9 * S) / 2, 9 * S, 9 * S, rcol);
	text(px + 23 * S, py + (ph - 12 * S * 1.25) / 2, rlabel, 12 * S, true, C_INK, pw - 28 * S);
	focus_ring(px, py, pw, ph, ui.root_pill_id);
	if (ui.clicked == ui.root_pill_id) {
		ui.clicked = -1;
		if (rs.state == ROOT_UNLOCKED) root_session_lock("Administrator access locked");
		else if (rs.state == ROOT_LOCKED || rs.state == ROOT_UNKNOWN) open_password_modal(NULL, NULL);
		else { ui.page = PG_USERS; ui.focus = -1; refresh_page(true); }
	}
	const char *busy_lbl = active_action_label();
	if (busy_lbl) {
		char working[128]; snprintf(working, sizeof(working), "Working: %s…", busy_lbl);
		text(12 * S, H - 22 * S, working, 11 * S, true, C_WARN, sw - 22 * S);
	} else {
		text(12 * S, H - 22 * S, "Ctrl+K Search · F5 Refresh", 10 * S, false, C_MUTED, sw - 22 * S);
	}

	// Content (scrolled, clipped)
	double top = 0, left = sw + 32 * S;
	ui.view_top = top; ui.view_h = H;
	cairo_save(cr);
	cairo_rectangle(cr, sw, 0, W - sw, H); cairo_clip(cr);
	double scroll = ui.scroll[ui.page];
	ui.cx = left; ui.cw = fmin(W - left - 36 * S, 920 * S); ui.cy = 24 * S - scroll; ui.in_row = false;
	double hdr_y = ui.cy;
	double title_w = 0;
	double title_h = text_ex(ui.cx, ui.cy, page_names[ui.page], 26 * S, true, false, C_INK, ui.cw - 140 * S, false, &title_w);
	/* Right-aligned compact refresh button on header row */
	double rbw = text_w("Refresh", 12.5 * S, false) + 22 * S, rbh = 28 * S;
	double rbx = ui.cx + ui.cw - rbw, rby = hdr_y + 3 * S;
	int ref_id = add_hit_tip(rbx, rby, rbw, rbh, H_BUTTON, "Reload current page data (F5 or Ctrl+R)");
	rect(rbx, rby, rbw, rbh, is_hovered(ref_id) ? C_HOVER : C_SURFACE);
	frame_rect(rbx, rby, rbw, rbh, C_LINE, 1.2);
	text(rbx + 11 * S, rby + (rbh - 12.5 * S * 1.25) / 2, "Refresh", 12.5 * S, false, C_INK, 0);
	focus_ring(rbx, rby, rbw, rbh, ref_id);
	if (ui.clicked == ref_id) { ui.clicked = -1; load(T_ROOT, P_USER, 1, "root-status"); refresh_page(true); }
	ui.cy = hdr_y + title_h + 8 * S;
	switch (ui.page) {
	case PG_NETWORK: page_network(); break;
	case PG_DISPLAY: page_display(); break;
	case PG_APPEARANCE: page_appearance(); break;
	case PG_KEYBOARD: page_keyboard(); break;
	case PG_SOUND: page_sound(); break;
	case PG_POWER: page_power(); break;
	case PG_PRIVACY: page_privacy(); break;
	case PG_FIREWALL: page_firewall(); break;
	case PG_SERVICES: page_services(); break;
	case PG_USERS: page_users(); break;
	case PG_UPDATES: page_updates(); break;
	case PG_SYSTEM: page_system(); break;
	case PG_KERNEL: page_kernel(); break;
	case PG_LOWLEVEL: page_lowlevel(); break;
	case PG_POINTER: page_pointer(); break;
	case PG_BUS: page_bus(); break;
	case PG_ADVANCED: page_advanced(); break;
	default: break;
	}
	if (ui.page_dirty) badge(ui.cx + title_w + 14 * S, hdr_y + 7 * S, "UNSAVED", C_WARN);
	flow_newline();
	ui.content_h = ui.cy + scroll + 48 * S;
	cairo_restore(cr);
	double max_scroll = fmax(0, ui.content_h - H);
	if (ui.scroll[ui.page] > max_scroll) { ui.scroll[ui.page] = max_scroll; request_redraw(); }
	if (max_scroll > 0) { // interactive content scrollbar
		double th = fmax(32 * S, H * H / ui.content_h);
		double ty = (H - th) * ui.scroll[ui.page] / max_scroll;
		bool sb_hot = ui.scroll_drag || ui.sb_hover;
		double barw = sb_hot ? 6 * S : 3.5 * S;
		rect(W - barw - 3 * S, ty, barw, th, sb_hot ? C_MUTED : C_LINE);
	}
	// Toast (color-coded by severity, click to dismiss)
	ui.toast_w = 0;
	if (ui.toast[0] && now_s() < ui.toast_until) {
		double tw = fmin(text_w(ui.toast, 14 * S, false) + 40 * S, W - sw - 40 * S), th = 42 * S;
		double tx = sw + (W - sw - tw) / 2, ty = H - th - 18 * S;
		ui.toast_x = tx; ui.toast_y = ty; ui.toast_w = tw; ui.toast_h = th;
		const double *accent = ui.toast_kind == TOAST_OK ? C_GOOD : ui.toast_kind == TOAST_ERR ? C_BAD : C_LINE;
		rect(tx, ty, tw, th, C_INK);
		rect(tx, ty, 5 * S, th, accent);
		frame_rect(tx, ty, tw, th, accent, 1);
		text(tx + 18 * S, ty + (th - 14 * S * 1.25) / 2, ui.toast, 14 * S, false, C_WHITE3, tw - 30 * S);
	}
	if (modal.kind != M_NONE) draw_modal(W, H);
	draw_tooltip(W, H);
	ui.clicked = ui.submit = ui.released = -1; ui.key_step = 0;
	if (ui.layout) { g_object_unref(ui.layout); ui.layout = NULL; }
}

static void redraw(void) {
	if (!g.configured || g.closed || !g.surface) return;
	struct buffer *b = get_buffer();
	if (!b) return; // both busy; the release will trigger another frame
	if (g.compositor && (g.opaque_w != g.w || g.opaque_h != g.h)) {
		struct wl_region *opaque = wl_compositor_create_region(g.compositor);
		if (opaque) {
			wl_region_add(opaque, 0, 0, g.w, g.h);
			wl_surface_set_opaque_region(g.surface, opaque);
			wl_region_destroy(opaque);
			g.opaque_w = g.w; g.opaque_h = g.h;
		}
	}
	cairo_t *cr = cairo_create(b->cs);
	if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
		cairo_destroy(cr);
		return;
	}
	g.dirty = false;
	draw(cr, g.w, g.h);
	// A click consumed by a widget changes state drawn earlier in this frame: draw once more.
	if (g.dirty) { g.dirty = false; draw(cr, g.w, g.h); }
	cairo_destroy(cr);
	cairo_surface_flush(b->cs);
	wl_surface_attach(g.surface, b->wb, 0, 0);
	wl_surface_damage_buffer(g.surface, 0, 0, g.w, g.h);
	wl_surface_commit(g.surface);
	b->busy = true;
}

// ------------------------------------------------------------------ input

static struct hit *hit_at(double x, double y) {
	double sw = sidebar_w();
	for (int i = ui.nhits - 1; i >= 0; i--) {
		struct hit *h = &ui.hits[i];
		if (modal.kind != M_NONE && h->id < ui.modal_first) continue;
		if (modal.kind == M_NONE && h->kind == H_SIDEBAR && (y < 74 * S || y >= g.h - 68 * S)) continue;
		if (modal.kind == M_NONE && h->kind != H_SIDEBAR && !h->in_sidebar && (x < sw || y < 0 || y >= g.h)) continue;
		if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) return h;
	}
	return NULL;
}
static void update_hover(void) {
	ui.pointer_inside = true;
	struct hit *hit = hit_at(g.px, g.py);
	int wid = hit ? hit->id : -1;
	int tid = hit && hit->tip && *hit->tip ? hit->id : -1;
	bool sbh = modal.kind == M_NONE && ui.content_h > g.h && g.px >= g.w - 14 * S && g.px <= g.w;
	if (wid != ui.hover_widget || tid != ui.hover_id || sbh != ui.sb_hover) {
		ui.hover_widget = wid;
		ui.hover_id = tid;
		ui.sb_hover = sbh;
		request_redraw();
	}
}
static void focus_move(int dir) {
	int best = -1;
	int lo = modal.kind != M_NONE ? ui.modal_first : 1;
	int ids[MAXHITS], n = 0;
	for (int i = 0; i < ui.nhits; i++)
		if (ui.hits[i].id >= lo) ids[n++] = ui.hits[i].id;
	if (!n) return;
	// hits are recorded in id order
	int cur = -1;
	for (int i = 0; i < n; i++) if (ids[i] == ui.focus) cur = i;
	best = cur < 0 ? (dir > 0 ? 0 : n - 1) : (cur + dir + n) % n;
	ui.focus = ids[best]; ui.focus_visible = true;
	// keep the focused widget in view
	for (int i = 0; i < ui.nhits; i++) if (ui.hits[i].id == ui.focus && ui.hits[i].kind != H_SIDEBAR && !ui.hits[i].in_sidebar && modal.kind == M_NONE) {
		struct hit *h = &ui.hits[i];
		if (h->y < 0) ui.scroll[ui.page] += h->y - 20 * S;
		else if (h->y + h->h > g.h) ui.scroll[ui.page] += h->y + h->h - g.h + 20 * S;
		if (ui.scroll[ui.page] < 0) ui.scroll[ui.page] = 0;
	}
}
static struct hit *focused_hit(void) {
	for (int i = 0; i < ui.nhits; i++) if (ui.hits[i].id == ui.focus) return &ui.hits[i];
	return NULL;
}
static void erase_word_at(struct field *f) {
	field_sync(f);
	int pos = f->cursor, end = pos;
	while (pos > 0 && f->buf[pos - 1] == ' ') pos--;
	while (pos > 0 && f->buf[pos - 1] != ' ') pos = utf8_prev(f->buf, pos);
	memmove(f->buf + pos, f->buf + end, strlen(f->buf + end) + 1);
	f->cursor = pos; f->select_all = false; f->tracked_hash = field_hash(f->buf);
}
static int word_left(const char *s, int pos) {
	while (pos > 0 && s[pos - 1] == ' ') pos--;
	while (pos > 0 && s[pos - 1] != ' ') pos = utf8_prev(s, pos);
	return pos;
}
static int word_right(const char *s, int pos) {
	int len = (int)strlen(s);
	while (pos < len && s[pos] != ' ') pos = utf8_next(s, pos);
	while (pos < len && s[pos] == ' ') pos++;
	return pos;
}
static void key_press(xkb_keysym_t sym, const char *utf8, bool ctrl, bool shift) {
	struct hit *fh = focused_hit();
	bool in_field = fh && fh->kind == H_FIELD && ui.edit;
	if (sym == XKB_KEY_Escape) {
		if (modal.kind != M_NONE) {
			if (modal.kind == M_PASSWORD && rs.state == ROOT_UNLOCKING) root_session_lock(NULL);
			explicit_bzero(modal.a.buf, sizeof(modal.a.buf)); explicit_bzero(modal.b.buf, sizeof(modal.b.buf));
			explicit_bzero(&modal.pending, sizeof(modal.pending));
			modal.err[0] = 0; modal.kind = M_NONE; ui.focus = -1;
		} else if (ui.global_search.buf[0] && ui.focus == ui.global_search_id) {
			field_set(&ui.global_search, "");
		} else if (ui.focus >= 0) ui.focus = -1;
		else g.closed = true;
	} else if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) focus_move(shift || sym == XKB_KEY_ISO_Left_Tab ? -1 : 1);
	else if (modal.kind == M_NONE && ((ctrl && (sym == XKB_KEY_k || sym == XKB_KEY_K)) || (!in_field && sym == XKB_KEY_slash))) {
		if (ui.global_search_id > 0) { ui.focus = ui.global_search_id; ui.focus_visible = false; ui.global_search.select_all = true; }
	} else if (modal.kind == M_NONE && (sym == XKB_KEY_F5 || (ctrl && (sym == XKB_KEY_r || sym == XKB_KEY_R)))) {
		load(T_ROOT, P_USER, 1, "root-status"); refresh_page(true);
	} else if (modal.kind == M_NONE && ctrl && (sym == XKB_KEY_Page_Down || sym == XKB_KEY_Page_Up)) {
		ui.page = (ui.page + (sym == XKB_KEY_Page_Down ? 1 : PG_COUNT - 1)) % PG_COUNT; ui.focus = -1; refresh_page(false);
	} else if (modal.kind == M_NONE && (sym == XKB_KEY_Page_Down || sym == XKB_KEY_Page_Up)) {
		ui.scroll[ui.page] += (sym == XKB_KEY_Page_Down ? 1 : -1) * g.h * .8;
		if (ui.scroll[ui.page] < 0) ui.scroll[ui.page] = 0;
	} else if (in_field) {
		struct field *f = ui.edit;
		field_sync(f);
		int len = (int)strlen(f->buf);
		if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) ui.submit = ui.focus;
		else if (sym == XKB_KEY_Left) {
			f->cursor = ctrl ? word_left(f->buf, f->cursor) : utf8_prev(f->buf, f->cursor);
			f->select_all = false;
		} else if (sym == XKB_KEY_Right) {
			f->cursor = ctrl ? word_right(f->buf, f->cursor) : utf8_next(f->buf, f->cursor);
			f->select_all = false;
		} else if (sym == XKB_KEY_Home) {
			f->cursor = 0; f->select_all = false;
		} else if (sym == XKB_KEY_End || (ctrl && (sym == XKB_KEY_e || sym == XKB_KEY_E))) {
			f->cursor = len; f->select_all = false;
		} else if (ctrl && (sym == XKB_KEY_a || sym == XKB_KEY_A)) {
			f->select_all = (len > 0); f->cursor = len;
		} else if (sym == XKB_KEY_BackSpace) {
			if (ctrl || f->select_all) { field_set(f, ""); }
			else if (f->cursor > 0) {
				int prev = utf8_prev(f->buf, f->cursor);
				memmove(f->buf + prev, f->buf + f->cursor, (size_t)(len - f->cursor + 1));
				f->cursor = prev;
				f->tracked_hash = field_hash(f->buf);
			}
		} else if (sym == XKB_KEY_Delete) {
			if (f->select_all || f->cursor >= len) { field_set(f, ""); }
			else {
				int next = utf8_next(f->buf, f->cursor);
				memmove(f->buf + f->cursor, f->buf + next, (size_t)(len - next + 1));
				f->tracked_hash = field_hash(f->buf);
			}
		} else if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
			field_set(f, "");
		} else if (ctrl && (sym == XKB_KEY_w || sym == XKB_KEY_W)) {
			if (f->select_all) field_set(f, "");
			else erase_word_at(f);
		} else if (utf8 && (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7f && !ctrl) {
			if (f->select_all) { field_set(f, ""); len = 0; }
			size_t add = strlen(utf8);
			if ((size_t)len + add < sizeof(f->buf)) {
				memmove(f->buf + f->cursor + add, f->buf + f->cursor, (size_t)(len - f->cursor + 1));
				memcpy(f->buf + f->cursor, utf8, add);
				f->cursor += (int)add;
				f->tracked_hash = field_hash(f->buf);
			}
		}
	} else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) {
		if (fh) ui.clicked = ui.focus;
	} else if (fh && fh->kind == H_SLIDER && (sym == XKB_KEY_Left || sym == XKB_KEY_Right)) {
		ui.key_step = sym == XKB_KEY_Right ? 1 : -1;
	} else if (sym == XKB_KEY_Up || sym == XKB_KEY_Down) {
		if (modal.kind != M_NONE || (fh && fh->kind != H_SIDEBAR)) focus_move(sym == XKB_KEY_Down ? 1 : -1);
		else { ui.page = (ui.page + (sym == XKB_KEY_Down ? 1 : PG_COUNT - 1)) % PG_COUNT; refresh_page(false);
			ui.focus = ui.page + 1; ui.focus_visible = true; }
	}
	request_redraw();
}

static void stop_repeat(void);
static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
	char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED) return;
	struct xkb_keymap *km = xkb_keymap_new_from_string(g.xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!km) return;
	stop_repeat();
	if (g.compose) xkb_compose_state_reset(g.compose);
	if (g.xstate) xkb_state_unref(g.xstate);
	if (g.keymap) xkb_keymap_unref(g.keymap);
	g.keymap = km; g.xstate = xkb_state_new(km);
}
static void kb_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {}
static void stop_repeat(void) {
	g.repeat_key = 0;
	struct itimerspec off = {0};
	if (g.repeat_fd >= 0) timerfd_settime(g.repeat_fd, 0, &off, NULL);
}
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
	stop_repeat();
	if (g.compose) xkb_compose_state_reset(g.compose);
}
static void handle_key(uint32_t key) {
	if (!g.xstate) return;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(g.xstate, key + 8);
	char utf8[64] = "";
	xkb_state_key_get_utf8(g.xstate, key + 8, utf8, sizeof(utf8));
	bool ctrl = xkb_state_mod_name_is_active(g.xstate, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
	bool shift = xkb_state_mod_name_is_active(g.xstate, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
	struct hit *field = focused_hit();
	if (field && field->kind == H_FIELD && !ctrl && sym != XKB_KEY_Tab && sym != XKB_KEY_ISO_Left_Tab &&
	    sym != XKB_KEY_Escape && sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter &&
	    sym != XKB_KEY_BackSpace && sym != XKB_KEY_Delete) {
		if (wc_compose_key(g.compose, sym, utf8, sizeof(utf8))) {
			if (!utf8[0]) { request_redraw(); return; }
			sym = XKB_KEY_NoSymbol;
		}
	} else if (g.compose) xkb_compose_state_reset(g.compose);
	key_press(sym, utf8, ctrl, shift);
}
static void kb_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
	if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		stop_repeat();
		handle_key(key);
		if (g.compose && xkb_compose_state_get_status(g.compose) == XKB_COMPOSE_COMPOSING) return;
		if (g.keymap && xkb_keymap_key_repeats(g.keymap, key + 8) && g.repeat_rate > 0 && g.repeat_fd >= 0) {
			g.repeat_key = key;
			int delay = g.repeat_delay > 0 ? g.repeat_delay : 1;
			int rate = g.repeat_rate > 100 ? 100 : g.repeat_rate;
			struct itimerspec its = {
				.it_value = { delay / 1000, (delay % 1000) * 1000000L },
				.it_interval = { 0, 1000000000L / rate },
			};
			timerfd_settime(g.repeat_fd, 0, &its, NULL);
		}
	} else if (key == g.repeat_key) stop_repeat();
}
static void kb_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
	if (g.xstate) xkb_state_update_mask(g.xstate, dep, lat, lock, 0, 0, group);
}
static void kb_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) { g.repeat_rate = rate; g.repeat_delay = delay; stop_repeat(); }
static const struct wl_keyboard_listener kb_listener = { kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_repeat };

static void set_cursor(uint32_t serial) {
	if (!g.cursor_theme || !g.cursor_surface) return;
	if (!g.cursor_ready) {
		struct wl_cursor *c = wl_cursor_theme_get_cursor(g.cursor_theme, "left_ptr");
		if (!c) c = wl_cursor_theme_get_cursor(g.cursor_theme, "default");
		if (!c || !c->image_count) return;
		struct wl_cursor_image *img = c->images[0];
		wl_surface_attach(g.cursor_surface, wl_cursor_image_get_buffer(img), 0, 0);
		wl_surface_damage_buffer(g.cursor_surface, 0, 0, img->width, img->height);
		wl_surface_commit(g.cursor_surface);
		g.cursor_hx = (int)img->hotspot_x; g.cursor_hy = (int)img->hotspot_y;
		g.cursor_ready = true;
	}
	wl_pointer_set_cursor(g.ptr, serial, g.cursor_surface, g.cursor_hx, g.cursor_hy);
}
static void ptr_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
	g.px = wl_fixed_to_double(x); g.py = wl_fixed_to_double(y); set_cursor(serial); update_hover();
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
	if (ui.pointer_inside || ui.hover_id != -1 || ui.hover_widget != -1 || ui.sb_hover) request_redraw();
	ui.pointer_inside = false;
	ui.hover_id = -1;
	ui.hover_widget = -1;
	ui.sb_hover = false;
}
static void scroll_from_pointer_y(double py) {
	double max_scroll = fmax(0, ui.content_h - g.h);
	if (max_scroll <= 0) return;
	double th = fmax(32 * S, g.h * g.h / ui.content_h);
	double track = fmax(1, g.h - th);
	double t = (py - th / 2) / track;
	if (t < 0) t = 0;
	if (t > 1) t = 1;
	ui.scroll[ui.page] = t * max_scroll;
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
	g.px = wl_fixed_to_double(x); g.py = wl_fixed_to_double(y);
	update_hover();
	if (ui.scroll_drag) { scroll_from_pointer_y(g.py); request_redraw(); }
	else if (ui.active >= 0) { ui.drag_x = g.px; request_redraw(); }
}
static void ptr_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
	if (button != BTN_LEFT) return;
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		stop_repeat();
		if (g.compose) xkb_compose_state_reset(g.compose);
		if (ui.toast_w > 0 && modal.kind == M_NONE &&
		    g.px >= ui.toast_x && g.px <= ui.toast_x + ui.toast_w &&
		    g.py >= ui.toast_y && g.py <= ui.toast_y + ui.toast_h) {
			ui.toast[0] = 0; ui.toast_until = 0; request_redraw(); return;
		}
		if (modal.kind == M_NONE && ui.content_h > g.h && g.px >= g.w - 14 * S && g.px <= g.w) {
			ui.scroll_drag = true;
			scroll_from_pointer_y(g.py);
			request_redraw();
			return;
		}
		struct hit *h = hit_at(g.px, g.py);
		ui.focus_visible = false;
		if (!h) { ui.focus = -1; request_redraw(); return; }
		ui.focus = h->id;
		if (h->kind == H_SLIDER) { ui.active = h->id; ui.drag_x = g.px; }
		else if (h->kind == H_FIELD && h->field_ref) {
			h->field_ref->select_all = false;
			h->field_ref->cursor = (int)strlen(h->field_ref->buf);
			h->field_ref->cursor_init = true;
		} else if (h->kind != H_FIELD) ui.clicked = h->id;
	} else {
		if (ui.scroll_drag) ui.scroll_drag = false;
		if (ui.active >= 0) { ui.released = ui.active; ui.active = -1; }
	}
	request_redraw();
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value) {
	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL || modal.kind != M_NONE) return;
	if (g.px < sidebar_w()) ui.sidebar_scroll += wl_fixed_to_double(value) * 3;
	else ui.scroll[ui.page] += wl_fixed_to_double(value) * 3;
	if (ui.scroll[ui.page] < 0) ui.scroll[ui.page] = 0;
	request_redraw();
}
static void ptr_frame(void *d, struct wl_pointer *p) {}
static void ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s) {}
static void ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {}
static void ptr_axis_value120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {}
static void ptr_axis_direction(void *d, struct wl_pointer *p, uint32_t a, uint32_t dir) {}
static const struct wl_pointer_listener ptr_listener = { ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis,
	ptr_frame, ptr_axis_source, ptr_axis_stop, ptr_axis_discrete, ptr_axis_value120, ptr_axis_direction };

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !g.kbd) { g.kbd = wl_seat_get_keyboard(s); wl_keyboard_add_listener(g.kbd, &kb_listener, NULL); }
	else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && g.kbd) {
		stop_repeat(); if (g.compose) xkb_compose_state_reset(g.compose);
		wl_keyboard_destroy(g.kbd); g.kbd = NULL;
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g.ptr) { g.ptr = wl_seat_get_pointer(s); wl_pointer_add_listener(g.ptr, &ptr_listener, NULL); }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) {}
static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial) { xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener wm_listener = { wm_ping };
static void xsurf_configure(void *d, struct xdg_surface *s, uint32_t serial) {
	xdg_surface_ack_configure(s, serial);
	if (g.pending_w > 0 && g.pending_h > 0) { g.w = g.pending_w; g.h = g.pending_h; }
	g.configured = true; request_redraw();
}
static const struct xdg_surface_listener xsurf_listener = { xsurf_configure };
static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) { g.pending_w = w; g.pending_h = h; }
static void top_close(void *d, struct xdg_toplevel *t) { g.closed = true; }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) {}
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) {}
static const struct xdg_toplevel_listener top_listener = { top_configure, top_close, top_bounds, top_caps };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
	if (!strcmp(iface, "ext_session_lock_manager_v1")) g.session_lock_available = true;
	if (!strcmp(iface, wl_compositor_interface.name)) g.compositor = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wl_shm_interface.name)) g.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) { g.wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, ver < 3 ? ver : 3); xdg_wm_base_add_listener(g.wm_base, &wm_listener, NULL); }
	else if (!g.render_only && !strcmp(iface, wl_seat_interface.name) && !g.seat) { g.seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5); wl_seat_add_listener(g.seat, &seat_listener, NULL); }
	else if (!strcmp(iface, zwlr_output_manager_v1_interface.name)) {
		om.mgr = wl_registry_bind(r, name, &zwlr_output_manager_v1_interface, ver < 4 ? ver : 4);
		zwlr_output_manager_v1_add_listener(om.mgr, &mgr_listener, NULL);
	}
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

// ------------------------------------------------------------------ main

static int page_from_name(const char *n) {
	for (int i = 0; i < PG_COUNT; i++) if (!strcasecmp(n, page_keys[i])) return i;
	if (!strcasecmp(n, "sysctl") || !strcasecmp(n, "grub") || !strcasecmp(n, "boot") || !strcasecmp(n, "hardware")) return PG_KERNEL;
	if (!strcasecmp(n, "limits") || !strcasecmp(n, "logind") || !strcasecmp(n, "journald") || !strcasecmp(n, "hosts")) return PG_LOWLEVEL;
	if (!strcasecmp(n, "root") || !strcasecmp(n, "sudo")) return PG_USERS;
	return -1;
}
static bool any_job(void) {
	if (rs.state == ROOT_UNLOCKING || rs.has_active || rs.q_count > 0) return true;
	for (int i = 0; i < MAXJOBS; i++) if (jobs[i].used) return true;
	return false;
}
static void pump_jobs(int timeout_ms) {
	struct pollfd fds[MAXJOBS * 2 + 2]; struct job *owner[MAXJOBS * 2 + 2]; int n = 0;
	int rs_start = -1;
	if (rs.out_fd >= 0 || rs.err_fd >= 0) {
		rs_start = n;
		if (rs.out_fd >= 0) { fds[n] = (struct pollfd){rs.out_fd, POLLIN, 0}; owner[n++] = NULL; }
		if (rs.err_fd >= 0) { fds[n] = (struct pollfd){rs.err_fd, POLLIN, 0}; owner[n++] = NULL; }
	}
	for (int i = 0; i < MAXJOBS; i++) {
		if (!jobs[i].used) continue;
		if (jobs[i].out >= 0) { fds[n] = (struct pollfd){jobs[i].out, POLLIN, 0}; owner[n++] = &jobs[i]; }
		if (jobs[i].err >= 0) { fds[n] = (struct pollfd){jobs[i].err, POLLIN, 0}; owner[n++] = &jobs[i]; }
	}
	if (n && poll(fds, n, timeout_ms) > 0) {
		for (int i = 0; i < n; i++) {
			if (!fds[i].revents) continue;
			if (owner[i]) { if (owner[i]->used) job_read(owner[i]); }
			else if (rs_start >= 0) root_session_read();
		}
	} else if (!n && any_job() && timeout_ms > 0) {
		poll(NULL, 0, timeout_ms < 5 ? timeout_ms : 5);
	}
	if (rs.state == ROOT_UNLOCKING || rs.state == ROOT_UNLOCKED) root_session_read();
	for (int i = 0; i < MAXJOBS; i++) if (jobs[i].used) job_read(&jobs[i]);
}

static void cleanup_settings(void) {
	root_session_lock(NULL);
	explicit_bzero(g_password, sizeof(g_password));
	g_have_password = false;
	explicit_bzero(modal.a.buf, sizeof(modal.a.buf));
	explicit_bzero(modal.b.buf, sizeof(modal.b.buf));
	explicit_bzero(&modal.pending, sizeof(modal.pending));
	stop_repeat();
	if (g.repeat_fd >= 0) { close(g.repeat_fd); g.repeat_fd = -1; }
	for (int i = 0; i < MAXJOBS; i++) {
		if (!jobs[i].used) continue;
		if (jobs[i].out >= 0) close(jobs[i].out);
		if (jobs[i].err >= 0) close(jobs[i].err);
		if (jobs[i].pid > 0 && !jobs[i].reaped) {
			kill(jobs[i].pid, SIGTERM);
			waitpid(jobs[i].pid, NULL, WNOHANG);
		}
		free(jobs[i].obuf);
		memset(&jobs[i], 0, sizeof(jobs[i]));
	}
	for (int i = 0; i < T_COUNT; i++) {
		free(tables[i].data);
		free(tables[i].rows);
		tables[i].data = NULL; tables[i].rows = NULL; tables[i].n = 0;
	}
	fonts_free();
	pref_metas_free();
	free(st.grub_raw); st.grub_raw = NULL;
	free(st.logind_raw); st.logind_raw = NULL;
	free(st.journald_raw); st.journald_raw = NULL;
	free(st.lim_raw); st.lim_raw = NULL;
	for (int i = 0; i < 2; i++) {
		if (g.bufs[i].cs) cairo_surface_destroy(g.bufs[i].cs);
		if (g.bufs[i].wb) wl_buffer_destroy(g.bufs[i].wb);
		if (g.bufs[i].data) munmap(g.bufs[i].data, (size_t)g.bufs[i].w * g.bufs[i].h * 4);
		memset(&g.bufs[i], 0, sizeof(g.bufs[i]));
	}
	for (int i = 0; i < om.n; i++) {
		for (int k = 0; k < om.heads[i].nmodes; k++)
			if (om.heads[i].modes[k].m) { zwlr_output_mode_v1_destroy(om.heads[i].modes[k].m); om.heads[i].modes[k].m = NULL; }
		if (om.heads[i].h) { zwlr_output_head_v1_destroy(om.heads[i].h); om.heads[i].h = NULL; }
	}
	om.n = 0;
	if (om.pending_config) { zwlr_output_configuration_v1_destroy(om.pending_config); om.pending_config = NULL; }
	if (om.mgr) { zwlr_output_manager_v1_destroy(om.mgr); om.mgr = NULL; }
	if (g.cursor_surface) { wl_surface_destroy(g.cursor_surface); g.cursor_surface = NULL; }
	if (g.cursor_theme) { wl_cursor_theme_destroy(g.cursor_theme); g.cursor_theme = NULL; }
	if (g.top) { xdg_toplevel_destroy(g.top); g.top = NULL; }
	if (g.xsurf) { xdg_surface_destroy(g.xsurf); g.xsurf = NULL; }
	if (g.surface) { wl_surface_destroy(g.surface); g.surface = NULL; }
	if (g.kbd) { wl_keyboard_destroy(g.kbd); g.kbd = NULL; }
	if (g.ptr) { wl_pointer_destroy(g.ptr); g.ptr = NULL; }
	if (g.seat) { wl_seat_destroy(g.seat); g.seat = NULL; }
	if (g.wm_base) { xdg_wm_base_destroy(g.wm_base); g.wm_base = NULL; }
	if (g.shm) { wl_shm_destroy(g.shm); g.shm = NULL; }
	if (g.compositor) { wl_compositor_destroy(g.compositor); g.compositor = NULL; }
	if (g.registry) { wl_registry_destroy(g.registry); g.registry = NULL; }
	if (g.compose) { xkb_compose_state_unref(g.compose); g.compose = NULL; }
	if (g.xstate) { xkb_state_unref(g.xstate); g.xstate = NULL; }
	if (g.keymap) { xkb_keymap_unref(g.keymap); g.keymap = NULL; }
	if (g.xkb) { xkb_context_unref(g.xkb); g.xkb = NULL; }
	if (g.display) { wl_display_disconnect(g.display); g.display = NULL; }
}

struct settings_file_stamp { bool known, exists; dev_t dev; ino_t ino; off_t size; struct timespec mtim; };
static bool settings_stamp_changed(const char *path, struct settings_file_stamp *sp) {
	struct stat st;
	bool exists = path && path[0] && stat(path, &st) == 0;
	bool changed = !sp->known || exists != sp->exists ||
		(exists && (st.st_dev != sp->dev || st.st_ino != sp->ino || st.st_size != sp->size ||
		            st.st_mtim.tv_sec != sp->mtim.tv_sec || st.st_mtim.tv_nsec != sp->mtim.tv_nsec));
	sp->known = true; sp->exists = exists;
	if (exists) { sp->dev = st.st_dev; sp->ino = st.st_ino; sp->size = st.st_size; sp->mtim = st.st_mtim; }
	return changed;
}
static bool poll_external_settings(void) {
	static struct settings_file_stamp stamps[3];
	char user_cfg[512], acc_path[512];
	user_config_path(user_cfg, sizeof(user_cfg));
	state_path(acc_path, sizeof(acc_path), "accessibility.json");
	bool cfg_dirty = settings_stamp_changed(user_cfg, &stamps[0]);
	cfg_dirty |= settings_stamp_changed("/etc/whitecube/config", &stamps[1]);
	cfg_dirty |= wc_prefs_changed();
	if (cfg_dirty) cfg_load();
	bool acc_dirty = false;
	if (ui.active < 0) {
		acc_dirty = settings_stamp_changed(acc_path, &stamps[2]);
		if (acc_dirty) { acc_load(); S = acc.ui_scale / 100.0; }
	}
	return cfg_dirty || acc_dirty;
}

static void settings_usage(FILE *out) {
	fprintf(out, "usage: cube-settings [--help] [--version] [--page NAME] [--section overview|desktop|activity|devices|browser] | [--section NAME] --render NAME FILE.png [WxH]\npages:");
	for (int k = 0; k < PG_COUNT; k++) fprintf(out, " %s", page_keys[k]);
	fprintf(out, "\n");
}

// Draw one page to a PNG without a window: lets layouts be checked headless.
static int render_png(int page, const char *path, int W, int H) {
	g.render_only = true;
	if (getenv("WAYLAND_DISPLAY") && (g.display = wl_display_connect(NULL))) {
		g.registry = wl_display_get_registry(g.display);
		if (g.registry) {
			wl_registry_add_listener(g.registry, &reg_listener, NULL);
			wl_display_roundtrip(g.display); wl_display_roundtrip(g.display);
		}
	}
	ui.page = page;
	load(T_ROOT, P_USER, 1, "root-status");
	refresh_page(true);
	if (page == PG_NETWORK) { st.scanned = false; }
	double deadline = now_s() + 25;
	while (any_job() && now_s() < deadline) pump_jobs(200);
	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
	cairo_t *cr = cairo_create(cs);
	if (cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
		cairo_destroy(cr); cairo_surface_destroy(cs);
		cleanup_settings();
		fprintf(stderr, "cube-settings: cannot allocate render surface\n");
		return 1;
	}
	g.h = H;
	g.dirty = false;
	draw(cr, W, H); // first pass loads anything the page asks for (variants, ...)
	bool spawned_jobs = any_job();
	while (any_job() && now_s() < deadline) pump_jobs(200);
	if (spawned_jobs || g.dirty) { g.dirty = false; draw(cr, W, H); }
	cairo_status_t cr_status = cairo_status(cr);
	cairo_destroy(cr);
	cairo_status_t s = cr_status == CAIRO_STATUS_SUCCESS ? cairo_surface_write_to_png(cs, path) : cr_status;
	cairo_surface_destroy(cs);
	cleanup_settings();
	if (s != CAIRO_STATUS_SUCCESS) { fprintf(stderr, "cube-settings: cannot write %s\n", path); return 1; }
	return 0;
}

int main(int argc, char **argv) {
	setlocale(LC_CTYPE, "");
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_DFL);
	find_privacy_helper();
	find_user_helper();
	if (geteuid() == 0) rs.state = ROOT_DIRECT;
	char exe[PATH_MAX]; ssize_t exe_n = readlink("/proc/self/exe", exe, sizeof(exe)-1);
	if (exe_n > 0) {
		exe[exe_n] = 0; char *parent = g_path_get_dirname(exe);
		snprintf(preferences_helper, sizeof(preferences_helper), "%s/cube-preferences", parent);
		if (access(preferences_helper, X_OK)) snprintf(preferences_helper, sizeof(preferences_helper), "%s/../cube-preferences", parent);
		g_free(parent);
	}
	if (access(preferences_helper, X_OK)) snprintf(preferences_helper, sizeof(preferences_helper), "%s/.local/bin/cube-preferences", home_dir());
	cfg_load(); acc_load();
	S = acc.ui_scale / 100.0;
	int start_page = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			settings_usage(stdout);
			return 0;
		} else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
			printf("cube-settings %s\n", WHITECUBE_VERSION);
			return 0;
		} else if (!strcmp(argv[i], "--section") && i + 1 < argc) {
			const char *section = argv[++i]; bool found = false;
			static const char *const ksec[] = {"sysctl", "cpu", "modules", "boot"};
			static const char *const lsec[] = {"logind", "journald", "limits", "hosts"};
			for (int j = 0; j < 5; j++) if (!strcmp(section, privacy_section_keys[j])) { ui.privacy_section = j; found = true; }
			for (int j = 0; j < 4; j++) if (!strcmp(section, ksec[j])) { ui.kernel_section = j; found = true; }
			for (int j = 0; j < 4; j++) if (!strcmp(section, lsec[j])) { ui.lowlevel_section = j; found = true; }
			if (!found) { fprintf(stderr, "unknown section %s\n", section); return 2; }
		}
		else if (!strcmp(argv[i], "--page") && i + 1 < argc) { int p = page_from_name(argv[++i]); if (p >= 0) start_page = p; else { fprintf(stderr, "unknown page %s\n", argv[i]); return 2; } }
		else if (!strcmp(argv[i], "--render") && i + 2 < argc) {
			int p = page_from_name(argv[i + 1]);
			if (p < 0) { fprintf(stderr, "unknown page %s\n", argv[i + 1]); return 2; }
			int W = 1100, H = 900;
			if (i + 3 < argc && sscanf(argv[i + 3], "%dx%d", &W, &H) != 2) { fprintf(stderr, "invalid render size\n"); return 2; }
			if (W < 640 || H < 400 || W > 4096 || H > 8192) { fprintf(stderr, "render size out of range\n"); return 2; }
			return render_png(p, argv[i + 2], W, H);
		} else {
			settings_usage(stderr);
			return 2;
		}
	}
	int rc = 1, tick_fd = -1, sfd = -1;
	ui.page = start_page;
	g.display = wl_display_connect(NULL);
	if (!g.display) { fprintf(stderr, "cube-settings: no Wayland display (run inside whitecube)\n"); return 1; }
	g.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!g.xkb) { fprintf(stderr, "cube-settings: failed to create xkb context\n"); goto cleanup; }
	g.compose = wc_compose_create(g.xkb);
	g.registry = wl_display_get_registry(g.display);
	if (!g.registry) { fprintf(stderr, "cube-settings: failed to get Wayland registry\n"); goto cleanup; }
	wl_registry_add_listener(g.registry, &reg_listener, NULL);
	wl_display_roundtrip(g.display);
	if (!g.compositor || !g.shm || !g.wm_base) { fprintf(stderr, "cube-settings: compositor lacks xdg-shell/shm\n"); goto cleanup; }
	wl_display_roundtrip(g.display);
	g.cursor_theme = wl_cursor_theme_load(getenv("XCURSOR_THEME"), 24, g.shm);
	g.cursor_surface = wl_compositor_create_surface(g.compositor);
	g.surface = wl_compositor_create_surface(g.compositor);
	if (!g.surface) { fprintf(stderr, "cube-settings: failed to create Wayland surface\n"); goto cleanup; }
	g.xsurf = xdg_wm_base_get_xdg_surface(g.wm_base, g.surface);
	if (!g.xsurf) { fprintf(stderr, "cube-settings: failed to create xdg_surface\n"); goto cleanup; }
	xdg_surface_add_listener(g.xsurf, &xsurf_listener, NULL);
	g.top = xdg_surface_get_toplevel(g.xsurf);
	if (!g.top) { fprintf(stderr, "cube-settings: failed to create xdg_toplevel\n"); goto cleanup; }
	xdg_toplevel_add_listener(g.top, &top_listener, NULL);
	xdg_toplevel_set_app_id(g.top, "cube-settings");
	xdg_toplevel_set_title(g.top, "Whitecube Settings");
	xdg_toplevel_set_min_size(g.top, (int)(680 * S), (int)(440 * S));
	wl_surface_commit(g.surface);
	g.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	if (g.repeat_fd < 0 || tick_fd < 0) { fprintf(stderr, "cube-settings: failed to create timers\n"); goto cleanup; }
	sigset_t sigmask;
	sigemptyset(&sigmask); sigaddset(&sigmask, SIGTERM); sigaddset(&sigmask, SIGINT);
	sigaddset(&sigmask, SIGHUP); sigaddset(&sigmask, SIGCHLD);
	if (sigprocmask(SIG_BLOCK, &sigmask, NULL) == 0) {
		sfd = signalfd(-1, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC);
		/* With SIGTERM/SIGINT/SIGHUP/SIGCHLD blocked, a failed signalfd leaves
		 * no way to receive them: refuse to run rather than become killable
		 * only via SIGKILL (matches cube-status and the cube-ca supervisor). */
		if (sfd < 0) { perror("cube-settings: signalfd"); goto cleanup; }
	}
	struct itimerspec tick = { {2, 0}, {2, 0} };
	timerfd_settime(tick_fd, 0, &tick, NULL);
	poll_external_settings();
	load(T_ROOT, P_USER, 1, "root-status");
	refresh_page(true);

	while (!g.closed) {
		while (wl_display_prepare_read(g.display) != 0) wl_display_dispatch_pending(g.display);
		if (g.dirty) { redraw(); }
		wl_display_flush(g.display);
		struct pollfd fds[6 + MAXJOBS * 2]; struct job *owner[6 + MAXJOBS * 2] = {0}; int n = 0;
		fds[n++] = (struct pollfd){wl_display_get_fd(g.display), POLLIN, 0};
		fds[n++] = (struct pollfd){tick_fd, POLLIN, 0};
		fds[n++] = (struct pollfd){g.repeat_fd, POLLIN, 0};
		int sig_idx = -1, rs_out_idx = -1, rs_err_idx = -1;
		if (sfd >= 0) { sig_idx = n; fds[n++] = (struct pollfd){sfd, POLLIN, 0}; }
		if (rs.out_fd >= 0) { rs_out_idx = n; fds[n++] = (struct pollfd){rs.out_fd, POLLIN, 0}; }
		if (rs.err_fd >= 0) { rs_err_idx = n; fds[n++] = (struct pollfd){rs.err_fd, POLLIN, 0}; }
		int poll_start = n, poll_ms = -1;
		for (int i = 0; i < MAXJOBS; i++) {
			if (!jobs[i].used) continue;
			if (jobs[i].out >= 0) { fds[n] = (struct pollfd){jobs[i].out, POLLIN, 0}; owner[n++] = &jobs[i]; }
			if (jobs[i].err >= 0) { fds[n] = (struct pollfd){jobs[i].err, POLLIN, 0}; owner[n++] = &jobs[i]; }
			if (jobs[i].out < 0 && jobs[i].err < 0 && !jobs[i].reaped) poll_ms = sfd >= 0 ? 500 : 100;
		}
		int poll_result = poll(fds, n, poll_ms);
		if (poll_result < 0 && errno != EINTR) { wl_display_cancel_read(g.display); break; }
		// Helper I/O, SIGCHLD, the maintenance timer and interrupted polls are
		// reasons to sweep every job. Pointer and Wayland wakeups must not waitpid() repeatedly.
		bool jobs_dirty = poll_result <= 0 || fds[1].revents ||
			(sig_idx >= 0 && fds[sig_idx].revents);
		bool rs_dirty = (rs_out_idx >= 0 && fds[rs_out_idx].revents) ||
			(rs_err_idx >= 0 && fds[rs_err_idx].revents) || jobs_dirty;
		if (fds[0].revents & POLLIN) wl_display_read_events(g.display);
		else wl_display_cancel_read(g.display);
		if (fds[0].revents & (POLLERR | POLLHUP)) break;
		wl_display_dispatch_pending(g.display);
		uint64_t ticks;
		if (fds[1].revents & POLLIN && read(tick_fd, &ticks, sizeof(ticks)) > 0) {
			if (poll_external_settings()) request_redraw();
			if (rs.state == ROOT_UNLOCKED && !rs.has_active && now_s() - rs.last_used >= ROOT_IDLE_LIMIT)
				root_session_lock("Administrator access locked after 10 min idle");
			refresh_page(false);
			if (ui.toast[0] && now_s() >= ui.toast_until) { ui.toast[0] = 0; request_redraw(); }
		}
		if (fds[2].revents & POLLIN && read(g.repeat_fd, &ticks, sizeof(ticks)) > 0 && g.repeat_key)
			for (uint64_t i = 0; i < ticks && i < 8; i++) handle_key(g.repeat_key);
		if (sig_idx >= 0 && (fds[sig_idx].revents & POLLIN)) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof(si)) == sizeof(si)) {
				if (si.ssi_signo != SIGCHLD) g.closed = true;
			}
		}
		if (rs_dirty && (rs.state == ROOT_UNLOCKING || rs.state == ROOT_UNLOCKED)) root_session_read();
		for (int i = poll_start; i < n; i++) if (fds[i].revents && owner[i] && owner[i]->used) jobs_dirty = true;
		if (jobs_dirty) for (int i = 0; i < MAXJOBS; i++) if (jobs[i].used) job_read(&jobs[i]);
	}
	rc = 0;
cleanup:
	(void)any_action_running;
	if (tick_fd >= 0) close(tick_fd);
	if (sfd >= 0) close(sfd);
	cleanup_settings();
	return rc;
}
