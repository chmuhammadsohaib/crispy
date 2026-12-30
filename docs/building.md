# Building

`build.sh` downloads the pinned sources, builds every part and installs the result into one folder. It needs no
administrator rights and changes nothing outside that folder, `~/Applications` and this repository's `build/`.

## Before the first build

- An Apple Silicon Mac with macOS 26 or later
- Xcode, opened once so its components are installed
- About 15 GB of free disk space (12 GB of it for `build/`, which can go afterwards)
- Homebrew and these packages:

```sh
brew install bison cmake freetype glslang gnutls libclc llvm ninja osslsigncode pkgconf python \
  spirv-llvm-translator spirv-tools vulkan-loader
```

The Vulkan SDK's `glslangValidator` works in place of the `glslang` package.

## Build

```sh
./build.sh
```

| Step | What it does |
|---|---|
| `deps` | Checks macOS, Xcode and the Homebrew packages |
| `toolchain` | Downloads llvm-mingw, the Windows compiler, and checks its SHA-256 |
| `sources` | Downloads each project at the commit `upstream/sources.txt` names and applies our changes |
| `driver` | Crispier |
| `wine` | Wine, with arm64, arm64ec and i386 Windows libraries |
| `fex` | FEX as Wine's x86 emulators, `libarm64ecfex.dll` and `libwow64fex.dll` |
| `vkd3d`, `dxvk` | vkd3d-proton (ARM64X) and DXVK (ARM64EC) |
| `libs` | crispier-ngx, crispier-ffx and the NVAPI stub |
| `install` | Puts everything into the runtime folder, signs it, checks it, and sets up the Default bottle |
| `app` | Builds Crispy.app and installs it into `~/Applications` |
| `release` | Makes `build/release/Crispy-<commit>.dmg` from the installed runtime ([below](#make-a-release)); not a default step |
| `clean` | Deletes `build/` |

Each step can run on its own: `./build.sh driver install` after a change to the driver, for example. Logs are in
`build/logs`.

| Variable | Default | Use |
|---|---|---|
| `CRISPY_ROOT` | `~/Library/Crispy` | The runtime folder. The app and `crispy.sh` read the same variable |
| `CRISPY_BUILD` | `build` in the repository | Sources and build trees |
| `JOBS` | every core | Parallel compile jobs |

## What gets installed

| Path in `~/Library/Crispy` | Contents |
|---|---|
| `crispy.sh`, `crispy.conf` | The launcher and its saved settings |
| `install/`, `install-fex/` | Wine and FEX (`*.prev`: the pair before the last upgrade) |
| `driver/` | Crispier and its Vulkan manifest |
| `lib/` | vkd3d-proton, DXVK, crispier-ngx, crispier-ffx, the NVAPI stub |
| `signing/ngx/` | A certificate made on this Mac to sign crispier-ngx with ([why](libraries.md#signing)) |
| `toolchain/` | llvm-mingw |
| `prefix/`, `bottles/` | The Default bottle and those made in the app: games, saves and settings live here |

## Update

```sh
git pull
./build.sh
```

`install` stages the new Wine and FEX next to the running ones and tests them there. Only a pair that passes replaces
the old one, and `crispy.sh rollback-install` goes back ([modes](modes.md#upgrades-and-rollback)). Bottles are kept. Quit
every Windows program first.

## Change an upstream project

Each project's changes are `upstream/<name>/changes.patch` (changed files) and `upstream/<name>/files/` (new files).
`build.sh sources` leaves a git checkout in `build/src/<name>`: the upstream version as a tag, and both applied in one
local commit on top. Each part reports that commit as its version, so shader and code caches never outlive a change. Edit
there, build, then write the changes back:

```sh
cd build/src/mesa
git add -A
base="$(git describe --abbrev=0)"
git diff --cached --ignore-submodules --diff-filter=MD --binary "$base" > ../../../upstream/mesa/changes.patch
git diff --cached --ignore-submodules --diff-filter=A --name-only "$base" |
  rsync -a --files-from=- ./ ../../../upstream/mesa/files/
```

dxil-spirv, a submodule of vkd3d-proton, has a patch of its own: `upstream/vkd3d-proton/dxil-spirv.patch`.

To move to a newer upstream version, change its commit in `upstream/sources.txt`, run `./build.sh sources`, and fix what
no longer applies. **`build.sh sources` resets a checkout whose pin or changes differ from the repository's**, so write
your changes back first.

## Make a release

```sh
./build.sh            # or: ./build.sh install, after a change
./build.sh release
```

`release` puts Crispy.app into a disk image with a link to Applications, for people who don't build. The app carries the
runtime in `Contents/Resources/runtime`: this repository's `crispy.sh` and the `install`, `install-fex`, `driver`,
`lib` and `tests` folders as `install` put them into `CRISPY_ROOT`, plus `licenses`. Build and install from a clean checkout first: the
image is named after the commit, with `-dirty` when the checkout has changes.

At its first launch, and after an update to a newer release, the app copies the runtime into `~/Library/Crispy`
(`*.prev` keeps the Wine and FEX it replaced), removes the download's quarantine from it, runs `crispy.sh install` to
sign Wine's loader copies on that Mac and, when there is no Default bottle yet, `crispy.sh prefix`. Bottles, settings
and signing keys there stay. A runtime without a release's stamp (`.crispy-release`), one built from source, is never
replaced. `Crispy --setup` does the same without the window; `CRISPY_NO_SETUP=1` skips it.

crispier-ngx has to be signed for Streamline to load it ([why](libraries.md#signing)), and a Mac without Homebrew has no
`osslsigncode`. So a release signs it with a certificate made once in `build/release-signing`, ships only that root's
certificate (`signing/ngx/release-ca.pem`), and `crispy.sh` trusts every `signing/ngx/*ca.pem` in each bottle's root
store. The private keys never leave the build folder.

Wine and Crispier load some of Homebrew's libraries. `release` copies those next to what loads them, points the
references at the copies and stops if one still leads to Homebrew. Their licences go into `licenses`
([third-party software](../THIRD_PARTY.md)).

Compiled files keep the path of the folder they were built in. `release` overwrites the account name in it.

The image's app is signed ad hoc, not by a Developer ID, and isn't notarized: Gatekeeper asks once, as the README says.

## Uninstall

Copy anything you want to keep out of the bottles, saved games included. Then delete `~/Library/Crispy`,
`Crispy.app` (in `~/Applications`, or `/Applications` for a release), `~/Library/Application Support/Crispy`, `~/Library/Caches/Crispy` and
`~/Library/Logs/Crispy`.
