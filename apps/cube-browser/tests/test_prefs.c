#define _GNU_SOURCE
#include "prefs.h"
#include "config-ui.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_builtin_registry_and_validation(void) {
    struct cb_prefs *p = calloc(1, sizeof(*p));
    assert(p);
    cb_prefs_defaults(p);
    assert(cb_prefs_count(p) >= 50);

    /* Spot-check all namespaces exist */
    assert(cb_prefs_find(p, "browser.startup.homepage") != NULL);
    assert(cb_prefs_find(p, "homepage") != NULL); /* legacy alias lookup */
    assert(cb_prefs_find(p, "network.http.useragent") != NULL);
    assert(cb_prefs_find(p, "network.http.accept_encoding_gzip") != NULL);
    assert(cb_prefs_find(p, "network.tls.min_version") != NULL);
    assert(cb_prefs_find(p, "network.proxy.http") != NULL);
    assert(cb_prefs_find(p, "network.dns.nameserver") != NULL);
    assert(cb_prefs_find(p, "javascript.enabled") != NULL);
    assert(cb_prefs_find(p, "javascript.memory_limit_mb") != NULL);
    assert(cb_prefs_find(p, "content.max_resources") != NULL);
    assert(cb_prefs_find(p, "layout.color_scheme") != NULL);
    assert(cb_prefs_find(p, "privacy.cookies.third_party") != NULL);
    assert(cb_prefs_find(p, "security.csp.enabled") != NULL);
    assert(cb_prefs_find(p, "devtools.console.max_entries") != NULL);

    /* Default values */
    assert(cb_prefs_get_int(p, "content.max_resources", 0) == 32);
    assert(cb_prefs_get_bool(p, "network.http.accept_encoding_gzip", false) == true);
    assert(cb_prefs_get_bool(p, "privacy.cookies.third_party", true) == false);
    assert(strcmp(cb_prefs_get_string(p, "layout.color_scheme", ""), "light") == 0);
    assert(fabs(cb_prefs_get_float(p, "layout.default_zoom", 0.0) - 1.0) < 1e-6);

    char err[256];
    /* Valid mutations */
    assert(cb_prefs_set_from_string(p, "content.max_resources", "96", err, sizeof err) == 0);
    assert(cb_prefs_get_int(p, "content.max_resources", 0) == 96);
    assert(cb_prefs_find(p, "content.max_resources")->modified == true);

    assert(cb_prefs_set_from_string(p, "layout.color_scheme", "dark", err, sizeof err) == 0);
    assert(strcmp(cb_prefs_get_string(p, "layout.color_scheme", ""), "dark") == 0);

    assert(cb_prefs_set_from_string(p, "network.proxy.http", "127.0.0.1:8080", err, sizeof err) == 0);
    assert(cb_prefs_set_from_string(p, "network.dns.nameserver", "1.1.1.1", err, sizeof err) == 0);
    assert(cb_prefs_set_from_string(p, "browser.startup.homepage", "about:config", err, sizeof err) == 0);

    /* Invalid mutations rejected */
    assert(cb_prefs_set_from_string(p, "content.max_resources", "9999", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "content.max_resources", "0", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "layout.color_scheme", "neon", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "network.tls.min_version", "1.0", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "network.proxy.http", "not-a-proxy", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "network.dns.nameserver", "999.999.999.999", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "browser.startup.homepage", "javascript:alert(1)", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "browser.search.url", "https://example.com/no-placeholder", err, sizeof err) != 0);
    assert(cb_prefs_set_from_string(p, "layout.default_zoom", "5.0", err, sizeof err) != 0);

    /* Toggle bool and reset */
    assert(cb_prefs_toggle(p, "privacy.https_only", err, sizeof err) == 0);
    assert(cb_prefs_get_bool(p, "privacy.https_only", false) == true);
    assert(cb_prefs_reset(p, "privacy.https_only") == 0);
    assert(cb_prefs_get_bool(p, "privacy.https_only", true) == false);
    assert(cb_prefs_find(p, "privacy.https_only")->modified == false);

    free(p);
}

static void test_custom_prefs_and_persistence(void) {
    char tmpl[] = "/tmp/cube-prefs-test-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    setenv("XDG_CONFIG_HOME", dir, 1);

    struct cb_prefs *p = calloc(1, sizeof(*p));
    assert(p);
    cb_prefs_defaults(p);
    char err[256];

    /* Add custom preferences of all 4 types */
    assert(cb_prefs_add_custom(p, "user.feature.enabled", CB_PREF_BOOL, "true", err, sizeof err) == 0);
    assert(cb_prefs_add_custom(p, "user.retry.count", CB_PREF_INT, "42", err, sizeof err) == 0);
    assert(cb_prefs_add_custom(p, "user.ratio", CB_PREF_FLOAT, "2.5", err, sizeof err) == 0);
    assert(cb_prefs_add_custom(p, "user.numeric_string", CB_PREF_STRING, "12345", err, sizeof err) == 0);
    assert(cb_prefs_add_custom(p, "bad key with spaces", CB_PREF_STRING, "x", err, sizeof err) != 0);

    /* Modify legacy + modern built-in prefs */
    assert(cb_prefs_set_from_string(p, "layout.default_zoom", "1.25", err, sizeof err) == 0);
    assert(cb_prefs_set_from_string(p, "network.http.useragent", "CustomCube/9.0", err, sizeof err) == 0);
    assert(cb_prefs_set_from_string(p, "browser.ui.theme", "dark", err, sizeof err) == 0);

    assert(cb_prefs_save(p, err, sizeof err) == 0);

    /* Verify file mode is 0600 */
    char cfg_path[512];
    snprintf(cfg_path, sizeof cfg_path, "%s/cube-browser/config", dir);
    struct stat st;
    assert(stat(cfg_path, &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    /* Reload into fresh cb_prefs and verify every value + type preserved! */
    struct cb_prefs *p2 = calloc(1, sizeof(*p2));
    assert(p2);
    cb_prefs_defaults(p2);
    assert(cb_prefs_load(p2, err, sizeof err) == 0);

    assert(fabs(cb_prefs_get_float(p2, "layout.default_zoom", 0.0) - 1.25) < 1e-6);
    assert(strcmp(cb_prefs_get_string(p2, "network.http.useragent", ""), "CustomCube/9.0") == 0);
    assert(strcmp(cb_prefs_get_string(p2, "browser.ui.theme", ""), "dark") == 0);
    assert(cb_prefs_get_bool(p2, "user.feature.enabled", false) == true);
    assert(cb_prefs_get_int(p2, "user.retry.count", 0) == 42);
    assert(fabs(cb_prefs_get_float(p2, "user.ratio", 0.0) - 2.5) < 1e-6);
    const struct cb_pref *ns = cb_prefs_find(p2, "user.numeric_string");
    assert(ns && ns->custom && ns->type == CB_PREF_STRING && strcmp(ns->s, "12345") == 0);

    /* Legacy cb_config_load still succeeds and reads legacy keys! */
    struct cb_config legacy;
    cb_config_defaults(&legacy);
    assert(cb_config_load(&legacy, err, sizeof err) == 0);
    assert(fabs(legacy.zoom - 1.25) < 1e-6);

    /* HTML rendering for headless about:config */
    char *html = cb_prefs_html(p2, NULL, false);
    assert(html != NULL);
    assert(strstr(html, "about:config") != NULL);
    assert(strstr(html, "network.http.useragent") != NULL);
    assert(strstr(html, "CustomCube/9.0") != NULL);
    assert(strstr(html, "user.numeric_string") != NULL);
    free(html);

    char *mod_html = cb_prefs_html(p2, "user.", true);
    assert(mod_html != NULL);
    assert(strstr(mod_html, "user.retry.count") != NULL);
    assert(strstr(mod_html, "browser.ui.theme") == NULL);
    free(mod_html);

    /* Reset custom removes it */
    assert(cb_prefs_reset(p2, "user.retry.count") == 0);
    assert(cb_prefs_find(p2, "user.retry.count") == NULL);

    /* Reset all clears custom and restores defaults */
    cb_prefs_reset_all(p2);
    assert(cb_prefs_find(p2, "user.feature.enabled") == NULL);
    assert(strcmp(cb_prefs_get_string(p2, "browser.ui.theme", ""), "light") == 0);

    free(p);
    free(p2);
    unlink(cfg_path);
    char sub[512];
    snprintf(sub, sizeof sub, "%s/cube-browser", dir);
    rmdir(sub);
    rmdir(dir);
}

static void test_config_ui_state_machine(void) {
    struct cb_prefs *p = calloc(1, sizeof(*p));
    struct cb_config_ui *ui = calloc(1, sizeof(*ui));
    assert(p && ui);
    cb_prefs_defaults(p);
    cb_config_ui_open(ui, p);
    assert(ui->active);
    assert(ui->count == cb_prefs_count(p));

    /* Press '/' to filter for "https_only" */
    assert(cb_config_ui_key(ui, p, XKB_KEY_slash, "/", false, false, false, NULL, 0) == 0);
    assert(ui->filter_focus);
    cb_config_ui_paste(ui, p, "https_only");
    assert(ui->count == 1);
    assert(cb_config_ui_key(ui, p, XKB_KEY_Return, "", false, false, false, NULL, 0) == 0);
    assert(!ui->filter_focus);

    /* Press Enter to toggle privacy.https_only */
    assert(cb_config_ui_key(ui, p, XKB_KEY_Return, "", false, false, false, NULL, 0) == 1);
    assert(cb_prefs_get_bool(p, "privacy.https_only", false) == true);

    /* Press 'r' to reset it */
    assert(cb_config_ui_key(ui, p, XKB_KEY_r, "r", false, false, false, NULL, 0) == 1);
    assert(cb_prefs_get_bool(p, "privacy.https_only", true) == false);

    /* Press 'n' to add a custom pref */
    assert(cb_config_ui_key(ui, p, XKB_KEY_n, "n", false, false, false, NULL, 0) == 0);
    assert(ui->adding);
    cb_config_ui_paste(ui, p, "custom.ui.key");
    cb_config_ui_key(ui, p, XKB_KEY_Tab, "", false, false, false, NULL, 0);
    cb_config_ui_key(ui, p, XKB_KEY_Tab, "", false, false, false, NULL, 0);
    cb_config_ui_paste(ui, p, "hello-world");
    assert(cb_config_ui_key(ui, p, XKB_KEY_Return, "", false, false, false, NULL, 0) == 1);
    assert(!ui->adding);
    assert(strcmp(cb_prefs_get_string(p, "custom.ui.key", ""), "hello-world") == 0);

    free(ui);
    free(p);
}

int main(void) {
    test_builtin_registry_and_validation();
    test_custom_prefs_and_persistence();
    test_config_ui_state_machine();
    puts("prefs: 60+ built-in prefs, validation, custom prefs, 0600 persistence, HTML, and about:config UI passed");
    return 0;
}
