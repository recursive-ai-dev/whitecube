/* A real Wayland client for alt-code-test: records every key it receives, as
 * "down <keysym> <text>" and "up <keysym>", in <dir>/keys.log. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client.h"

static struct wl_compositor *compositor; static struct wl_shm *shm; static struct xdg_wm_base *wm;
static struct wl_seat *seat; static struct wl_surface *surface; static FILE *logfile; static int mapped;
static struct xkb_context *context; static struct xkb_keymap *keymap; static struct xkb_state *state;

static void note(const char *line) { fprintf(logfile, "%s\n", line); fflush(logfile); }
static void keymap_event(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
	char *text = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (text == MAP_FAILED) exit(2);
	xkb_state_unref(state); xkb_keymap_unref(keymap);
	keymap = xkb_keymap_new_from_string(context, text, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!keymap || !(state = xkb_state_new(keymap))) { note("bad keymap"); exit(2); }
	munmap(text, size); close(fd);
}
static void enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) { note("enter"); }
static void leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) { note("leave"); }
static void key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t code, uint32_t pressed) {
	char name[64], text[16] = "", line[96];
	xkb_keysym_t sym = xkb_state_key_get_one_sym(state, code + 8);
	// libxkbcommon versions name characters above 0xFFFF differently: U1F600 or U0001F600.
	if (sym > 0x0100ffff) snprintf(name, sizeof(name), "U%X", (unsigned)(sym - 0x01000000));
	else xkb_keysym_get_name(sym, name, sizeof(name));
	xkb_state_key_get_utf8(state, code + 8, text, sizeof(text));
	if (pressed) snprintf(line, sizeof(line), "down %s %s", name, text);
	else snprintf(line, sizeof(line), "up %s", name);
	note(line);
}
static void modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t depressed, uint32_t latched,
		uint32_t locked, uint32_t group) { xkb_state_update_mask(state, depressed, latched, locked, 0, 0, group); }
static void repeat_info(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {}
static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keymap_event, .enter = enter, .leave = leave, .key = key, .modifiers = modifiers, .repeat_info = repeat_info,
};
static void ping(void *d, struct xdg_wm_base *w, uint32_t serial) { xdg_wm_base_pong(w, serial); }
static const struct xdg_wm_base_listener wm_listener = { ping };
static void configure(void *d, struct xdg_surface *xs, uint32_t serial) {
	xdg_surface_ack_configure(xs, serial);
	if (mapped++) return;
	int w = 400, h = 300, size = w * h * 4, fd = memfd_create("alt-code-client", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size)) exit(2);
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	wl_surface_attach(surface, wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888), 0, 0);
	wl_surface_commit(surface);
	wl_shm_pool_destroy(pool); close(fd);
}
static const struct xdg_surface_listener surface_listener = { configure };
static void toplevel_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s) {}
static void toplevel_close(void *d, struct xdg_toplevel *t) { exit(0); }
static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_configure, .close = toplevel_close };
static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
	if (!strcmp(iface, wl_compositor_interface.name)) compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
	else if (!strcmp(iface, wl_seat_interface.name)) seat = wl_registry_bind(r, name, &wl_seat_interface, 5);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = { global, global_remove };

int main(int argc, char **argv) {
	if (argc != 2) return 2;
	char path[512]; snprintf(path, sizeof(path), "%s/keys.log", argv[1]);
	context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!context || !(logfile = fopen(path, "a"))) return 2; // append: the test empties it between checks
	struct wl_display *display = wl_display_connect(NULL);
	if (!display) return 2;
	wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !wm || !seat) { note("missing globals"); return 3; }
	xdg_wm_base_add_listener(wm, &wm_listener, NULL);
	wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &keyboard_listener, NULL);
	surface = wl_compositor_create_surface(compositor);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, surface);
	xdg_surface_add_listener(xs, &surface_listener, NULL);
	struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_app_id(toplevel, "alt-code");
	wl_surface_commit(surface);
	while (wl_display_dispatch(display) >= 0) {}
	return 0;
}
