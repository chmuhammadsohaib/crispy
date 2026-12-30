# The app

Crispy.app keeps your library, runs games through [`crispy.sh`](launcher.md) and shows each run's log.


![Crispy with a game selected](images/app-library.png)

## Add and play a game

1. **Add Game…**, and pick the game's `.exe`; or drag the file onto the library. Pick the game's own program if it starts
   on its own, else its launcher.
2. Select the game and click **Play**. **Stop** ends that program and what it started, not the rest of the bottle.
3. Right-click a game to show it in Finder, open its bottle's C: drive or remove it from the library.

Several games and launchers can run at once.

A game that needs an installer or comes from a store: **Install Software** in the sidebar takes an `.exe` or `.msi`, runs
it in the bottle you choose and offers the programs it installed. Store launchers are installed the same way, with the
installer from their maker.

## Bottles

A bottle is a Windows environment of its own: a C: drive, a registry and the programs installed in it. Games use
**Default** unless you choose another.

| Action | What it does |
|---|---|
| New Bottle… | Makes and sets up a bottle, with the recommended dependencies if you like |
| Import Prefix… | Lists a Wine prefix you already have, where it is. Removing it only takes it off the list |
| Clone… | A copy that takes no extra space until the two differ |
| Rename…, Delete… | Deleting moves it to the Trash |
| Install Dependencies… | See below |
| Retina (full resolution) | On: programs see the display's pixels. Off: its points, scaled up by macOS |
| Quit All Apps | Ends every Windows program in the bottle |

**Shortcuts become launchers.** When an installer or a store puts a shortcut in the bottle's Start menu or on its
desktop, Crispy adds that program to the library. An entry you remove stays removed. Setup & Tools has the switch.

A bottle's Documents, Downloads, Music, Pictures and Videos are the Mac's. Its Desktop is its own.

### Dependencies

What many Windows programs expect to find. Crispy downloads each from its publisher and checks its size and SHA-256.

| Dependency | Contents |
|---|---|
| Core fonts | Arial, Times New Roman, Courier New, Verdana and the other core web fonts |
| Wine Mono | .NET Framework programs |
| Wine Gecko | The HTML view of older programs (32-bit) |
| Visual C++ | The 2005 to 2022 runtimes, x86 and x64 |
| DirectX extras | D3DX 9, 10 and 11, D3DCompiler, and the older audio libraries |

### The Wine menu

Wine's own tools for the selected game's bottle: Wine Configuration (⇧⌘,), Registry Editor (⇧⌘R), Control Panel, Task
Manager, Command Prompt, File Explorer, the uninstaller, the C: drive (⇧⌘C), the drive letters, **Simulate Restart** and
**Update Bottle**.

## Settings of a game

| Setting | Variable | Default | What it does |
|---|---|---|---|
| Bottle | `WINEPREFIX` | Default | Where the game runs |
| Graphics API | `KK_D3D12`, `KK_DXVK_MODE` | Auto | [Below](#graphics) |
| Upscaling (FSR 3.1) | `KK_AMD_FSR` | MetalFX | MetalFX or the game's own AMD library |
| HDR | `DXVK_HDR` | on | Offers HDR in Direct3D games |
| Metal HUD | `MTL_HUD_ENABLED`, `KK_HUD_EXE` | the global switch | Frame rate and times |
| Game Mode | `KK_GAME_MODE` | the global switch | macOS Game Mode while it runs |

Under **Advanced**:

| Setting | Variable | Default | What it does |
|---|---|---|---|
| DLSS identity | `KK_D3D12_DLSS` | on | Direct3D games see an NVIDIA GPU, so they offer DLSS |
| Identical output | `KK_EXACT` | off | Turns off optimizations that can change a pixel, for comparisons |
| GPU-built indirect draws | `KK_ICB_DRAWS` | on for DOOM: The Dark Ages | Counted draws built on the GPU in one pass |
| Pace frame generation | `KK_PACE_PRESENTS` | off | Spaces generated and real frames evenly; experimental |
| FSR pacing thread | `KK_FFX_PACING` | off | Presents FSR's generated frames from a thread of its own |
| 64-bit atomics | `KK_ATOMIC64_EMULATION` | off | For games that need them; slower |
| msync | `WINEMSYNC` | the global switch | Faster synchronization in this game's Wine session |
| Verbose log | `WINEDEBUG` | off | Wine's errors and the game's debug output |
| Arguments | | | For the game's command line |
| Extra environment | | | `NAME=value` lines; they win over every setting above |

### Graphics

**Auto** reads the program at each start and shows what it found:

| The program uses | Mode |
|---|---|
| Direct3D 12 | D3D12: vkd3d-proton |
| Direct3D 11 or 10 | DXVK |
| Direct3D 9 | Wine's own Direct3D |
| Vulkan | Vulkan: straight to Crispier |
| a web view, or it is a known store launcher | Plain: Wine's own Direct3D. Games it starts get their own mode |

Choose a mode by hand when a game has several renderers and Auto picks the wrong one.

## Profiles

A profile holds the settings a game is known to need. Crispy applies it when you add a matching game; for a game already
in the library, its page offers **Apply Profile…**. Two are included: Red Dead Redemption 2 and Forza Horizon 6.

Your own go into `~/Library/Application Support/Crispy/profiles`. One with the same `id` replaces an included one.

```json
{
  "id": "my-game",
  "name": "My Game",
  "match": [
    { "exe": "Launcher.exe", "siblings": ["Game.exe"] },
    { "exe": "Game.exe" }
  ],
  "graphics": "D3D12",
  "environment": ["KK_HEAP_SIZE_MB=12288"],
  "dllOverrides": { "vcruntime140": "n,b" },
  "msync": true,
  "notes": "Shown on the game's page",
  "setup": { "dependencies": ["vcrun2022"] }
}
```

| Key | Meaning |
|---|---|
| `match` | One rule must match: `exe`, and optionally `size` in bytes, `version` (or its start) and `siblings`, files next to it. The most specific profile wins |
| `graphics` | `Auto`, `D3D12`, `DXVK`, `Vulkan` or `Plain` |
| `environment` | Lines for the game's extra environment |
| `dllOverrides` | Wine DLL overrides |
| `setup.dependencies` | `corefonts`, `mono`, `gecko`, `vcrun2005`, `vcrun2008`, `vcrun2010`, `vcrun2012`, `vcrun2013`, `vcrun2022`, `directx`; **Bottle Setup…** installs them |

## Setup & Tools

**Install**, **Set up prefix** and **System check** run the launcher's commands of the same purpose. `build.sh` has done
the first two. Below them are the global switches: Metal HUD, Game Mode, msync, FSR 3.1, shortcuts as launchers, and the
[mode](modes.md).

## Components

The version, date and SHA-256 of each part Crispy runs with: the driver, vkd3d-proton, DXVK, Wine, FEX, crispier-ngx and
crispier-ffx. **Back Up Now** copies them, and **Restore** puts a backup back, keeping the files it replaces as another
backup.

## Files

| Path | Contents | Variable that moves it |
|---|---|---|
| `~/Library/Crispy` | Everything games run with, and the bottles | `CRISPY_ROOT` |
| `~/Library/Application Support/Crispy/library.json` | The library | `CRISPY_LIBRARY` |
| `bottles.json`, `shortcuts.json` beside it | Bottles, shortcuts already seen | `CRISPY_BOTTLES`, `CRISPY_SHORTCUT_RECORD` |
| `profiles/` beside it | Your profiles | `CRISPY_PROFILES` |
| `~/Library/Logs/Crispy` | One log per run | `CRISPY_LOGS` |
| `~/Library/Caches/Crispy/deps` | Downloaded dependencies | `CRISPY_DEPS_CACHE` |
| `~/Library/Crispy/backups` | Component backups | `CRISPY_BACKUPS` |
