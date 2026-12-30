/* A real Wayland client for pointer-capture-test: "lock" locks the pointer and
 * "confine" confines it, as games do. Records protocol events in <dir>/<mode>.log. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"
#include "pointer-constraints-client.h"
#include "relative-pointer-client.h"

static struct wl_compositor *compositor; static struct wl_shm *shm; static struct xdg_wm_base *wm;
static struct wl_seat *seat; static struct zwp_pointer_constraints_v1 *constraints;
static struct zwp_relative_pointer_manager_v1 *relative; static struct wl_pointer *pointer;
static struct wl_surface *surface; static FILE *logfile; static int confine, constrained, mapped;

static void note(const char *line) { fprintf(logfile, "%s\n", line); fflush(logfile); }
static void locked(void *d, struct zwp_locked_pointer_v1 *p) { note("locked"); }
static void unlocked(void *d, struct zwp_locked_pointer_v1 *p) { note("unlocked"); }
static const struct zwp_locked_pointer_v1_listener lock_listener = { locked, unlocked };
static void confined(void *d, struct zwp_confined_pointer_v1 *p) { note("confined"); }
static void unconfined(void *d, struct zwp_confined_pointer_v1 *p) { note("unconfined"); }
static const struct zwp_confined_pointer_v1_listener confine_listener = { confined, unconfined };
static void relative_motion(void *d, struct zwp_relative_pointer_v1 *p, uint32_t hi, uint32_t lo,
		wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t ux, wl_fixed_t uy) {
	char line[64]; snprintf(line, sizeof(line), "relative %d", wl_fixed_to_int(dx)); note(line);
}
static const struct zwp_relative_pointer_v1_listener relative_listener = { relative_motion };
static void enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *f, wl_fixed_t x, wl_fixed_t y) {
	note("enter");
	if (constrained++) return;
	if (confine) zwp_confined_pointer_v1_add_listener(zwp_pointer_constraints_v1_confine_pointer(constraints,
		surface, pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT), &confine_listener, NULL);
	else zwp_locked_pointer_v1_add_listener(zwp_pointer_constraints_v1_lock_pointer(constraints,
		surface, pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT), &lock_listener, NULL);
}
static void leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *f) {}
static void motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { note("motion"); }
static void button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t state) {}
static void axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
static void frame(void *d, struct wl_pointer *p) {}
static void axis_source(void *d, struct wl_pointer *p, uint32_t s) {}
static void axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {}
static const struct wl_pointer_listener pointer_listener = {
	.enter = enter, .leave = leave, .motion = motion, .button = button, .axis = axis,
	.frame = frame, .axis_source = axis_source, .axis_stop = axis_stop, .axis_discrete = axis_discrete,
};
static void ping(void *d, struct xdg_wm_base *w, uint32_t serial) { xdg_wm_base_pong(w, serial); }
static const struct xdg_wm_base_listener wm_listener = { ping };
static void configure(void *d, struct xdg_surface *xs, uint32_t serial) {
	xdg_surface_ack_configure(xs, serial);
	if (mapped++) return;
	int w = 400, h = 300, size = w * h * 4, fd = memfd_create("pointer-client", MFD_CLOEXEC);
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
	else if (!strcmp(iface, zwp_pointer_constraints_v1_interface.name))
		constraints = wl_registry_bind(r, name, &zwp_pointer_constraints_v1_interface, 1);
	else if (!strcmp(iface, zwp_relative_pointer_manager_v1_interface.name))
		relative = wl_registry_bind(r, name, &zwp_relative_pointer_manager_v1_interface, 1);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = { global, global_remove };

int main(int argc, char **argv) {
	if (argc != 3) return 2;
	confine = !strcmp(argv[1], "confine");
	char path[512], app[64];
	snprintf(path, sizeof(path), "%s/%s.log", argv[2], argv[1]);
	snprintf(app, sizeof(app), "capture-%s", argv[1]);
	if (!(logfile = fopen(path, "w"))) return 2;
	struct wl_display *display = wl_display_connect(NULL);
	if (!display) return 2;
	wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!compositor || !shm || !wm || !seat || !constraints || !relative) { note("missing globals"); return 3; }
	xdg_wm_base_add_listener(wm, &wm_listener, NULL);
	pointer = wl_seat_get_pointer(seat);
	wl_pointer_add_listener(pointer, &pointer_listener, NULL);
	zwp_relative_pointer_v1_add_listener(zwp_relative_pointer_manager_v1_get_relative_pointer(relative, pointer),
		&relative_listener, NULL);
	surface = wl_compositor_create_surface(compositor);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, surface);
	xdg_surface_add_listener(xs, &surface_listener, NULL);
	struct xdg_toplevel *toplevel = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_app_id(toplevel, app);
	wl_surface_commit(surface);
	while (wl_display_dispatch(display) >= 0) {}
	return 0;
}
