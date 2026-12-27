# Native plugins

A mod can bring code of its own: a shared library that replaces or wraps functions of the game and of the runtime. The
API is one C header, [`runtime/include/nx/nx_plugin.h`](../runtime/include/nx/nx_plugin.h). A plugin links against
nothing of the runtime and can be written in any language that makes a C library.

Windows and Linux only.

## Installing one

```text
<data folder>/mods/<mod>/plugin/<any name>.dll      (.so on Linux)
<data folder>/mods/<mod>/romfs/...                  (optional: the mod's files, as before)
```

A plugin is a program with the same access to the PC as the player, so it never runs just because it was unpacked into
`mods/`. The mod has to be on, and allowed in one of these ways:

- the launcher: **Mods**, the switch **"\<mod\>: run its code"** under the mod
- `plugins.txt` in the data folder: the names of the allowed mods, one per line (the launcher's switch writes it)
- `NX_PLUGINS=a,b` in the environment, for one start of the game

`NX_NO_PLUGINS=1` starts without any. Removing a mod in the launcher also withdraws its permission. `nx.log` says for
each plugin whether it ran, and why not.

Mods load in name order, and the libraries of one mod too. When two plugins override the same symbol, the later one has
it.

## Writing one

[`tools/plugin/example_plugin.c`](../tools/plugin/example_plugin.c) is a complete example. The library exports
`nx_plugin_init`, gets a table of functions and registers what it wants:

```c
NX_PLUGIN_EXPORT int nx_plugin_init(const NxPluginApi *api, const char **message);
```

Returning anything but 0 declines: nothing it registered is kept, and `*message` is shown to the player.

### What can be overridden

| | Reaches | Does not reach |
| --- | --- | --- |
| `override_symbol(name, fn)` | every reference by symbol: imports from another module, and calls through the PLT | direct calls inside one module |
| `override_address(addr, fn, &original)` | calls through a pointer: virtual functions, callbacks | direct calls |

The recompiler turns a direct call into a direct C++ call, so nothing can come between. `nx.log` lists how many
references each overridden symbol has in the modules loaded at start; 0 means that only a module loaded later (an NRO)
can use it.

An override gets the guest's registers and leaves the result in them:

```c
static void over(NxCpu *c) {
    uint64_t result = api->call_original(c, "symbol");  // what runs without plugins
    if (api->unwinding(c)) return;                      // a guest exception passes through: return at once
    c->x[0] = result + 1;
}
```

`call_original` runs the runtime's replacement when there is one, else the game's function. To reach the game's own
function past the runtime's replacement, use `call` with the address from `guest_symbol`.

### Rules

- Guest code may only be called on a guest thread: in an override, in `on_guest_frame`, in `on_module_loaded`. A thread
  of the plugin's own hands its work over to one of these.
- Reach guest memory through `nx_guest_ptr(api, address)`, and the stack pointer through `sp_get` and `sp_set`: neither
  has to be where this runtime keeps it when another one offers the same API.
- Look at `unwinding` after every call into guest code.
- Do not throw C++ exceptions or panic out of a callback.
- A module that is loaded again is a new one: repeat `override_address` in `on_module_loaded`.
- Addresses differ between versions of the game. `game_version` is what the game build found in the player's files, and
  empty when it is not known: decline rather than guess.

### Compatibility

The table only grows at its end, and `NX_PLUGIN_API_VERSION` rises with it. Test for a newer entry with
`NX_PLUGIN_HAS(api, entry)`. `extension(name, version)` is for interfaces outside the table; there are none yet.

## Tests

`tests/plugin_test.cpp` runs the real loader on a made-up game with a plugin that uses the whole table
(`tests/plugin_probe.c`). It needs no game files:

```sh
cmake -S . -B private/mps/build -G Ninja -DNX_GAME=mps -DNX_TESTS=ON
cmake --build private/mps/build --target plugin_test plugin_probe plugin_probe_declines
ctest --test-dir private/mps/build -R plugin --output-on-failure
```
