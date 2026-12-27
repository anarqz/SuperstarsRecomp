// Native plugin API, version 1: the one header a plugin includes. It links against nothing of the runtime.
// How to write, install and allow a plugin: docs/PLUGINS.md. An example: tools/plugin/example_plugin.c.
//
// A plugin is a shared library (.dll on Windows, .so on Linux) in <data root>/mods/<mod>/plugin/. The runtime loads it
// at start when the mod is on and the player allowed it to run code, and calls its exported nx_plugin_init with the
// table below. The table only grows at its end, so a plugin keeps loading on later runtimes.
//
// Life cycle:
//   1. nx_plugin_init, before the game's modules are loaded: register overrides and callbacks here. What it registers
//      takes effect only when it returns 0; anything else declines, and nothing of it is kept or called.
//   2. The modules (main, sdk, subsdk*) are loaded and linked with the symbol overrides, then on_game_loaded runs.
//   3. Each time the game loads a dynamic module (NRO), on_module_loaded runs, after linking and before its
//      constructors.
//   4. on_guest_frame runs after every frame the game presents; on_exit once, when the program ends normally.
//
// What can be overridden: calls that go through a symbol (from one module to another, or through the PLT) with
// override_symbol, and calls through a pointer (virtual functions, callbacks) with override_address. A direct call
// inside one module is a direct call in the recompiled code too, and nothing can come between.
//
// Threads: guest code runs on many threads. An override runs on the thread that called it, with that thread's NxCpu.
// call, call_original and current_cpu are for guest threads only: a plugin's own thread must leave its work for
// on_guest_frame or an override to pick up.
#ifndef NX_PLUGIN_H
#define NX_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NX_PLUGIN_API_VERSION 1

// Whether the runtime's table reaches `entry` (always true for what version 1 has).
#define NX_PLUGIN_HAS(api, entry) ((api)->size >= offsetof(NxPluginApi, entry) + sizeof((api)->entry))

// The guest CPU, as far as a plugin sees it. Arguments in x[0..7], integer result in x[0], return address in x[30].
// x[31] is reserved: what it holds depends on the runtime. The stack pointer: sp_get and sp_set. The vector registers:
// vreg_get and vreg_set.
typedef struct NxCpu {
    uint64_t x[32];
} NxCpu;

typedef void (*NxGuestFn)(NxCpu *c);

typedef struct NxPluginApi NxPluginApi;

struct NxPluginApi {
    uint32_t size;     // sizeof(NxPluginApi) of the runtime
    uint32_t version;  // NX_PLUGIN_API_VERSION of the runtime

    // ---- identity (UTF-8, valid until the program ends)
    const char *runtime_version;  // the program's version ("0.7.1")
    const char *game_id;          // the game the program is for ("mps")
    const char *game_version;     // the version of the player's game files ("1.1.1"), "" when unknown
    uint64_t program_id;          // the game's title id
    const char *mod_name;         // the mod's folder name
    const char *mod_dir;          // the mod's folder
    const char *data_dir;         // the player's data folder (saves, settings, mods)
    uint64_t guest_base;          // the host address of guest address 0; use nx_guest_ptr

    // ---- any time, any thread. `api` is this plugin's own table, as handed to nx_plugin_init
    void (*log)(const NxPluginApi *api, const char *fmt, ...);  // a line in nx.log, tagged with the mod's name
    void (*notice)(const char *utf8);                           // a short notice over the game's picture
    // The mod's own settings, kept outside its folder so an update leaves them. setting_get returns 1 when the key is
    // set (cut to cap), else 0. setting_set: a null value removes the key; 1 when it was written.
    int (*setting_get)(const NxPluginApi *api, const char *key, char *out, size_t cap);
    int (*setting_set)(const NxPluginApi *api, const char *key, const char *value);
    // Zeroed guest memory, page aligned, never freed: allocate once and keep it. 0 when refused.
    uint64_t (*guest_alloc)(size_t size);
    // A named interface outside this table, NULL when the runtime has none of that name and version.
    const void *(*extension)(const NxPluginApi *api, const char *name, uint32_t version);

    // ---- once the modules are loaded (from on_game_loaded on); 0 when unknown
    uint64_t (*guest_symbol)(const char *name);  // the game's own function or object, never an override
    uint64_t (*module_base)(const char *name);   // "main", "sdk", or a loaded dynamic module

    // ---- registration, only from nx_plugin_init; 1 done, 0 refused
    // Every module's reference to `name` goes to `fn`. When two plugins override one name, the later one has it.
    int (*override_symbol)(const char *name, NxGuestFn fn);
    int (*on_game_loaded)(void (*cb)(void *user), void *user);
    // Runs on the guest thread that loads the module. A module loaded again is new: override_address starts over.
    int (*on_module_loaded)(void (*cb)(const char *name, uint64_t base, uint64_t size, void *user), void *user);
    int (*on_guest_frame)(void (*cb)(NxCpu *c, uint64_t frame, void *user), void *user);
    // On the thread that ends the program, which waits for it: keep it short.
    int (*on_exit)(void (*cb)(void *user), void *user);

    // ---- once the modules are loaded
    // Calls through a pointer to the function that starts at `addr` go to `fn`. *original (may be null) becomes an
    // address for call(): what ran before, which is another plugin's override when there is one. 1 done, 0 when no
    // function starts there.
    int (*override_address)(uint64_t addr, NxGuestFn fn, uint64_t *original);

    // ---- on a guest thread
    // Calls guest code with n (0..8) uint64_t arguments; returns x0. Look at unwinding() after it.
    uint64_t (*call)(NxCpu *c, uint64_t addr, int n, ...);
    // Calls what `name` is without plugins, with the arguments in c: the runtime's replacement when it has one, else
    // the game's own. Returns x0. Look at unwinding() after it.
    uint64_t (*call_original)(NxCpu *c, const char *name);
    // Not 0 while a guest exception or longjmp passes through. After a call the plugin must then return at once,
    // without calling guest code or changing c.
    int (*unwinding)(const NxCpu *c);
    NxCpu *(*current_cpu)(void);  // the calling guest thread's, NULL on any other thread
    uint64_t (*sp_get)(const NxCpu *c);
    void (*sp_set)(NxCpu *c, uint64_t sp);  // 16-byte aligned; put it back before returning
    // v0..v31, 16 bytes each, low lane first. 1 done, 0 when n is out of range.
    int (*vreg_get)(const NxCpu *c, int n, void *out16);
    int (*vreg_set)(NxCpu *c, int n, const void *in16);
};

// The host pointer to a guest address.
static inline void *nx_guest_ptr(const NxPluginApi *api, uint64_t guest) {
    return (void *)(uintptr_t)(api->guest_base + guest);
}

#ifdef __cplusplus
}
#define NX_PLUGIN_EXTERN_C extern "C"
#else
#define NX_PLUGIN_EXTERN_C
#endif
#if defined(_WIN32)
#define NX_PLUGIN_EXPORT NX_PLUGIN_EXTERN_C __declspec(dllexport)
#else
#define NX_PLUGIN_EXPORT NX_PLUGIN_EXTERN_C __attribute__((visibility("default")))
#endif

// The export every plugin has:
//   NX_PLUGIN_EXPORT int nx_plugin_init(const NxPluginApi *api, const char **message);
// Return 0 to run. Anything else declines; *message (optional, static UTF-8) is logged and shown to the player.
#define NX_PLUGIN_INIT_NAME "nx_plugin_init"
typedef int (*NxPluginInit)(const NxPluginApi *api, const char **message);

#endif
