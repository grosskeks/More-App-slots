MIT LICENSE
# VISE More Tiles

![icon](icon.png)

**Short summary:** A tiny VISE plugin for GTA VI (Larp, core 1.0.1) that raises the phone app registry from 32 to 64 custom tiles and removes the stock-screen clone collision, so many modded phone apps can coexist on the home screen.

## Full description

VISE phone apps register a tile on the iFruit home screen by cloning a stock app's screen. Vanilla VISE core (1.0.1) has three limits that break multi-app setups:

1. The app registry holds only **32 entries** — the 33rd `app_add` fails with `out_of_memory`.
2. `app_add` **rejects a second tile cloning a stock screen** that is already cloned (`already_registered`), so apps fight over the ~10 stock screens.
3. The home-app snapshot scratch buffer is sized for 32 entries.
portwatch-verify-tibxhjgkx6z2
**VISE More Tiles** fixes all three, in memory only:

- Relocates the app registry to a new **64-entry buffer** (18 verified code-cave stubs redirect every registry base computation; end pointers and memset sizes raised `0x700 → 0xE00`).
- Relocates the snapshot scratch buffer likewise and raises its kept-count cap, so `home_apps()` reports all tiles correctly.
- NOPs the two stock-clone collision jumps in `app_add` (unique pattern scan, both jumps verified to share one in-module reject target), so several tiles may share a stock screen.

The home grid itself is untouched: it already pages (16 per page via multipage). Tiles past the first page appear on later home-screen pages.

### Safety

- **Fail-safe:** every patch site is byte-verified against the expected instruction for this exact core build before anything is written. Any mismatch aborts that patch group and logs why — the game is never half-patched.
- **In-memory only:** patches vanish when the process exits. The stub page/buffers are intentionally leaked for the same reason (live code jumps into them).
- **Build-specific:** targets Larp `vise_core.dll` **1.0.1** (game build 1.0.2.1). On any other core build it logs the mismatch and patches nothing (the stock-collision NOP may still apply if its pattern uniquely matches).

### Compatibility

- Works with apps built with the session-only stock-screen **queue** (check which screens are already cloned → take first free → never save the pick): see the `vise-phone-app` skill's "Stock screen queue" section. With the queue + this mod, first-come-first-served allocation is clean and apps survive phone close/reopen.
- Hardcoded apps (e.g. OberDriver cloning Settings) are respected: the queue sees Settings as taken and picks another screen.
- Without this mod you are capped at 32 registered tiles and cannot share clones; with it, 64 tiles and shared clones are fine.

### Install

Copy `vise-more-tiles.asi` into `<port>\plugins\` (e.g. `D:\gt\Larp\bin\plugins\`) and restart the game. Confirm in `vise.log`:

```
[vise_more_tiles] stock-clone collision check NOPed ...
[vise_more_tiles] phone tile capacity raised: registry relocated to 64 entries ...
[vise_more_tiles] loaded
```

### Build from source

```bat
"D:\Games\vscode\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
cl /nologo /LD /O2 /std:c++20 /EHsc /I"<SDK>\include" plugin.cpp /Fe:vise-more-tiles.asi /link user32.lib
```

Test offline: `bin\vise-sdk-host.exe vise-more-tiles.asi` (loads, ticks, logs waiting-for-core in the offline host, clean unload).

### Files

- `vise-more-tiles.asi` — the plugin (drop into `plugins\`)
- `plugin.cpp` — source
- `icon.png` (256×256), `banner.png` (1920×1080) — artwork

---

## GitHub description (copy-paste)

**Repo description:**
More phone app tiles for GTA VI with VISE — raises the app registry 32 → 64, removes the stock-screen clone collision, multi-app queue compatible.

**Repo README:**

# VISE More Tiles

More phone app tiles for GTA VI (VISE, Larp core 1.0.1): registry 32 → 64 custom apps, stock-clone collision removed, snapshot relocated. In-memory, pattern-verified, fail-safe patches — nothing touches disk.

Vanilla VISE caps phone apps at 32 registered tiles and rejects a second tile cloning an already-cloned stock screen, so multi-app setups collide. This plugin relocates the registry and snapshot buffer to 64 entries via verified code caves and NOPs the collision check, so many modded apps coexist — especially with session-only stock-screen queue apps (first-free pick, never saved).

Install: drop `vise-more-tiles.asi` into `plugins\` and restart. Build: MSVC `cl /LD /O2 /std:c++20` against the VISE SDK (see README). Companion guide: the `vise-phone-app` skill (tile appearance, stock-screen queue, never-revert-to-stock launch detection, handset UI).
