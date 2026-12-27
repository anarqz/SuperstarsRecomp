// Loads native plugins and implements the table they get (nx/nx_plugin.h). Which ones may load: plugin.h.
#include "plugin.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nx/game.h>
#include <nx/nx_plugin.h>
#include <nx/runtime.h>

#include "kernel.h"
#include "platform.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#endif

#ifndef NX_VERSION_STRING
#define NX_VERSION_STRING ""
#endif

namespace fs = std::filesystem;

namespace nx::overlay {  // (overlay/overlay.h brings Vulkan along)
void notify(const char* text);
}  // namespace nx::overlay

namespace nx::plugins {

static_assert(offsetof(CPU, x) == 0 && sizeof(NxCpu) == sizeof(CPU::x), "NxCpu is the start of CPU");

namespace {

#if defined(_WIN32)
constexpr const char* kExtension = ".dll";
#elif defined(__linux__) && !defined(__ANDROID__)
constexpr const char* kExtension = ".so";
#else
constexpr const char* kExtension = nullptr;  // no plugins on this system
#endif

constexpr size_t kGuestAllocMax = 64u << 20;  // all plugins together

fs::path u8(std::string_view s) {
    return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}
std::string str(const fs::path& p) {
    auto s = p.generic_u8string();
    return {s.begin(), s.end()};
}

template <typename F>
struct Callback {
    F fn;
    void* user;
};

struct Hooks {
    std::vector<std::pair<std::string, HleFn>> symbols;
    std::vector<Callback<void (*)(void*)>> game_loaded, exit;
    std::vector<Callback<void (*)(const char*, uint64_t, uint64_t, void*)>> module_loaded;
    std::vector<Callback<void (*)(NxCpu*, uint64_t, void*)>> frame;
};

struct Plugin {
    NxPluginApi api{};  // first: what a plugin hands back is its Plugin
    std::string mod, dir;
};
static_assert(offsetof(Plugin, api) == 0);

std::vector<std::unique_ptr<Plugin>> g_plugins;  // declined ones too: their library stays, so their table must
Hooks g_hooks;                 // what runs: fixed once load() is done
Hooks* g_registering = nullptr;  // the plugin in nx_plugin_init registers here
std::atomic<bool> g_modules_loaded{false};
std::string g_data_dir, g_game_version;

const Plugin& self(const NxPluginApi* api) { return *reinterpret_cast<const Plugin*>(api); }
CPU& cpu(NxCpu* c) { return *reinterpret_cast<CPU*>(c); }
const CPU& cpu(const NxCpu* c) { return *reinterpret_cast<const CPU*>(c); }
HleFn guest_fn(NxGuestFn fn) { return reinterpret_cast<HleFn>(fn); }

// ---- small text files ------------------------------------------------------------------------------------------

std::string trimmed(std::string_view s) {
    const char* ws = " \t\r\n";
    const size_t a = s.find_first_not_of(ws);
    return a == std::string_view::npos ? std::string() : std::string(s.substr(a, s.find_last_not_of(ws) - a + 1));
}

std::vector<std::string> split(std::string_view s, char sep) {
    std::vector<std::string> out;
    while (!s.empty()) {
        const size_t n = s.find(sep);
        if (std::string t = trimmed(s.substr(0, n)); !t.empty()) out.push_back(std::move(t));
        s = n == std::string_view::npos ? std::string_view() : s.substr(n + 1);
    }
    return out;
}

std::vector<std::string> read_lines(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return split(std::string(std::istreambuf_iterator<char>(f), {}), '\n');
}

// Whole or not at all: a crash while writing leaves the old file.
bool write_lines(const fs::path& p, const std::vector<std::string>& lines) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        for (const std::string& l : lines) f << l << '\n';
        if (!f.flush()) return false;
    }
    fs::rename(tmp, p, ec);
    return !ec;
}

// ---- which plugins ---------------------------------------------------------------------------------------------

fs::path data_root() { return u8(plat::data_root()); }
fs::path allowed_file() { return data_root() / "plugins.txt"; }

std::vector<fs::path> libraries(const fs::path& mod_dir) {
    std::vector<fs::path> out;
    if (!kExtension) return out;
    std::error_code ec;
    for (fs::directory_iterator it(mod_dir / "plugin", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (it->is_regular_file(fec) && it->path().extension() == kExtension) out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());  // a folder's own order differs between PCs, and overrides depend on it
    return out;
}

// ---- the table -------------------------------------------------------------------------------------------------

void api_log(const NxPluginApi* api, const char* fmt, ...) {
    char line[1536];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log("[%s] %s", self(api).mod.c_str(), line);
}

void api_notice(const char* utf8) {
    if (utf8 && *utf8) overlay::notify(utf8);
}

std::mutex g_settings_lock;

fs::path settings_file(const NxPluginApi* api) {
    return u8(g_data_dir) / "mod-settings" / u8(self(api).mod + ".ini");
}

bool setting_key_ok(const char* key) { return key && *key && !std::strpbrk(key, "=\r\n") && trimmed(key) == key; }

int api_setting_get(const NxPluginApi* api, const char* key, char* out, size_t cap) {
    if (!setting_key_ok(key)) return 0;
    std::lock_guard lk(g_settings_lock);
    const std::string prefix = std::string(key) + "=";
    for (const std::string& l : read_lines(settings_file(api))) {
        if (l.rfind(prefix, 0) != 0) continue;
        if (out && cap) std::snprintf(out, cap, "%s", l.c_str() + prefix.size());
        return 1;
    }
    return 0;
}

int api_setting_set(const NxPluginApi* api, const char* key, const char* value) {
    if (!setting_key_ok(key) || (value && std::strpbrk(value, "\r\n"))) return 0;
    std::lock_guard lk(g_settings_lock);
    const std::string prefix = std::string(key) + "=";
    std::vector<std::string> lines = read_lines(settings_file(api));
    std::erase_if(lines, [&](const std::string& l) { return l.rfind(prefix, 0) == 0; });
    if (value) lines.push_back(prefix + value);
    return write_lines(settings_file(api), lines);
}

uint64_t api_guest_alloc(size_t size) {
    static std::mutex lock;
    static size_t used = 0;
    std::lock_guard lk(lock);
    if (!size || size > kGuestAllocMax) return 0;
    size = (size + 0xFFF) & ~size_t(0xFFF);
    if (used + size > kGuestAllocMax) return 0;
    used += size;
    return kernel_alloc(size);
}

const void* api_extension(const NxPluginApi*, const char*, uint32_t) { return nullptr; }

uint64_t api_guest_symbol(const char* name) { return name ? find_symbol(name) : 0; }
uint64_t api_module_base(const char* name) { return name ? module_base(name) : 0; }

// The registration entries: `list` of the plugin that is starting, refused at any other time.
template <typename T>
int enlist(std::vector<T> Hooks::*list, T entry, bool valid, const char* what) {
    if (!g_registering || !valid) {
        log("plugin: %s refused: %s", what, valid ? "only from nx_plugin_init" : "a null argument");
        return 0;
    }
    (g_registering->*list).push_back(std::move(entry));
    return 1;
}

int api_override_symbol(const char* name, NxGuestFn fn) {
    return enlist(&Hooks::symbols, {std::string(name ? name : ""), guest_fn(fn)}, name && *name && fn,
                  "override_symbol");
}
int api_on_game_loaded(void (*cb)(void*), void* user) {
    return enlist(&Hooks::game_loaded, {cb, user}, cb != nullptr, "on_game_loaded");
}
int api_on_module_loaded(void (*cb)(const char*, uint64_t, uint64_t, void*), void* user) {
    return enlist(&Hooks::module_loaded, {cb, user}, cb != nullptr, "on_module_loaded");
}
int api_on_guest_frame(void (*cb)(NxCpu*, uint64_t, void*), void* user) {
    return enlist(&Hooks::frame, {cb, user}, cb != nullptr, "on_guest_frame");
}
int api_on_exit(void (*cb)(void*), void* user) {
    return enlist(&Hooks::exit, {cb, user}, cb != nullptr, "on_exit");
}

int api_override_address(uint64_t addr, NxGuestFn fn, uint64_t* original) {
    const uint64_t before = fn && g_modules_loaded ? hook_address(addr, guest_fn(fn)) : 0;
    if (!before) {
        log("plugin: override_address(%s) refused: %s", describe(addr).c_str(),
            g_modules_loaded ? "no function starts there" : "the game is not loaded yet");
        return 0;
    }
    if (original) *original = before;
    return 1;
}

uint64_t api_call(NxCpu* c, uint64_t addr, int n, ...) {
    if (n < 0 || n > 8) fatal("plugin: call with %d arguments (0 to 8)", n);
    va_list ap;
    va_start(ap, n);
    for (int k = 0; k < n; k++) c->x[k] = va_arg(ap, uint64_t);
    va_end(ap);
    call(cpu(c), addr);
    return c->x[0];
}

uint64_t api_call_original(NxCpu* c, const char* name) {
    call_without_overrides(cpu(c), name);
    return c->x[0];
}

int api_unwinding(const NxCpu* c) { return cpu(c).unwinding; }

NxCpu* api_current_cpu() {
    CPU* c = active_fiber_cpu();
    if (!c)
        if (KThread* t = self_thread()) c = &t->ctx;
    return reinterpret_cast<NxCpu*>(c);
}

uint64_t api_sp_get(const NxCpu* c) { return cpu(c).x[31]; }
void api_sp_set(NxCpu* c, uint64_t sp) { cpu(c).x[31] = sp; }

int api_vreg_get(const NxCpu* c, int n, void* out16) {
    if (!c || !out16 || n < 0 || n > 31) return 0;
    std::memcpy(out16, &cpu(c).v[n], 16);
    return 1;
}
int api_vreg_set(NxCpu* c, int n, const void* in16) {
    if (!c || !in16 || n < 0 || n > 31) return 0;
    std::memcpy(&cpu(c).v[n], in16, 16);
    return 1;
}

NxPluginApi make_api(const Plugin& p) {
    NxPluginApi a{};
    a.size = sizeof a;
    a.version = NX_PLUGIN_API_VERSION;
    a.runtime_version = NX_VERSION_STRING;
    a.game_id = game::kInfo.id;
    a.game_version = g_game_version.c_str();
    a.program_id = game::kInfo.program_id;
    a.mod_name = p.mod.c_str();
    a.mod_dir = p.dir.c_str();
    a.data_dir = g_data_dir.c_str();
    a.guest_base = 0;  // guest addresses are host addresses here
    a.log = api_log;
    a.notice = api_notice;
    a.setting_get = api_setting_get;
    a.setting_set = api_setting_set;
    a.guest_alloc = api_guest_alloc;
    a.extension = api_extension;
    a.guest_symbol = api_guest_symbol;
    a.module_base = api_module_base;
    a.override_symbol = api_override_symbol;
    a.on_game_loaded = api_on_game_loaded;
    a.on_module_loaded = api_on_module_loaded;
    a.on_guest_frame = api_on_guest_frame;
    a.on_exit = api_on_exit;
    a.override_address = api_override_address;
    a.call = api_call;
    a.call_original = api_call_original;
    a.unwinding = api_unwinding;
    a.current_cpu = api_current_cpu;
    a.sp_get = api_sp_get;
    a.sp_set = api_sp_set;
    a.vreg_get = api_vreg_get;
    a.vreg_set = api_vreg_set;
    return a;
}

// ---- loading ---------------------------------------------------------------------------------------------------

// The library's nx_plugin_init, or null with why filled in. The library is never closed again: it may have started a
// thread. (path is absolute, so the libraries a plugin brings along are found next to it on Windows.)
NxPluginInit open_library(const fs::path& path, std::string& why) {
#if defined(_WIN32)
    HMODULE m = LoadLibraryExW(path.wstring().c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) {
        why = "Windows could not load it (error " + std::to_string(GetLastError()) + ")";
        return nullptr;
    }
    auto init = reinterpret_cast<NxPluginInit>(reinterpret_cast<void*>(GetProcAddress(m, NX_PLUGIN_INIT_NAME)));
#elif defined(__linux__) && !defined(__ANDROID__)
    void* m = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m) {
        const char* e = dlerror();
        why = e ? e : "dlopen failed";
        return nullptr;
    }
    auto init = reinterpret_cast<NxPluginInit>(dlsym(m, NX_PLUGIN_INIT_NAME));
#else
    (void)path;
    NxPluginInit init = nullptr;
#endif
    if (!init) why = "it has no " NX_PLUGIN_INIT_NAME;
    return init;
}

template <typename T>
void append(std::vector<T>& to, std::vector<T>& from) {
    to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
}

void load_one(const std::string& mod, const fs::path& dir, const fs::path& file) {
    const std::string name = mod + "/plugin/" + str(file.filename());
    log("plugin: loading %s", name.c_str());  // before it runs: the log of a crash names it
    std::string why;
    if (NxPluginInit init = open_library(file, why)) {
        auto p = std::make_unique<Plugin>();
        p->mod = mod;
        p->dir = str(dir);
        p->api = make_api(*p);
        Hooks hooks;
        const char* message = nullptr;
        g_registering = &hooks;
        const int code = init(&p->api, &message);
        g_registering = nullptr;
        g_plugins.push_back(std::move(p));
        if (code == 0) {
            for (auto& [symbol, fn] : hooks.symbols) override_symbol(symbol, fn);
            append(g_hooks.game_loaded, hooks.game_loaded);
            append(g_hooks.module_loaded, hooks.module_loaded);
            append(g_hooks.frame, hooks.frame);
            append(g_hooks.exit, hooks.exit);
            log("plugin: %s runs (%zu symbols)", name.c_str(), hooks.symbols.size());
            return;
        }
        why = message && *message ? message : "it declined (code " + std::to_string(code) + ")";
    }
    log("plugin: %s does not run: %s", name.c_str(), why.c_str());
    overlay::notify(("Mod " + mod + " does not run: " + why).c_str());
}

}  // namespace

// ---- the launcher ----------------------------------------------------------------------------------------------

bool has_code(const std::string& mod) {
    const fs::path mods = data_root() / "mods";
    return !libraries(mods / u8(mod)).empty() || !libraries(mods / u8("-" + mod)).empty();
}

bool allowed(const std::string& mod) {
    const std::vector<std::string> list = read_lines(allowed_file());
    return std::find(list.begin(), list.end(), mod) != list.end();
}

bool set_allowed(const std::string& mod, bool on) {
    std::vector<std::string> list = read_lines(allowed_file());
    const size_t before = list.size();
    std::erase(list, mod);
    if (!on && list.size() == before) return true;
    if (on) list.push_back(mod);
    return write_lines(allowed_file(), list);
}

// ---- the game's life -------------------------------------------------------------------------------------------

void load() {
    if (!kExtension) return;
    std::error_code ec;
    const fs::path root = fs::absolute(data_root(), ec);
    std::vector<fs::path> mods;
    for (fs::directory_iterator it(root / "mods", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = str(it->path().filename());
        std::error_code dec;
        if (name[0] != '.' && name[0] != '-' && it->is_directory(dec)) mods.push_back(it->path());
    }
    std::sort(mods.begin(), mods.end());

    const char* env = std::getenv("NX_PLUGINS");
    const char* none = std::getenv("NX_NO_PLUGINS");
    const std::vector<std::string> env_list = split(env ? env : "", ',');
    g_data_dir = str(root);
    // What the game build wrote after checking the files' build id. The launcher's own answer can be a guess.
    for (const std::string& l : read_lines(root / "game" / "build-id.txt"))
        if (l.rfind("version ", 0) == 0) g_game_version = l.substr(8);
    for (const fs::path& dir : mods) {
        const std::string mod = str(dir.filename());
        const std::vector<fs::path> files = libraries(dir);
        if (files.empty()) continue;
        if (none && std::strcmp(none, "1") == 0) {
            log("plugin: %s not loaded: NX_NO_PLUGINS=1", mod.c_str());
        } else if (!allowed(mod) && std::find(env_list.begin(), env_list.end(), mod) == env_list.end()) {
            log("plugin: %s brings code and is not allowed to run it (plugins.txt, NX_PLUGINS)", mod.c_str());
        } else {
            for (const fs::path& f : files) load_one(mod, dir, f);
        }
    }
}

void game_loaded() {
    g_modules_loaded = true;
    for (const auto& cb : g_hooks.game_loaded) cb.fn(cb.user);
}

void module_loaded(const char* name, uint64_t base, uint64_t size) {
    for (const auto& cb : g_hooks.module_loaded) cb.fn(name, base, size, cb.user);
}

void guest_frame(CPU& c, uint64_t frame) {
    for (const auto& cb : g_hooks.frame) {
        cb.fn(reinterpret_cast<NxCpu*>(&c), frame, cb.user);
        if (c.unwinding) return;
    }
}

void on_exit() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
    for (const auto& cb : g_hooks.exit) cb.fn(cb.user);
}

}  // namespace nx::plugins
