// Unit test of native plugins (runtime/src/plugin.cpp) with the real loader (runtime/src/loader.cpp): links a made-up
// main, loads a made-up NRO, and runs plugin_probe.c on them. Usage: plugin_test <probe library> <declining library>.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include <nx/game.h>
#include <nx/runtime.h>

#include "crash_recovery.h"
#include "frametrace.h"
#include "kernel.h"
#include "nvn/nvn_ultrawide.h"
#include "nvn/nvn_vk.h"
#include "platform.h"
#include "plugin.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/mman.h>
#endif

namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);           \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

// ---- the rest of the runtime, as far as the loader and the plugins use it ---------------------------------------

static std::string g_root, g_log;
static nx::KThread g_thread;

namespace nx::game {
const Info kInfo = {"test", "Test", 0x0100, "", "", 0};
}

namespace nx::plat {
std::string data_root() { return g_root; }
void log_line(const char* line) {
    std::printf("%s\n", line);
    g_log += line;
    g_log += '\n';
}
FILE* fopen_utf8(const std::string& path, const char* mode) { return std::fopen(path.c_str(), mode); }
void exit_process(int code) { std::exit(code ? code : 1); }
bool commit(uint64_t addr, uint64_t size) {
#if defined(_WIN32)
    return VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return mmap(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == reinterpret_cast<void*>(addr);
#endif
}
}  // namespace nx::plat

namespace nx {
bool commit(uint64_t addr, uint64_t size) { return plat::commit(addr, size); }
void decommit(uint64_t addr, uint64_t size) {
#if defined(_WIN32)
    (void)size;
    VirtualFree(reinterpret_cast<void*>(addr), 0, MEM_RELEASE);
#else
    munmap(reinterpret_cast<void*>(addr), size);
#endif
}
void vm_set(uint64_t, uint64_t, uint32_t, uint32_t) {}
uint64_t heap_size() { return 0; }
KThread* self_thread() { return &g_thread; }
CPU* active_fiber_cpu() { return nullptr; }
void backtrace(CPU&) {}
uint64_t kernel_alloc(uint64_t size, uint64_t) {
    static uint64_t next = kKernelBase;
    const uint64_t a = next;
    next += (size + 0xFFFF) & ~0xFFFFull;  // Windows reserves in 64 KiB steps
    return commit(a, size) ? a : 0;
}
}  // namespace nx

namespace nx::overlay {
void notify(const char* text) { plat::log_line((std::string("notice: ") + text).c_str()); }
}
namespace nx::crash_recovery {
void record_fatal(const char*) {}
void set_active_nro(const char*) {}
}
namespace nx::ft {
std::atomic<uint64_t> g_counter[kCount];
}
namespace nx::nvn {
float uw_factor() { return 1.0f; }
void uw_register_mps_view_volume(uint64_t) {}
void gpu_sync_and_trim() {}
}

// ---- the made-up game --------------------------------------------------------------------------------------------

using nx::CPU;

static void hle_probe(CPU& c) {
    CHECK(std::strcmp(nx::hle_current_name(), "probe_hle") == 0);
    c.x[0] += 1;
}
NX_HLE("probe_hle", hle_probe);
NX_HLE("probe_replace", hle_probe);

static void guest_nop(CPU&) {}
static void guest_game(CPU& c) { c.x[0] += 2; }
static void guest_virtual(CPU& c) { c.x[0] += 5; }
static void guest_throws(CPU& c) { c.x[0] = 77, c.unwinding = 1; }
static void guest_nro(CPU& c) { c.x[0] = 6; }

// main: text 0..0x1000, data 0x1000 (the GOT). Six imports and exports, each with a GOT slot.
static const nx::FuncEntry kMainFuncs[] = {
    {0x00, guest_nop}, {0x20, guest_game}, {0x40, guest_virtual}, {0x60, guest_throws}};
static const nx::Symbol kMainSymbols[] = {
    {"probe_hle", 0, 0, 2, 1, 1},     {"probe_game", 0x20, 4, 2, 1, 0},   {"probe_replace", 0, 0, 2, 1, 1},
    {"probe_unknown", 0, 0, 2, 1, 1}, {"probe_throws", 0x60, 4, 2, 1, 0}, {"probe_declined", 0x20, 4, 2, 1, 0}};
static const nx::Reloc kMainRelocs[] = {
    {0x1000, nx::R_AARCH64_JUMP_SLOT, 0, 0}, {0x1008, nx::R_AARCH64_JUMP_SLOT, 1, 0},
    {0x1010, nx::R_AARCH64_JUMP_SLOT, 2, 0}, {0x1018, nx::R_AARCH64_JUMP_SLOT, 3, 0},
    {0x1020, nx::R_AARCH64_JUMP_SLOT, 4, 0}, {0x1028, nx::R_AARCH64_JUMP_SLOT, 5, 0}};
static nx::ModuleInfo main_info() {
    nx::ModuleInfo m{};
    m.name = "main", m.base = nx::kModuleBase, m.text_size = 0x1000, m.data = 0x1000, m.data_size = 0x1000, m.bss = 0x2000;
    m.funcs = kMainFuncs, m.func_count = std::size(kMainFuncs);
    m.symbols = kMainSymbols, m.symbol_count = std::size(kMainSymbols);
    m.relocs = kMainRelocs, m.reloc_count = std::size(kMainRelocs);
    return m;
}

// The NRO: refers to an override by symbol and has a function hooked by address.
static const nx::FuncEntry kNroFuncs[] = {{0x10, guest_nro}};
static const nx::Symbol kNroSymbols[] = {{"probe_game", 0, 0, 2, 1, 1}};
static const nx::Reloc kNroRelocs[] = {{0x1000, nx::R_AARCH64_JUMP_SLOT, 0, 0}};
static nx::ModuleInfo nro_info() {
    nx::ModuleInfo m{};
    m.name = "nro", m.text_size = 0x1000, m.data = 0x1000, m.data_size = 0x1000, m.bss = 0x2000;
    m.funcs = kNroFuncs, m.func_count = 1, m.symbols = kNroSymbols, m.symbol_count = 1;
    m.relocs = kNroRelocs, m.reloc_count = 1;
    return m;
}

static CPU& cpu() { return g_thread.ctx; }
static uint64_t run(uint64_t addr, uint64_t x0) {
    cpu().x[0] = x0;
    nx::call(cpu(), addr);
    return cpu().x[0];
}
static uint64_t got(uint64_t slot) { return nx::ld<uint64_t>(slot); }

static void put_mod(const char* name, const char* library) {
    const fs::path dir = fs::path(g_root) / "mods" / name / "plugin";
    fs::create_directories(dir);
    fs::copy_file(library, dir / fs::path(library).filename(), fs::copy_options::overwrite_existing);
}

static int probe_result(const char* library) {
    const std::string file = fs::path(library).filename().string();
#if defined(_WIN32)
    HMODULE m = GetModuleHandleA(file.c_str());
    auto fn = m ? reinterpret_cast<int (*)()>(reinterpret_cast<void*>(GetProcAddress(m, "probe_result"))) : nullptr;
#else
    void* m = dlopen((g_root + "/mods/probe/plugin/" + file).c_str(), RTLD_NOW | RTLD_NOLOAD);
    auto fn = m ? reinterpret_cast<int (*)()>(dlsym(m, "probe_result")) : nullptr;
#endif
    return fn ? fn() : -2;
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const char *probe = argv[1], *declining = argv[2];
    const fs::path root = fs::temp_directory_path() / "nx_plugin_test";
    fs::remove_all(root);
    g_root = root.generic_string();
    fs::create_directories(root / "analysis");
    fs::create_directories(root / "game");
    std::ofstream(root / "analysis" / "main.bin", std::ios::binary) << std::string(0x2000, '\0');
    std::ofstream(root / "game" / "build-id.txt") << "kit 1\nversion 1.1.1\n";

    // Who may run: "asks" is not allowed, "-off" is allowed but off, the others are allowed in one way each.
    put_mod("asks", probe);
    put_mod("-off", probe);
    put_mod("declines", declining);
    put_mod("probe", probe);
    fs::create_directories(root / "mods" / "textures" / "romfs");
    CHECK(nx::plugins::has_code("asks") && nx::plugins::has_code("off") && !nx::plugins::has_code("textures"));
    CHECK(!nx::plugins::allowed("probe"));
    CHECK(nx::plugins::set_allowed("off", true) && nx::plugins::set_allowed("probe", true));
    CHECK(nx::plugins::set_allowed("asks", true) && nx::plugins::set_allowed("asks", false));
    CHECK(nx::plugins::allowed("probe") && !nx::plugins::allowed("asks") && nx::plugins::allowed("off"));
#if defined(_WIN32)
    _putenv_s("NX_PLUGINS", " declines , nobody");
#else
    setenv("NX_PLUGINS", " declines , nobody", 1);
#endif

    static const nx::ModuleInfo main_mod = main_info(), nro_mod = nro_info();
    const nx::ModuleInfo* mods[] = {&main_mod};
    const uint64_t early = nx::hle_address("probe_replace");  // handed out before the plugin overrides it
    nx::plugins::load();
    nx::load_modules(mods, 1, g_root + "/analysis");
    nx::plugins::game_loaded();
    const auto logged = [](const char* s) { return g_log.find(s) != std::string::npos; };
    CHECK(logged("[probe] init ok") && logged("notice: probe"));
    CHECK(logged("asks brings code and is not allowed") && !logged("loading asks") && !logged("loading -off"));
    CHECK(logged("does not run: declined on purpose"));
    CHECK(logged("override probe_hle: 1 references") && !logged("override probe_declined"));

    // By symbol: over the runtime's replacement, over the game's own function, in place of one, over nothing.
    const uint64_t base = nx::kModuleBase;
    CHECK(run(got(base + 0x1000), 10) == 1011);
    CHECK(run(got(base + 0x1008), 10) == 2012);
    CHECK(run(got(base + 0x1010), 10) == 3000 && run(early, 10) == 3000);
    CHECK(run(got(base + 0x1018), 10) == 4000);
    CHECK(run(got(base + 0x1028), 10) == 12);  // the declined plugin's
    CHECK(run(base + 0x20, 10) == 12);         // the function itself is untouched
    // A guest exception passes through an override.
    CHECK(run(got(base + 0x1020), 0) == 77 && cpu().unwinding == 1);
    cpu().unwinding = 0;
    // By address.
    CHECK(run(base + 0x40, 10) == 5015);

    // An NRO, loaded, unloaded and loaded again: linked to the override, hooked by address each time.
    alignas(16) static uint8_t image[0x2000] = {};
    for (int round = 1; round <= 2; round++) {
        uint64_t slot = 0;
        const uint64_t nro = nx::load_dynamic_module(cpu(), &nro_mod, &slot, reinterpret_cast<uint64_t>(image), 0x2000);
        CHECK(run(got(nro + 0x1000), 10) == 2012);
        CHECK(run(nro + 0x10, 0) == 6006);
        CHECK(nx::module_base("nro") == nro);
        nx::unload_dynamic_module(cpu(), nro);
        CHECK(nx::module_base("nro") == 0);
        CHECK(probe_result(probe) == round);
    }

    cpu().x[31] = 0x5000;
    nx::plugins::guest_frame(cpu(), 7);
    CHECK(cpu().x[1] == 1 && cpu().x[31] == 0x5000);
    nx::plugins::on_exit();
    nx::plugins::on_exit();  // once only
    std::ifstream settings(root / "mod-settings" / "probe.ini");
    std::string line;
    CHECK(std::getline(settings, line) && line == "exits=once" && !std::getline(settings, line));

    std::printf("plugin: %s\n", g_failures ? "FAILED" : "ok");
    return g_failures != 0;
}
