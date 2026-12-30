<p align="center"><img src="docs/images/icon.png" width="160" alt="Crispy's icon: a saddle-shaped potato crisp"></p>

# Crispy

Crispy runs Windows games on Apple Silicon Macs, on Wine built natively for arm64: no Rosetta, and no Windows licence.
It comes with **Crispier**, a Vulkan driver on Metal 4 with ray tracing, HDR, and DLSS and FSR 3.1 (upscaling and frame
generation) running on MetalFX.

| Part | What it does |
|---|---|
| **Crispy.app** | The game library: bottles, installers, per-game settings, profiles, live logs |
| **crispy.sh** | The launcher the app runs, and a command line of its own |
| **Crispier** | The GPU driver: Vulkan 1.4 on Metal 4, built on Mesa's KosmicKrisp |
| **Wine**, **FEX** | Windows for arm64 macOS, and the x86 emulator it loads for x86_64 and 32-bit programs |
| **vkd3d-proton**, **DXVK** | Direct3D 12, and Direct3D 11 and 10, on Vulkan |
| **crispier-ngx**, **crispier-ffx**, NVAPI stub | DLSS and FSR 3.1 calls answered by MetalFX. No NVIDIA or AMD binaries |

Everything is built from this one repository: one Wine and one driver serve every game, and one folder
(`~/Library/Crispy`) holds the result.

![DOOM Eternal with ray tracing, DLSS Performance to 3456x2234, 49 fps](docs/images/doom-eternal-rt.jpg)

## Performance

Measured on a 16-inch MacBook Pro with M3 Max and 36 GB, macOS 27.2, on AC power. Frames per second, averaged.

| Game | DLSS to 3456x2234, from about 1728x1117 | with ray tracing | Direct, about 1728x1080 | with ray tracing |
|---|---|---|---|---|
| DOOM Eternal (Vulkan, HDR) | 69 | 49 | 118 | 69 |
| GTA V Enhanced (D3D12, High) | 43 | 36 | 78 | 52 |
| Marvel's Spider-Man Remastered (D3D12, Very High) | 43 | 33 | 56 | 42 |
| Red Dead Redemption 2 (Vulkan / D3D12) | – | – | 73 / 71 | – |
| Forza Horizon 6 (D3D12, Medium, HDR) ¹ | 36 | – | 43 | 16 |

| Game | Mode | Frames per second |
|---|---|---|
| DOOM: The Dark Ages (Vulkan, ray tracing, HDR) | DLSS Ultra Performance with 2x frame generation, 1152x745 to 3456x2234 | 41 shown, 21 rendered |
| DOOM (2016) (Vulkan) | Native 3456x2234 | 130 |
| Forza Horizon 6 (D3D12, Medium, HDR) ¹ | DLSS Auto with 2x frame generation, to 3456x2234 | 53 to 55 shown |

¹ Needs System Integrity Protection off (see [Requirements](#requirements)).

[docs/benchmarks.md](docs/benchmarks.md) has every row with its scene, settings, lows and screenshots.

| | |
|---|---|
| ![GTA V Enhanced with ray tracing](docs/images/gta-v-rt.jpg) | ![Marvel's Spider-Man Remastered with ray tracing](docs/images/spider-man-rt.jpg) |
| ![DOOM: The Dark Ages with frame generation](docs/images/dark-ages-rt-fg.jpg) | ![Red Dead Redemption 2's benchmark](docs/images/rdr2-benchmark.jpg) |

## Requirements

- An Apple Silicon Mac with macOS 26 or later. Ray tracing in hardware needs an M3 or later. Everything here was
  measured on an M3 Max; other Macs are untested.
- To build: Xcode, [Homebrew](https://brew.sh), about 15 GB of free disk space.
- System Integrity Protection can stay **on**. 64-bit games then run in Crispy's *noent* mode. 32-bit programs and Forza
  Horizon 6 need *full* mode, which macOS allows only with SIP off and the `amfi_get_out_of_my_way=1` boot argument.
  Turning SIP off lowers the Mac's security. [docs/modes.md](docs/modes.md) explains the modes, and how a paid
  Apple developer team gets full mode with SIP on.

## Install

Download `Crispy-<version>.dmg` from [Releases](https://github.com/chmuhammadsohaib/crispy/releases), open it and drag
Crispy into Applications. The app isn't notarized by Apple, so macOS refuses to open it the first time: open System
Settings, Privacy & Security, and click **Open Anyway** next to Crispy. At its first launch, Crispy copies Wine, FEX and
Crispier into `~/Library/Crispy` and sets up the Default bottle, which takes a few minutes. Homebrew and Xcode aren't
needed.

## Build from source

```sh
brew install bison cmake freetype glslang gnutls libclc llvm ninja osslsigncode pkgconf python \
  spirv-llvm-translator spirv-tools vulkan-loader
./build.sh
```

That downloads the pinned sources, builds everything, installs it into `~/Library/Crispy` and puts Crispy.app into
`~/Applications`. [docs/building.md](docs/building.md) covers the single steps, updates and removal.

Then open Crispy, click **Add Game…** and pick the game's `.exe`; or without the app:

```sh
~/Library/Crispy/crispy.sh run "/path/to/Game.exe"
```

## What to expect

Crispy is experimental. The known limits:

- **First start:** a game compiles its shaders the first time it runs, so expect stutter for the first minutes, and again
  after a driver update.
- **SIP on:** GTA V Enhanced, Spider-Man Remastered and DOOM Eternal were tested with ray tracing off and run as fast as
  with SIP off. Ray tracing, frame generation, the other games and long sessions were tested with SIP off only.
- **Forza Horizon 6** was measured with an earlier build, and doesn't get past its first picture with SIP on.
- **DOOM: The Dark Ages:** water and some reflective floors can be too dark.
- **Anti-cheat:** games whose anti-cheat needs a Windows kernel driver don't run.

[docs/games.md](docs/games.md) has the settings and known problems of each game.

## Documentation

| Page | Contents |
|---|---|
| [Building](docs/building.md) | Steps, options, updating, uninstalling |
| [The app](docs/app.md) | Library, bottles, installing software, settings, profiles |
| [The launcher](docs/launcher.md) | `crispy.sh`: commands, graphics modes, every variable |
| [Modes](docs/modes.md) | SIP on and off, code signing, upgrades and rollback |
| [Games](docs/games.md) | Tested games, settings, known problems |
| [Benchmarks](docs/benchmarks.md) | Every measurement and how it was made |
| [Crispier](docs/driver.md) | The driver: features, design, debugging |
| [Crispier's switches](docs/driver-switches.md) | Every `KK_*` variable of the driver |
| [Libraries](docs/libraries.md) | crispier-ngx, crispier-ffx and the NVAPI stub |
| [Testing](docs/testing.md) | Driver, emulation, library and app tests |

## Repository layout

| Path | Contents |
|---|---|
| `build.sh` | Downloads, builds and installs everything |
| `crispy.sh` | The launcher |
| `app/` | Crispy.app (SwiftUI) and the game profiles |
| `libs/` | crispier-ngx, crispier-ffx, the NVAPI stub |
| `upstream/` | The pinned versions of Mesa, Wine, FEX, vkd3d-proton and DXVK, and our changes to each: `changes.patch` and new files in `files/`. Crispier's own source is `upstream/mesa` |
| `tests/` | Driver tests, emulation tests, small Windows programs |
| `docs/` | Documentation |

## Licences

Crispy's own code is under the [MIT licence](LICENSE). The projects it builds on keep their licences and notices:
Mesa and FEX MIT, Wine and vkd3d-proton LGPL 2.1 or later, DXVK zlib; our changes to each are under that project's
licence. [THIRD_PARTY.md](THIRD_PARTY.md) has the details.

Crispy is not affiliated with Apple, NVIDIA, AMD, the Wine, Mesa, FEX, vkd3d-proton or DXVK projects, or any game's
publisher. Product names belong to their owners. You need your own copy of each game.
