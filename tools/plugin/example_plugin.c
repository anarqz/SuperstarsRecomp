// A minimal native plugin (nx/nx_plugin.h, docs/PLUGINS.md): logs what is loaded and counts the game's strlen calls.
// Windows: clang -shared -O2 -Iruntime/include -o example.dll tools/plugin/example_plugin.c
// Linux:   clang -shared -fPIC -O2 -Iruntime/include -o example.so tools/plugin/example_plugin.c
// Put it in <data root>/mods/example/plugin/ and allow it in the launcher's Mods page, or start with NX_PLUGINS=example.
#include <nx/nx_plugin.h>

#include <stdatomic.h>

static const NxPluginApi *api;
static atomic_ullong calls;

static void on_strlen(NxCpu *c) {
    atomic_fetch_add(&calls, 1);
    api->call_original(c, "strlen");
}

static void on_game_loaded(void *user) {
    (void)user;
    api->log(api, "game %s %s, main at %#llx", api->game_id, api->game_version,
             (unsigned long long)api->module_base("main"));
}

static void on_module_loaded(const char *name, uint64_t base, uint64_t size, void *user) {
    (void)user;
    api->log(api, "module %s at %#llx, %#llx bytes", name, (unsigned long long)base, (unsigned long long)size);
}

static void on_exit_game(void *user) {
    (void)user;
    api->log(api, "strlen was called %llu times", (unsigned long long)atomic_load(&calls));
}

NX_PLUGIN_EXPORT int nx_plugin_init(const NxPluginApi *table, const char **message) {
    if (table->version < 1) {
        *message = "it needs a newer version of the game's port";
        return 1;
    }
    api = table;
    api->override_symbol("strlen", on_strlen);
    api->on_game_loaded(on_game_loaded, NULL);
    api->on_module_loaded(on_module_loaded, NULL);
    api->on_exit(on_exit_game, NULL);
    api->notice("Example plugin loaded");
    return 0;
}
