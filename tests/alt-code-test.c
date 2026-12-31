/* Alt+keypad character codes, typed through the compositor's own keyboard handlers
 * into a real client on a headless backend. */
#undef NDEBUG
#define main whitecube_main
#include "whitecube.c"
#undef main
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <sys/wait.h>

static struct wc_server server;
static struct wlr_keyboard keyboard;
static char dir[64];
static uint32_t clock_ms = 1;

static void spin_once(void) {
	wl_display_flush_clients(server.wl_display);
	wl_event_loop_dispatch(wl_display_get_event_loop(server.wl_display), 5);
	wl_display_flush_clients(server.wl_display);
}
static bool client_saw(const char *expected) {
	char path[128], data[4096]; snprintf(path, sizeof(path), "%s/keys.log", dir);
	FILE *f = fopen(path, "r"); if (!f) return false;
	size_t n = fread(data, 1, sizeof(data) - 1, f); fclose(f); data[n] = 0;
	return !strcmp(data, expected);
}
static void forget_keys(void) {
	char path[128]; snprintf(path, sizeof(path), "%s/keys.log", dir); assert(!truncate(path, 0));
}
static void key(uint32_t code, bool down) {
	struct wlr_keyboard_key_event ev = {.time_msec = clock_ms++, .keycode = code, .update_state = true,
		.state = down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED};
	wlr_keyboard_notify_key(&keyboard, &ev);
}
static void tap(uint32_t code) { key(code, true); key(code, false); }
static void keypad(const char *digits) {
	static const uint32_t codes[] = {KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9};
	for (; *digits; digits++) tap(codes[*digits - '0']);
}
static void alt_code(const char *digits) { key(KEY_LEFTALT, true); keypad(digits); key(KEY_LEFTALT, false); }
/* Exactly these keys and nothing else: the marker key proves everything earlier has arrived. */
static void expect(const char *what, const char *keys) {
	char all[512]; snprintf(all, sizeof(all), "%sdown z z\nup z\n", keys);
	tap(KEY_Z);
	for (int i = 0; i < 400 && !client_saw(all); i++) spin_once();
	if (!client_saw(all)) {
		fprintf(stderr, "%s: expected\n%sgot\n", what, all);
		char path[128]; snprintf(path, sizeof(path), "%s/keys.log", dir);
		FILE *f = fopen(path, "r"); for (int ch; f && (ch = fgetc(f)) != EOF;) fputc(ch, stderr);
		abort();
	}
	forget_keys();
}

int main(int argc, char **argv) {
	assert(argc == 2);
	setenv("WLR_RENDERER", "pixman", 1);
	snprintf(dir, sizeof(dir), "/tmp/whitecube-altcode-XXXXXX"); assert(mkdtemp(dir));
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
	wlr_seat_set_capabilities(s->seat, WL_SEAT_CAPABILITY_KEYBOARD);
	const char *socket = wl_display_add_socket_auto(s->wl_display); assert(socket);
	setenv("WAYLAND_DISPLAY", socket, 1);
	assert(wlr_backend_start(s->backend));
	assert(wlr_headless_add_output(s->backend, 1280, 800));
	static const struct wlr_keyboard_impl keyboard_impl = {.name = "test"};
	wlr_keyboard_init(&keyboard, &keyboard_impl, "test");
	server_new_keyboard(s, &keyboard.base);

	pid_t client = fork(); assert(client >= 0);
	if (!client) { execl(argv[1], argv[1], dir, (char *)NULL); _exit(127); }
	for (int i = 0; i < 800 && !client_saw("enter\n"); i++) spin_once();
	assert(client_saw("enter\n"));
	forget_keys();

	/* The digits never reach the window, and the character lands inside the Alt press. */
	alt_code("64");
	expect("Alt+64", "down Alt_L \ndown at @\nup at\nup Alt_L\n");
	/* The real layout is back afterwards. */
	tap(KEY_2);
	expect("layout restored", "down 2 2\nup 2\n");
	/* Characters the US layout has no key for, up to four UTF-8 bytes. */
	alt_code("233");
	expect("Alt+233", "down Alt_L \ndown eacute \u00e9\nup eacute\nup Alt_L\n");
	alt_code("0233");
	expect("leading zero", "down Alt_L \ndown eacute \u00e9\nup eacute\nup Alt_L\n");
	alt_code("128512");
	expect("emoji", "down Alt_L \ndown U1F600 \U0001f600\nup U1F600\nup Alt_L\n");
	/* Num Lock makes no difference, as on the console. */
	tap(KEY_NUMLOCK);
	expect("Num Lock", "down Num_Lock \nup Num_Lock\n");
	alt_code("64");
	expect("Alt+64 with Num Lock", "down Alt_L \ndown at @\nup at\nup Alt_L\n");
	keypad("5");
	expect("plain keypad", "down KP_5 5\nup KP_5\n");
	/* Fast typing overlaps digits, and a digit can outlast Alt. */
	key(KEY_LEFTALT, true); key(KEY_KP6, true); key(KEY_KP4, true); key(KEY_KP6, false);
	key(KEY_LEFTALT, false); key(KEY_KP4, false);
	expect("overlapping digits", "down Alt_L \ndown at @\nup at\nup Alt_L\n");
	/* Another key abandons the code and still reaches the window. */
	key(KEY_LEFTALT, true); keypad("64"); tap(KEY_F5); key(KEY_LEFTALT, false);
	expect("abandoned code", "down Alt_L \ndown F5 \nup F5\nup Alt_L\n");
	/* A lone Alt afterwards types nothing left over. */
	tap(KEY_LEFTALT);
	expect("lone Alt", "down Alt_L \nup Alt_L\n");
	/* Control characters and numbers past the end of Unicode type nothing. */
	alt_code("27"); alt_code("0"); alt_code("55296"); alt_code("99999999999999999999");
	expect("invalid codes", "down Alt_L \nup Alt_L\ndown Alt_L \nup Alt_L\ndown Alt_L \nup Alt_L\ndown Alt_L \nup Alt_L\n");
	/* Ctrl+Alt+keypad stays available to applications. */
	key(KEY_LEFTCTRL, true); key(KEY_LEFTALT, true); keypad("6"); key(KEY_LEFTALT, false); key(KEY_LEFTCTRL, false);
	expect("Ctrl+Alt+keypad", "down Control_L \ndown Alt_L \ndown KP_6 \x1e\nup KP_6\nup Alt_L\nup Control_L\n");
	/* Nothing is typed while the screen is locked, or left over once it unlocks. */
	key(KEY_LEFTALT, true); keypad("64"); s->locked = true; keypad("4"); s->locked = false; key(KEY_LEFTALT, false);
	expect("locked", "down Alt_L \nup Alt_L\n");

	kill(client, SIGKILL); waitpid(client, NULL, 0);
	s->shutting_down = true;
	wlr_keyboard_finish(&keyboard);
	wl_display_destroy_clients(s->wl_display);
	wl_display_destroy(s->wl_display);
	char path[128]; snprintf(path, sizeof(path), "%s/keys.log", dir); unlink(path); rmdir(dir);
	puts("alt codes: typed once inside the Alt press, layout restored, invalid and locked codes ignored");
	return 0;
}
