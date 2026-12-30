# The launcher: crispy.sh

`crispy.sh` runs Windows programs with Crispy's Wine, FEX and Crispier. The app starts every game through it, so both
behave the same. It is installed as `~/Library/Crispy/crispy.sh`.

```sh
crispy.sh run <program> [arguments...]    # run a Windows program (a Mac or a Windows path)
```

| Command | What it does |
|---|---|
| `run <program>` | Runs a program and shows its log. Ends when the program does |
| `check` | What this Mac can run, the active mode, and how the loader is signed |
| `mode [auto\|full\|noent\|profile]` | How Wine runs with SIP on or off ([modes](modes.md)) |
| `prefix` | Creates or updates a bottle: emulators, DLL overrides, the DLSS runtime |
| `hud on\|off` | Metal's performance HUD in every game |
| `gamemode on\|off\|system` | macOS Game Mode while a program runs. `status` shows it, `recover` restores it after a crash |
| `fsr metalfx\|amd` | FSR 3.1 through MetalFX, or by the game's own AMD library |
| `msync on\|off` | Faster in-process synchronization for Wine sessions started from now on |
| `d3d12 on\|off\|status [game.exe]` | Direct3D 12 for one game or for all. The app decides this by itself |
| `identity`, `install`, `upgrade`, `rollback-install` | Signing and installing Wine ([modes](modes.md)); `build.sh` runs these |
| `help` | Everything above in detail |

`hud`, `gamemode`, `fsr`, `msync`, `d3d12` and `mode` save their setting in `~/Library/Crispy/crispy.conf`. A variable set
for one run wins over it:

```sh
MTL_HUD_ENABLED=1 KK_D3D12=1 crispy.sh run "/path/to/Game.exe"
```

Several programs can run in a bottle at once. They share its Wine session, so they must agree on `msync` and on the
runtime folder; a run that doesn't is refused with the reason.

## Graphics modes

Each run is in one of three:

| Mode | Chosen by | Direct3D 12 | Direct3D 11, 10 | Direct3D 9 | Vulkan |
|---|---|---|---|---|---|
| D3D12 | `KK_D3D12=1`, or `d3d12 on` | vkd3d-proton | DXVK | Wine | Crispier |
| DXVK | `KK_DXVK_MODE=1` | Wine | DXVK | Wine | Crispier |
| Vulkan (and Plain in the app) | neither | Wine | Wine | Wine | Crispier |

The app reads the game's file and picks one ([Auto](app.md#graphics)). On the command line, name it.

vkd3d-proton and DXVK are loaded only by the game: the program itself, the `.exe` files next to it and an Unreal game's
`Binaries/Win64`. Other programs in the bottle, such as a launcher's web view, keep Wine's. The choice is kept in the
bottle's registry (`HKCU\Software\Wine\AppDefaults\<exe>`) and removed again by a run in another mode. Wine knows a
program there only by its file name, so two different games with the same `.exe` name running at once in different modes
get each other's setting.

Two kinds of games get more settings by themselves:

- **Streamline games** (an `sl.interposer.dll` near the program): what DLSS and DLSS frame generation look for.
- **DOOM: The Dark Ages:** counted draws built on the GPU, and the display's full resolution as its video mode.

## Variables

`run` reads and sets these. The default applies when a variable isn't set; a value you set wins. Crispier's own switches
have [a page of their own](driver-switches.md), and so do [crispier-ngx, crispier-ffx and the NVAPI stub](libraries.md).

### Paths

| Variable | Default | Use |
|---|---|---|
| `CRISPY_ROOT` | `~/Library/Crispy` | The runtime folder |
| `WINEPREFIX` | `$CRISPY_ROOT/prefix` | The bottle |
| `KK_DRIVER` | `$CRISPY_ROOT/driver` | The driver's folder |
| `KK_VKD3D`, `KK_DXVK` | `$CRISPY_ROOT/lib/vkd3d-proton`, `…/lib/dxvk` | Direct3D libraries |
| `KK_NGX` | `$CRISPY_ROOT/lib/crispier-ngx/nvngx.dll` | crispier-ngx |
| `KK_NGX_SIGNING` | `$CRISPY_ROOT/signing/ngx` | The local certificate it is signed with |
| `KK_FFX`, `KK_FFX_DX12` | `amd_fidelityfx_vk.dll`, `…_dx12.dll` in `$CRISPY_ROOT/lib/crispier-ffx` | crispier-ffx |
| `KK_NVAPI_STUB` | `$CRISPY_ROOT/lib/nvapi/nvapi64.dll` | The NVAPI stub |

### Any run

| Variable | Default | Use |
|---|---|---|
| `CRISPY_MODE` | the saved mode | `auto`, `full`, `noent` or `profile` |
| `CRISPY_STAGE` | `0` | `1`: run on the staged Wine, as `--stage` |
| `WINEMSYNC` | the saved setting (`0`) | msync |
| `MTL_HUD_ENABLED` | the saved setting (`0`) | Metal's HUD |
| `KK_HUD_EXE` | unset | Show the HUD only in these programs: names with commas, or `games` for the bottle's Direct3D 12 games |
| `KK_GAME_MODE` | the saved setting (`system`) | `on`, `off`, `system` |
| `KK_AMD_FSR` | the saved setting (`0`) | `1`: the game's own AMD library for FSR 3.1 |
| `KK_D3D12`, `KK_DXVK_MODE` | the `d3d12` list, `0` | The graphics mode |
| `KK_RETINA` | `1` | `1`: games see the display's pixels; `0`: its points, scaled up by macOS. Applies from the bottle's next Wine session |
| `KK_WORKDIR` | the program's folder | The folder to start in |
| `WINEMAC_APP_NAME` | the program's own name | Its name in the menu bar, the Dock and Force Quit |
| `KK_LAUNCHER` | `0` | `1`: the program is a game launcher; Direct3D 12 games it starts get their settings, and the HUD shows only in games |
| `KK_LAUNCHER_HUD` | `0` | `1`: the HUD in the launcher too |
| `KK_MENUBUILDER` | `0` | `1`: let Wine put menu entries and file types on the Mac |
| `KK_NATIVE_MODE` | `1` | DOOM: The Dark Ages: `0` keeps the resolution chosen in the game |
| `KK_VENDOR_ID`, `KK_DRIVER_ID` | `nvidia`, `nvidia`; in D3D12 and DXVK mode `apple`, `kosmickrisp` | The GPU Vulkan reports. Many games choose their rendering path and offer DLSS by it |
| `KK_REPORT_EXTENSIONS` | `VK_NV_mesh_shader` | Extensions some games only check for |
| `KK_QUEUE_COUNT`, `KK_COMPUTE_QUEUES` | the driver's `2`, `2,1`; `4`, `4,2` for Streamline games and `fsr amd` | Queues for frame generation |
| `KK_ATOMIC64_EMULATION` | `0` | `1`: 64-bit buffer atomics, for games that need them; slower |
| `WINEDEBUG` | `-all` | Wine's debug channels |
| `WINEDLLOVERRIDES` | added to | Wine's DLL overrides |
| `DYLD_FALLBACK_LIBRARY_PATH` | added to | Where Homebrew's Vulkan loader, FreeType and GnuTLS are |

### D3D12 and DXVK modes

| Variable | Default | Use |
|---|---|---|
| `KK_D3D12_DLSS` | `1` | Report an NVIDIA GPU through DXGI, so games offer DLSS. `0`: report the Apple GPU |
| `DXVK_HDR` | `1` | Offer HDR to the game |
| `DXVK_CONFIG` | added to | DXVK options |
| `VKD3D_SHADER_CACHE_PATH` | `C:\ProgramData\Crispier\vkd3d\…` | Where compiled shaders are kept |
| `WINE_GPU_FROM_VULKAN` | `1` | The GPU in the Windows registry matches the one Vulkan reports |
| `KK_HEAP_BUDGET`, `KK_DEVICE_BARRIERS`, `KK_NO_UBO_ROBUST` | `1` (D3D12) | [Driver switches](driver-switches.md) |
| `MESA_KK_EXPERIMENTAL` | added to (D3D12) | Driver features vkd3d-proton uses |
| `KK_D3D12_EXPERIMENTAL` | the added list | Replaces that list; empty for none |

### Streamline games

| Variable | Default | Use |
|---|---|---|
| `NVAPI_STUB_GPU` | `1` | The NVAPI stub presents the NVIDIA GPU Streamline asks for |
| `KK_NGX_FG` | `1` | Offer DLSS frame generation |
| `KK_SL_ALL_PLUGINS` | `1` | Vulkan: offer what the frame generation and Reflex plugins need. `0`: DLSS upscaling alone |
| `KK_FG_PRESENTER` | `auto` | Crispier times presentation to the display while frames are generated |

### Making a bottle

| Variable | Default | Use |
|---|---|---|
| `KK_DESKTOP_LINK` | `0` | `1`: the bottle's Desktop is the Mac's |
| `KK_PREFIX_UPDATE_TIMEOUT` | `600` | Seconds a bottle's update may take |
| `KK_INSTALL_FORCE` | `0` | `1`: `install` even while programs run |

## What our Wine reads

These exist only in this Wine:

| Variable | Default | Use |
|---|---|---|
| `WINEMSYNC`, `WINEMSYNC_QLIMIT` | off, `50` | Synchronization through Mach semaphores, and its message queue limit |
| `WINE_4K_PAGES` | on in full and profile mode | `0`: keep 16 KB pages |
| `WINE_EXACT_WP`, `WINE_EXACT_WP_RATE` | `1`, `256` | [4 KB protections in noent mode](modes.md#what-noent-mode-cant-do) |
| `WINE_GPU_FROM_VULKAN` | off | The registry's GPU as Vulkan reports it |
| `WINE_VK_EXTERNAL_WIN32` | off | Windows' Vulkan extensions for sharing memory and semaphores |
| `WINE_NVNGX_PATH` | set by `run` | The folder NVIDIA's NGX looks for its runtime in |
| `WINE_SERVICES_INHERIT_ENV` | set by `run` | Variables that Windows services get from the session |
| `WINE_ARM64EC_PATCHABLE` | `default,native` for launchers | Modules built so that x86_64 overlays can hook them |

FEX's options (`FEX_<NAME>`) are described in its source; those we added, in
[ARM64ECOptions.md](../upstream/fex/files/docs/ARM64ECOptions.md).
