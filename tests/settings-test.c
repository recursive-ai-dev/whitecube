#define main settings_app_main
#include "cube-settings.c"
#undef main
#include <assert.h>

static void test_config(void) {
	char path[512];
	assert(cfg_set("legacy_flag", "1"));
	user_config_path(path, sizeof(path));
	struct stat st; assert(!stat(path, &st) && !(st.st_mode & 0077));
	FILE *f = fopen(path, "w"); assert(f);
	fputs("# retain my preferences\nlegacy_flag=0\nlegacy_flag=1\nlong_command=", f);
	for (int i = 0; i < 900; i++) fputc('x', f);
	fputs("\nlast=untouched", f); fclose(f);
	const char *keys[] = {"legacy_flag", "legacy_second"};
	const char *values[] = {"0", "0"};
	assert(cfg_set_many(2, keys, values));
	f = fopen(path, "r"); assert(f);
	char data[2048]; size_t n = fread(data, 1, sizeof(data)-1, f); data[n] = 0; fclose(f);
	assert(strstr(data, "# retain my preferences\n"));
	assert(strstr(data, "legacy_flag=0\n"));
	assert(!strstr(strstr(data, "legacy_flag=")+1, "legacy_flag="));
	assert(strstr(data, "last=untouched\nlegacy_second=0\n"));
	char *long_line = strstr(data, "long_command="); assert(long_line);
	assert(strchr(long_line, '\n') - long_line == 913);
	assert(!cfg_set_many(33, keys, values));
	assert(!strcmp(cfg_get("legacy_second", "1"), "0"));
	unlink(path);
}
static void test_navigation(void) {
	assert(page_from_name("privacy") == PG_PRIVACY);
	g.render_only = true;
	reg_global(NULL, NULL, 1, wl_seat_interface.name, 5);
	assert(!g.seat && !g.xkb); // PNG rendering never creates keyboard listeners.
	g.render_only = false;
	table_set(&tables[T_PRIVACY], "setting\tremember_recent\tunmanaged\tNot configured\n");
	ui.page = PG_PRIVACY; ui.privacy_section = 1;
	g.h = 480; g.w = 900;
	cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, g.w, g.h);
	cairo_t *cr = cairo_create(surface);
	draw(cr, g.w, g.h);
	assert(ui.nhits > PG_COUNT + 15);
	ui.focus = ui.hits[ui.nhits-2].id; focus_move(1);
	assert(ui.scroll[PG_PRIVACY] > 0); // Tab can reach controls below the viewport.
	draw(cr, g.w, g.h);
	struct hit *h = focused_hit(); assert(h && h->y >= 0 && h->y+h->h <= g.h);
	// Keyboard navigation remains inside a modal; page switching cannot escape it.
	modal.kind = M_CONFIRM; ui.focus = -1;
	copy(modal.title, sizeof(modal.title), "Clear recent files");
	copy(modal.text, sizeof(modal.text), "Confirm cleanup");
	copy(modal.ok_label, sizeof(modal.ok_label), "Clear");
	draw(cr, g.w, g.h);
	key_press(XKB_KEY_Page_Down, NULL, true, false); assert(ui.page == PG_PRIVACY);
	key_press(XKB_KEY_Down, NULL, false, false); assert(ui.focus >= ui.modal_first);
	strcpy(modal.pending.input, "private passphrase");
	key_press(XKB_KEY_Escape, NULL, false, false);
	assert(modal.kind == M_NONE && modal.pending.input[0] == 0);
	// A tall interface keeps the selected sidebar page visible via scrolling.
	S = 1.6; ui.focus = PG_SYSTEM+1; ui.focus_visible = true;
	draw(cr, g.w, g.h); assert(ui.sidebar_scroll > 0);
	for (int i=0; i<ui.nhits; i++) if (ui.hits[i].id == ui.focus) {
		assert(ui.hits[i].y >= 52*S && ui.hits[i].y+ui.hits[i].h <= g.h-42*S+0.1);
	}
	cairo_destroy(cr); cairo_surface_destroy(surface);
}
static void test_theme(void) {
	assert(g_settings_set_string(wc_prefs, "bg", "06080d")); cfg_load(); settings_palette();
	assert(C_BG[0] < .1 && C_INK[0] > .9 && C_WHITE3[0] < .1);
	acc.strong = true; settings_palette(); assert(C_MUTED[0] == C_INK[0]);
	assert(g_settings_set_string(wc_prefs, "bg", "fbfbfb")); cfg_load(); acc.strong = false; settings_palette();
	assert(C_BG[0] > .9 && C_INK[0] < .1 && C_WHITE3[0] > .9);
}
static void test_accessibility_and_display(void) {
	acc.ui_scale = 135; acc.terminal_scale = 150; acc.strong = true; acc.reduced_motion = true;
	assert(acc_save());
	char path[512]; state_path(path, sizeof(path), "accessibility.json");
	struct stat status; assert(!stat(path, &status) && !(status.st_mode & 0077));
	struct wc_accessibility applied; assert(wc_accessibility_load(path, &applied));
	assert(applied.ui_scale == 1.35 && applied.terminal_scale == 1.5 && applied.strong && applied.reduced_motion);
	unlink(path); acc_load(); assert(acc.ui_scale == 100 && !acc.strong && !acc.reduced_motion);
	int coordinate; assert(!output_coordinate("12junk", &coordinate));
	assert(!output_coordinate("", &coordinate)); assert(!output_coordinate("999999999999999999", &coordinate));
	assert(output_coordinate("-32768", &coordinate) && coordinate == -32768);
	om.n = 1; struct ohead *head = &om.heads[0];
	memset(head, 0, sizeof(*head)); head->live = head->p_enabled = true; head->p_mode = -1; head->p_scale = 1.25;
	strcpy(head->name, "TEST-1"); strcpy(head->fx.buf, "-20"); strcpy(head->fy.buf, "30");
	assert(outputs_valid()); head->p_enabled = false; assert(!outputs_valid()); head->p_enabled = true;
	strcpy(head->fx.buf, "bad"); assert(!outputs_valid()); strcpy(head->fx.buf, "-20");
	om.submitted_n = 1; om.submitted[0] = *head;
	head->p_scale = 2; // An edit after submission must not change what is persisted.
	assert(save_outputs_file());
	snprintf(path, sizeof(path), "%s/.config/whitecube/outputs", home_dir());
	FILE *file = fopen(path, "r"); assert(file); char data[1024]; size_t n=fread(data,1,sizeof(data)-1,file);data[n]=0;fclose(file);
	assert(strstr(data, "scale=1.250000") && strstr(data, "x=-20 y=30"));
	assert(!stat(path,&status) && !(status.st_mode & 0077)); unlink(path);
	om.n = om.submitted_n = 0;
	char options[256] = "compose:ralt,caps:escape";
	option_toggle(options, sizeof(options), "ctrl:nocaps");
	assert(option_on(options, "ctrl:nocaps") && !option_on(options, "caps:escape") && option_on(options, "compose:ralt"));
	option_toggle(options, sizeof(options), "caps:escape");
	assert(option_on(options, "caps:escape") && !option_on(options, "ctrl:nocaps"));
}
static void test_advanced(void) {
	assert(page_from_name("advanced") == PG_ADVANCED && page_from_name("pointer") == PG_POINTER);
	ui.page = PG_ADVANCED; S = 1; g.w = 1100; g.h = 900;
	strcpy(advanced.search.buf, "repeat"); strcpy(advanced.selected, "repeat-rate");
	cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, g.w, g.h);
	cairo_t *cr = cairo_create(surface); draw(cr, g.w, g.h);
	assert(ui.nhits > PG_COUNT + 3 && !strcmp(advanced.value.buf, "25"));
	assert(g_settings_set_int(wc_prefs, "repeat-rate", 0)); cfg_load(); draw(cr, g.w, g.h);
	assert(!strcmp(advanced.value.buf, "0"));
	strcpy(advanced.value.buf, "draft"); assert(g_settings_set_int(wc_prefs, "repeat-rate", 40)); cfg_load(); draw(cr, g.w, g.h);
	assert(!strcmp(advanced.value.buf, "draft"));
	ui.page = PG_POINTER; draw(cr,g.w,g.h); assert(ui.nhits >= PG_COUNT + 5);
	cairo_destroy(cr); cairo_surface_destroy(surface);
}
static void wait_for_writes(void) {
	double deadline = now_s() + 15;
	while (any_action_running() && now_s() < deadline) {
		for (int i = 0; i < MAXJOBS; i++) if (jobs[i].used) job_read(&jobs[i]);
		usleep(1000);
	}
	assert(!any_action_running());
}
static int test_real_transactions(const char *helper) {
	assert(getenv("WHITECUBE_SETTINGS_REPORT")); /* Only called in the disposable integration profile. */
	copy(preferences_helper, sizeof(preferences_helper), helper); cfg_load(); ui.page = PG_ADVANCED;
	char previous[256]; copy(previous, sizeof(previous), cfg_get("tab_w", "180"));
	const char *keys[] = {"tab_w", "repeat_rate"}, *values[] = {"270", "36"};
	assert(cfg_set_many(2, keys, values)); wait_for_writes();
	assert(strstr(ui.toast, "saved and verified") && !strcmp(cfg_get("tab_w", ""), "270") && !strcmp(cfg_get("repeat_rate", ""), "36"));
	assert(cfg_set("repeat_rate", "9999")); wait_for_writes();
	assert(strstr(ui.toast, "failed") && !strcmp(cfg_get("repeat_rate", ""), "36"));
	action("Reset", P_PREFS, 2, "reset", "tab-w"); wait_for_writes();
	assert(!strcmp(cfg_get("tab_w", "180"), previous));
	action("Reset", P_PREFS, 2, "reset", "repeat-rate"); wait_for_writes();
	puts("settings UI transactions: grouped save, helper execution, verified success, rejected change and reset passed");
	return 0;
}
static void test_text_input(void) {
	assert(setlocale(LC_CTYPE, "C.UTF-8"));
	g.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS); assert(g.xkb);
	struct xkb_rule_names names = {.layout = "us", .options = "compose:ralt"};
	g.keymap = xkb_keymap_new_from_names(g.xkb, &names, XKB_KEYMAP_COMPILE_NO_FLAGS); assert(g.keymap);
	g.xstate = xkb_state_new(g.keymap); g.compose = wc_compose_create(g.xkb); assert(g.compose);
	struct field field = {0};
	ui.nhits = 1; ui.hits[0] = (struct hit){.id = 100, .kind = H_FIELD}; ui.focus = 100; ui.edit = &field;
	handle_key(xkb_keymap_key_by_name(g.keymap, "RALT") - 8);
	handle_key(xkb_keymap_key_by_name(g.keymap, "AC11") - 8);
	handle_key(xkb_keymap_key_by_name(g.keymap, "AD03") - 8);
	assert(!strcmp(field.buf, "é"));
	handle_key(xkb_keymap_key_by_name(g.keymap, "BKSP") - 8); assert(!field.buf[0]);
	copy(field.buf, sizeof(field.buf), "café latte  ");
	key_press(XKB_KEY_w, NULL, true, false);
	assert(!strcmp(field.buf, "café "));
	key_press(XKB_KEY_w, NULL, true, false);
	assert(!field.buf[0]);
	copy(field.buf, sizeof(field.buf), "clear-me");
	uint32_t del = xkb_keymap_key_by_name(g.keymap, "DELE");
	if (del != XKB_KEYCODE_INVALID) { handle_key(del - 8); assert(!field.buf[0]); }
	field.buf[0] = 0;
	handle_key(xkb_keymap_key_by_name(g.keymap, "RALT") - 8);
	kb_leave(NULL, NULL, 0, NULL);
	assert(xkb_compose_state_get_status(g.compose) == XKB_COMPOSE_NOTHING);
	xkb_state_unref(g.xstate); xkb_keymap_unref(g.keymap);
	names.variant = "intl";
	g.keymap = xkb_keymap_new_from_names(g.xkb, &names, XKB_KEYMAP_COMPILE_NO_FLAGS); assert(g.keymap);
	g.xstate = xkb_state_new(g.keymap);
	handle_key(xkb_keymap_key_by_name(g.keymap, "AC11") - 8);
	handle_key(xkb_keymap_key_by_name(g.keymap, "AD03") - 8);
	assert(!strcmp(field.buf, "é"));
	// Cursor movement, mid-string insert/delete, Home/End, Ctrl+Left/Right, Ctrl+A
	field_set(&field, "alpha beta");
	key_press(XKB_KEY_Home, NULL, false, false); assert(field.cursor == 0);
	key_press(XKB_KEY_Right, NULL, true, false); assert(field.cursor == 6); // after "alpha "
	key_press(XKB_KEY_NoSymbol, "X", false, false);
	assert(!strcmp(field.buf, "alpha Xbeta") && field.cursor == 7);
	key_press(XKB_KEY_Delete, NULL, false, false); // mid-string Delete removes char at cursor
	assert(!strcmp(field.buf, "alpha Xeta") && field.cursor == 7);
	key_press(XKB_KEY_Left, NULL, true, false); assert(field.cursor == 6);
	key_press(XKB_KEY_a, NULL, true, false); assert(field.select_all);
	key_press(XKB_KEY_NoSymbol, "ok", false, false);
	assert(!strcmp(field.buf, "ok") && !field.select_all && field.cursor == 2);
	xkb_state_unref(g.xstate); xkb_keymap_unref(g.keymap); xkb_compose_state_unref(g.compose); xkb_context_unref(g.xkb);
	g.xkb = NULL; g.keymap = NULL; g.xstate = NULL; g.compose = NULL; ui.edit = NULL; ui.nhits = 0; ui.focus = -1;
}

static void test_root_session_and_lowlevel_pages(void) {
	// JSON RPC helpers
	bool ready = false; int id = 0;
	assert(json_get_bool("{\"ready\": true, \"pid\": 42}", "ready", &ready) && ready);
	assert(json_get_int("{\"id\": 17, \"ok\": false}", "id", &id) && id == 17);
	char *decoded = json_get_string_alloc("{\"stdout\":\"line1\\tval\\nline2 \\\"q\\\"\"}", "stdout");
	assert(decoded && !strcmp(decoded, "line1\tval\nline2 \"q\""));
	free(decoded);

	// Root state transitions from root-status table
	rs.state = ROOT_UNKNOWN;
	table_set(&tables[T_ROOT],
		"root\tsudo_ok\tyes\nroot\thelper_state\tok\nroot\tin_sudo_group\tyes\n"
		"root\tadmin_groups\tsudo\nroot\tsudoers_state\tabsent\nroot\tnopasswd_root\tno\n"
		"root\tnopasswd_free\tno\nroot\tvisudo_ok\tyes\n");
	root_sync_from_table();
	assert(rs.state == ROOT_LOCKED);
	table_set(&tables[T_ROOT],
		"root\tsudo_ok\tyes\nroot\thelper_state\tok\nroot\tnopasswd_root\tyes\n"
		"root\tsudoers_verified\thardened\n");
	root_sync_from_table();
	assert(rs.state == ROOT_NOPASSWD && !strcmp(rs.sudoers_state, "hardened"));
	table_set(&tables[T_ROOT], "root\tsudo_ok\tno\nroot\thelper_state\tmissing\n");
	rs.state = ROOT_UNKNOWN;
	root_sync_from_table();
	assert(rs.state == ROOT_UNAVAILABLE);
	rs.state = ROOT_LOCKED;

	// Global search matching & page aliases
	assert(page_from_name("kernel") == PG_KERNEL && page_from_name("sysctl") == PG_KERNEL && page_from_name("grub") == PG_KERNEL);
	assert(page_from_name("lowlevel") == PG_LOWLEVEL && page_from_name("limits") == PG_LOWLEVEL && page_from_name("hosts") == PG_LOWLEVEL);
	assert(page_from_name("root") == PG_USERS && page_from_name("sudo") == PG_USERS);
	assert(page_matches_query(PG_KERNEL, "bbr") && page_matches_query(PG_KERNEL, "swappiness"));
	assert(page_matches_query(PG_LOWLEVEL, "journald") && page_matches_query(PG_LOWLEVEL, "nofile"));
	assert(page_matches_query(PG_FIREWALL, "lockdown") && page_matches_query(PG_USERS, "sudoers"));
	assert(!page_matches_query(PG_SOUND, "grub"));

	// Render Kernel, Lowlevel, Firewall (with needs_root banner), Users, and Password modal auto-focus
	g.w = 1100; g.h = 760; S = 1.0;
	cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, g.w, g.h);
	cairo_t *cr = cairo_create(surface);
	table_set(&tables[T_KERNEL],
		"sysctl\tvm.swappiness\t10\t10\tvm\tSwap tendency\n"
		"cc_avail\tcubic bbr\n"
		"cpu\tgovernor\tperformance\ncpu\tgovernors\tperformance powersave\n"
		"cpu\tturbo\ton\ncpu\tsmt\ton\n"
		"vuln\tmeltdown\tNot affected\n"
		"mod\twireguard\t102400\t0\t\n"
		"boot\tcmdline\tquiet\nboot\tgrub_avail\tyes\nboot\tgrub_timeout\t5\nboot\tgrub_cmdline\tquiet\n");
	ui.page = PG_KERNEL;
	for (int sec = 0; sec < 4; sec++) {
		ui.kernel_section = sec;
		draw(cr, g.w, g.h);
		assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS && ui.nhits > PG_COUNT + 4);
	}
	table_set(&tables[T_LOWLEVEL],
		"logind\tHandleLidSwitch\tlock\n"
		"journald\tStorage\tpersistent\njournald\tdisk_usage\t42M\n"
		"limit\tnofile\t65536\t65536\t1024\t524288\n"
		"host\t127.0.0.1\tlocalhost\tyes\nhost\t10.0.0.2\tlab.local\tno\n"
		"sysconf\ttab_w\t160\n");
	ui.page = PG_LOWLEVEL;
	for (int sec = 0; sec < 4; sec++) {
		ui.lowlevel_section = sec;
		draw(cr, g.w, g.h);
		assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS && ui.nhits > PG_COUNT + 4);
	}
	// Root-needed banner renders cleanly when a privileged read requires auth
	tables[T_FW].loaded = true; tables[T_FW].needs_root = true;
	copy(tables[T_FW].err, sizeof(tables[T_FW].err), "Administrator access required.");
	ui.page = PG_FIREWALL;
	draw(cr, g.w, g.h);
	assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS && ui.nhits > PG_COUNT + 5);
	tables[T_FW].needs_root = false;

	// Password modal auto-focuses its field and displays inline error message
	open_password_modal(NULL, "Incorrect password — please try again.");
	assert(modal.kind == M_PASSWORD && modal.need_focus);
	draw(cr, g.w, g.h);
	assert(!modal.need_focus && ui.focus >= ui.modal_first);
	struct hit *fh = focused_hit();
	assert(fh && fh->kind == H_FIELD);
	key_press(XKB_KEY_Escape, NULL, false, false);
	assert(modal.kind == M_NONE && !modal.err[0]);

	cairo_destroy(cr); cairo_surface_destroy(surface);
	rs.state = ROOT_UNKNOWN; ui.kernel_section = 0; ui.lowlevel_section = 0;
}

static void test_launch_errors(void) {
	ui.toast[0] = 0;
	spawn_detached("/missing-whitecube-settings-launch");
	double deadline = now_s() + 3;
	while (any_job() && now_s() < deadline) pump_jobs(10);
	assert(!any_job() && strstr(ui.toast, "Cannot launch") && strstr(ui.toast, "No such file"));
	ui.toast[0] = 0;
	spawn_detached("/bin/true");
	while (any_job() && now_s() < deadline) pump_jobs(10);
	assert(!any_job() && !ui.toast[0]);
	spawn_detached("/bin/sh -c 'exit 17'");
	while (any_job() && now_s() < deadline) pump_jobs(10);
	assert(!any_job() && !ui.toast[0]);
	// A hung helper or a helper that closes pipes before exiting never freezes the UI and times out cleanly.
	char saved_prefs[512]; copy(saved_prefs, sizeof(saved_prefs), preferences_helper);
	copy(preferences_helper, sizeof(preferences_helper), "/bin/sh");
	char hang_args[2][FIELD_CAP] = {"-c", "exec >/dev/null 2>&1; sleep 10"};
	char overlong_input[13000]; memset(overlong_input, 'a', sizeof(overlong_input) - 1); overlong_input[sizeof(overlong_input) - 1] = 0;
	ui.toast[0] = 0;
	assert(job_launch(-1, "Hung helper", P_PREFS, C_NONE, overlong_input, 2, hang_args));
	pump_jobs(10);
	assert(any_job()); // Closed stdout/stderr does not block synchronously while child still sleeps.
	for (int i = 0; i < MAXJOBS; i++) if (jobs[i].used) jobs[i].deadline = now_s() - 1;
	deadline = now_s() + 3;
	while (any_job() && now_s() < deadline) pump_jobs(10);
	assert(!any_job() && strstr(ui.toast, "Hung helper failed: timed out"));
	copy(preferences_helper, sizeof(preferences_helper), saved_prefs);
}

static void test_tooltips(void) {
	const int W = 800, H = 600;
	g.render_only = false; g.w = W; g.h = H; S = 1;
	ui.active = -1; ui.pointer_inside = false; ui.hover_id = -1;
	ui.nhits = 1; ui.idc = 1; ui.modal_first = 1 << 30; modal.kind = M_NONE;
	ui.hits[0] = (struct hit){.x = 300, .y = 100, .w = 120, .h = 34, .id = 7,
		.kind = H_BUTTON, .tip = "A helpful tooltip that should follow the current hit."};
	g.px = 310; g.py = 110;
	update_hover();
	assert(ui.pointer_inside && ui.hover_id == 7);
	// Hit IDs are rebuilt for each layout; a stale ID must not suppress the
	// tooltip for the control currently under the pointer.
	ui.hover_id = 999;
	cairo_surface_t *with_tip = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
	cairo_t *cr = cairo_create(with_tip);
	ui.cr = cr; ui.layout = NULL; ui.frame_h = H;
	draw_tooltip(W, H);
	assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS);
	cairo_destroy(cr); ui.cr = NULL;
	cairo_surface_flush(with_tip);

	ptr_leave(NULL, NULL, 0, NULL);
	assert(!ui.pointer_inside && ui.hover_id == -1 && g.dirty);
	cairo_surface_t *without_tip = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
	cr = cairo_create(without_tip);
	ui.cr = cr; ui.layout = NULL; ui.frame_h = H;
	draw_tooltip(W, H);
	assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS);
	cairo_destroy(cr); ui.cr = NULL;
	cairo_surface_flush(without_tip);
	int stride = cairo_image_surface_get_stride(with_tip);
	assert(stride == cairo_image_surface_get_stride(without_tip));
	size_t bytes = (size_t)stride * H;
	assert(memcmp(cairo_image_surface_get_data(with_tip), cairo_image_surface_get_data(without_tip), bytes) != 0);
	cairo_surface_destroy(with_tip); cairo_surface_destroy(without_tip);
	ui.nhits = 0; ui.hits[0].tip = NULL; ui.frame_h = 0; g.dirty = false;
}

int main(int argc, char **argv) {
	if (argc == 3 && !strcmp(argv[1], "--transactions")) return test_real_transactions(argv[2]);
	char temporary[] = "/tmp/whitecube-settings-test-XXXXXX";
	char *dir = mkdtemp(temporary); assert(dir); assert(!setenv("HOME", dir, 1));
	assert(!setenv("GSETTINGS_BACKEND", "memory", 1));
	assert(!setenv("XDG_STATE_HOME", dir, 1));
	ncfg_sys = ncfg_user = 0;
	assert(wc_prefs_init());
	test_config(); test_navigation(); test_theme(); test_accessibility_and_display(); test_advanced();
	test_text_input();
	test_root_session_and_lowlevel_pages();
	test_launch_errors();
	test_tooltips();
	char *ver_argv[] = {"cube-settings", "--version", NULL};
	assert(settings_app_main(2, ver_argv) == 0);
	char *help_argv[] = {"cube-settings", "--help", NULL};
	assert(settings_app_main(2, help_argv) == 0);
	char *bad_argv[] = {"cube-settings", "--no-such-option", NULL};
	assert(settings_app_main(2, bad_argv) == 2);
	char path[512]; user_config_path(path,sizeof(path)); unlink(path);
	snprintf(path,sizeof(path),"%s/.config/whitecube",dir); rmdir(path);
	snprintf(path,sizeof(path),"%s/.config",dir); rmdir(path);
	snprintf(path,sizeof(path),"%s/whitecube",dir); rmdir(path); rmdir(dir);
	puts("settings: private atomic saves, preserved lines, privacy navigation, modal isolation, keyboard scrolling and theme contrast passed");
	return 0;
}
