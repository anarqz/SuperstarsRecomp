// The plugin that plugin_test.cpp loads: uses every entry of the table. Built twice, the second time with
// PROBE_DECLINES: that one registers the same things and then declines, so nothing of it may be left.
#include <nx/nx_plugin.h>

#include <string.h>

static const NxPluginApi *api;
static uint64_t virt_original, nro_original;

// Each hook adds a digit of its own to the result, so the test sees which ran.
static void over_hle(NxCpu *c) { c->x[0] = api->call_original(c, "probe_hle") + 1000; }
static void over_game(NxCpu *c) { c->x[0] = api->call_original(c, "probe_game") + 2000; }
static void over_replace(NxCpu *c) { c->x[0] = 3000; }
static void over_unknown(NxCpu *c) { c->x[0] = api->call_original(c, "probe_unknown") + 4000; }
static void over_virtual(NxCpu *c) { c->x[0] = api->call(c, virt_original, 1, c->x[0]) + 5000; }
static void over_nro(NxCpu *c) { c->x[0] = api->call(c, nro_original, 0) + 6000; }

// Calls a guest function that starts unwinding: a plugin has to return at once.
static void over_throws(NxCpu *c) {
    api->call_original(c, "probe_throws");
    if (api->unwinding(c)) return;
    c->x[0] = 0xBAD;
}

static int on_loaded_runs;
static void on_game_loaded(void *user) {
    const uint64_t main_base = api->module_base("main");
    uint64_t unused = 0;
    on_loaded_runs = user == &on_loaded_runs && main_base && !api->module_base("nro") &&
                     api->guest_symbol("probe_game") == main_base + 0x20 && !api->guest_symbol("nowhere") &&
                     api->override_address(main_base + 0x40, over_virtual, &virt_original) &&
                     !api->override_address(main_base + 0x44, over_virtual, &unused) &&  // inside a function
                     !api->override_address(0x1234, over_virtual, &unused) &&            // in no module
                     !api->override_symbol("too_late", over_game);
}

static int modules_seen;
static void on_module_loaded(const char *name, uint64_t base, uint64_t size, void *user) {
    (void)user;
    if (!strcmp(name, "nro") && size && api->module_base("nro") == base &&
        api->override_address(base + 0x10, over_nro, &nro_original))
        modules_seen++;
}

static void on_guest_frame(NxCpu *c, uint64_t frame, void *user) {
    (void)user;
    const float in[4] = {1.5f, 2.5f, 3.5f, 4.5f};
    float out[4] = {0};
    c->x[1] = frame == 7 && api->current_cpu() == c && api->vreg_set(c, 3, in) && api->vreg_get(c, 3, out) &&
              !memcmp(in, out, sizeof in) && !api->vreg_get(c, 32, out);
    const uint64_t sp = api->sp_get(c);
    api->sp_set(c, sp - 32);
    c->x[1] = c->x[1] && sp == 0x5000 && api->sp_get(c) == sp - 32;
    api->sp_set(c, sp);
}

static void on_exit_game(void *user) {
    (void)user;
    char runs[8] = "";
    api->setting_get(api, "exits", runs, sizeof runs);
    api->setting_set(api, "exits", runs[0] ? "again" : "once");
}

static int identity_ok(void) {
    return api->size == sizeof *api && api->version == NX_PLUGIN_API_VERSION && !strcmp(api->game_id, "test") &&
           !strcmp(api->game_version, "1.1.1") && api->program_id == 0x0100ull && !strcmp(api->mod_name, "probe") &&
           strstr(api->mod_dir, "/mods/probe") && api->data_dir[0];
}

static int settings_ok(void) {
    char v[4] = "";
    return !api->setting_get(api, "a", v, sizeof v) && api->setting_set(api, "a", "long value") &&
           api->setting_get(api, "a", v, sizeof v) && !strcmp(v, "lon") && api->setting_set(api, "a", NULL) &&
           !api->setting_get(api, "a", v, sizeof v) && !api->setting_set(api, "a=b", "1") &&
           !api->setting_set(api, "a", "two\nlines");
}

static int memory_ok(void) {
    const uint64_t a = api->guest_alloc(100);
    if (!a || (a & 0xFFF) || api->guest_alloc(0) || api->guest_alloc((size_t)1 << 40)) return 0;
    memset(nx_guest_ptr(api, a), 1, 100);
    return 1;
}

NX_PLUGIN_EXPORT int nx_plugin_init(const NxPluginApi *table, const char **message) {
    api = table;
    int ok = api->override_symbol("probe_hle", over_hle) && api->override_symbol("probe_game", over_game) &&
             api->override_symbol("probe_replace", over_replace) && api->override_symbol("probe_unknown", over_unknown) &&
             api->override_symbol("probe_throws", over_throws) && !api->override_symbol("", over_hle) &&
             !api->override_symbol("x", NULL) && api->on_game_loaded(on_game_loaded, &on_loaded_runs) &&
             api->on_module_loaded(on_module_loaded, NULL) && api->on_guest_frame(on_guest_frame, NULL) &&
             api->on_exit(on_exit_game, NULL);
#ifdef PROBE_DECLINES
    ok = ok && api->override_symbol("probe_declined", over_replace);
    *message = "declined on purpose";
    return 1;
#endif
    ok = ok && identity_ok() && settings_ok() && memory_ok() && !api->extension(api, "none", 1) &&
         !api->module_base("main") && !api->override_address(0x4000000040ull, over_virtual, &virt_original);
    api->log(api, "%s", ok ? "init ok" : "init failed");
    api->notice("probe");
    if (!ok) *message = "a check in nx_plugin_init failed";
    return !ok;
}

// Read by the test at the end.
NX_PLUGIN_EXPORT int probe_result(void) { return on_loaded_runs ? modules_seen : -1; }
