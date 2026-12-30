/* Pointer lock and confinement, as a game uses them, through the compositor's own
 * input handlers on a headless backend. */
#undef NDEBUG
#define main whitecube_main
#include "whitecube.c"
#undef main
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_shm.h>
#include <sys/wait.h>

static struct wc_server server;
static char dir[64];
static uint32_t clock_ms = 1;

static void spin_once(void) {
	wl_display_flush_clients(server.wl_display);
	wl_event_loop_dispatch(wl_display_get_event_loop(server.wl_display), 5);
	wl_display_flush_clients(server.wl_display);
}
static void spin(int ms) { for (int i = 0; i < ms / 5; i++) spin_once(); }
#define WAIT_FOR(cond) do { int waited_ = 0; while (!(cond)) { assert(waited_++ < 800 && #cond); spin_once(); } } while (0)
static bool log_has(const char *name, const char *text) {
	char path[128], data[4096]; snprintf(path, sizeof(path), "%s/%s.log", dir, name);
	FILE *f = fopen(path, "r"); if (!f) return false;
	size_t n = fread(data, 1, sizeof(data) - 1, f); fclose(f); data[n] = 0;
	return strstr(data, text) != NULL;
}
static int log_count(const char *name, const char *text) {
	char path[128], data[4096]; snprintf(path, sizeof(path), "%s/%s.log", dir, name);
	FILE *f = fopen(path, "r"); if (!f) return 0;
	size_t n = fread(data, 1, sizeof(data) - 1, f); fclose(f); data[n] = 0;
	int count = 0; for (char *p = data; (p = strstr(p, text)); p += strlen(text)) count++;
	return count;
}
static pid_t launch(const char *client, const char *mode) {
	pid_t pid = fork(); assert(pid >= 0);
	if (!pid) { execl(client, client, mode, dir, (char *)NULL); _exit(127); }
	return pid;
}
static struct wc_toplevel *window(const char *app) {
	struct wc_toplevel *t;
	wl_list_for_each(t, &server.toplevels, link)
		if (t->mapped && t->xdg_toplevel->app_id && !strcmp(t->xdg_toplevel->app_id, app)) return t;
	return NULL;
}
static struct wlr_box window_box(struct wc_toplevel *t) {
	int x, y; wlr_scene_node_coords(&t->scene_tree->node, &x, &y);
	struct wlr_box box; wlr_xdg_surface_get_geometry(t->xdg_toplevel->base, &box);
	return (struct wlr_box){x, y, box.width, box.height};
}
static void point_at_centre(struct wc_toplevel *t) {
	struct wlr_box box = window_box(t);
	wlr_cursor_warp(server.cursor, NULL, box.x + box.width / 2, box.y + box.height / 2);
	cursor_process(&server, clock_ms++);
	wl_display_flush_clients(server.wl_display);
}
static void motion(double dx, double dy) {
	static struct wlr_pointer device;
	struct wlr_pointer_motion_event ev = {.pointer = &device, .time_msec = clock_ms++,
		.delta_x = dx, .delta_y = dy, .unaccel_dx = dx, .unaccel_dy = dy};
	cursor_motion(&server.cursor_motion, &ev);
	wlr_seat_pointer_notify_frame(server.seat);
	spin(20);
}
static void forget_log(const char *name) {
	char path[128]; snprintf(path, sizeof(path), "%s/%s.log", dir, name); unlink(path);
}

int main(int argc, char **argv) {
	assert(argc == 2);
	setenv("WLR_RENDERER", "pixman", 1);
	snprintf(dir, sizeof(dir), "/tmp/whitecube-capture-XXXXXX"); assert(mkdtemp(dir));
	setenv("HOME", dir, 1); setenv("XDG_STATE_HOME", dir, 1); setenv("XDG_RUNTIME_DIR", dir, 1);
	config_defaults(); apply_derived_settings();
	struct wc_server *s = &server;
	s->wl_display = wl_display_create(); assert(s->wl_display);
	struct wl_event_loop *loop = wl_display_get_event_loop(s->wl_display);
	s->backend = wlr_headless_backend_create(loop); assert(s->backend);
	s->renderer = wlr_renderer_autocreate(s->backend); assert(s->renderer);
	wlr_renderer_init_wl_display(s->renderer, s->wl_display);
	s->allocator = wlr_allocator_autocreate(s->backend, s->renderer); assert(s->allocator);
	wlr_compositor_create(s->wl_display, 5, s->renderer);
	wlr_subcompositor_create(s->wl_display);
	wlr_data_device_manager_create(s->wl_display);
	s->output_layout = wlr_output_layout_create(s->wl_display);
	wl_list_init(&s->outputs);
	s->output_manager = wlr_output_manager_v1_create(s->wl_display);
	s->scene = wlr_scene_create();
	s->background = wlr_scene_tree_create(&s->scene->tree);
	s->bottom = wlr_scene_tree_create(&s->scene->tree);
	s->windows = wlr_scene_tree_create(&s->scene->tree);
	s->top = wlr_scene_tree_create(&s->scene->tree);
	s->overlay = wlr_scene_tree_create(&s->scene->tree);
	s->drag_icons = wlr_scene_tree_create(&s->scene->tree);
	s->lock_tree = wlr_scene_tree_create(&s->scene->tree);
	wlr_scene_node_set_enabled(&s->lock_tree->node, false);
	wl_list_init(&s->lock_surfaces); wl_list_init(&s->toplevels); wl_list_init(&s->keyboards); wl_list_init(&s->pointers);
	s->scene_layout = wlr_scene_attach_output_layout(s->scene, s->output_layout);
	s->new_output.notify = server_new_output;
	wl_signal_add(&s->backend->events.new_output, &s->new_output);
	s->xdg_shell = wlr_xdg_shell_create(s->wl_display, 5);
	s->new_xdg_toplevel.notify = server_new_toplevel;
	wl_signal_add(&s->xdg_shell->events.new_toplevel, &s->new_xdg_toplevel);
	s->new_xdg_popup.notify = server_new_popup;
	wl_signal_add(&s->xdg_shell->events.new_popup, &s->new_xdg_popup);
	s->cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(s->cursor, s->output_layout);
	s->cursor_mgr = wlr_xcursor_manager_create(NULL, 24);
	s->seat = wlr_seat_create(s->wl_display, "seat0");
	wc_seat_listen_drag(s);
	wc_pointer_capture_init(s);
	s->cursor_motion.notify = cursor_motion;
	wlr_seat_set_capabilities(s->seat, WL_SEAT_CAPABILITY_POINTER);
	const char *socket = wl_display_add_socket_auto(s->wl_display); assert(socket);
	setenv("WAYLAND_DISPLAY", socket, 1);
	assert(wlr_backend_start(s->backend));
	assert(wlr_headless_add_output(s->backend, 1280, 800));
	struct wlr_keyboard keyboard;
	static const struct wlr_keyboard_impl keyboard_impl = {.name = "test"};
	wlr_keyboard_init(&keyboard, &keyboard_impl, "test");
	wc_apply_keymap(&keyboard);
	wlr_seat_set_keyboard(s->seat, &keyboard);
	spin(20);

	pid_t lock = launch(argv[1], "lock");
	WAIT_FOR(window("capture-lock"));
	struct wc_toplevel *t = window("capture-lock");
	spin(50);

	/* A locked pointer stays put while every bit of motion still arrives, far past the screen edge. */
	point_at_centre(t);
	WAIT_FOR(log_has("lock", "locked"));
	assert(s->constraint && s->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED);
	double x = s->cursor->x, y = s->cursor->y;
	int moved = log_count("lock", "motion");
	for (int i = 0; i < 3; i++) motion(5000, 0);
	WAIT_FOR(log_count("lock", "relative 5000") == 3);
	assert(s->cursor->x == x && s->cursor->y == y);
	assert(log_count("lock", "motion") == moved);

	/* Losing keyboard focus (Alt shortcuts, launchers) hands the mouse back... */
	wlr_seat_keyboard_clear_focus(s->seat);
	WAIT_FOR(log_has("lock", "unlocked"));
	assert(!s->constraint);
	motion(-50, 0);
	assert(s->cursor->x == x - 50);

	/* ...and focusing the window again resumes the lock. */
	wc_focus(t);
	WAIT_FOR(log_count("lock", "\nlocked") == 2);
	motion(-5000, 0);
	assert(s->cursor->x == x - 50);
	WAIT_FOR(log_has("lock", "relative -5000"));

	/* A client that goes away must leave no lock behind. */
	kill(lock, SIGKILL); waitpid(lock, NULL, 0);
	WAIT_FOR(!window("capture-lock"));
	assert(!s->constraint);
	motion(30, 0);
	assert(s->cursor->x != x - 50);

	/* A confined pointer moves, but never leaves the window. */
	pid_t confine = launch(argv[1], "confine");
	WAIT_FOR(window("capture-confine"));
	t = window("capture-confine");
	spin(50);
	point_at_centre(t);
	WAIT_FOR(log_has("confine", "confined"));
	struct wlr_box box = window_box(t);
	motion(5000, 5000);
	assert(s->cursor->x >= box.x + box.width - 2 && s->cursor->x < box.x + box.width);
	assert(s->cursor->y >= box.y + box.height - 2 && s->cursor->y < box.y + box.height);
	motion(-5000, -5000);
	assert(s->cursor->x >= box.x && s->cursor->x < box.x + 2);
	assert(s->cursor->y >= box.y && s->cursor->y < box.y + 2);
	assert(s->seat->pointer_state.focused_surface == t->xdg_toplevel->base->surface);
	WAIT_FOR(log_has("confine", "relative -5000"));
	kill(confine, SIGKILL); waitpid(confine, NULL, 0);

	s->shutting_down = true;
	wl_display_destroy_clients(s->wl_display);
	wl_display_destroy(s->wl_display);
	forget_log("lock"); forget_log("confine");
	rmdir(dir);
	puts("pointer capture: lock holds past the screen edge, releases with focus, confine stays inside");
	return 0;
}
