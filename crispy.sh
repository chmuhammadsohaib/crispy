#!/bin/bash
# crispy.sh: native arm64 Wine on macOS (no Rosetta), with FEX for x86_64 and 32-bit Windows programs and
# Crispier (arm64) as the Vulkan driver, with DLSS (crispier-ngx) and FSR 3.1 (crispier-ffx) through MetalFX.
#
#   ./crispy.sh install            put FEX and our DLLs into the Wine install and sign its loader copies (modes)
#   ./crispy.sh upgrade [--stage-only] <wine> [<fex>]   stage a new Wine (and FEX) next to the live install,
#                                     never writing the live one: <wine> is a configured Wine build tree (its `make
#                                     install` goes to a staging DESTDIR) or an installed tree, <fex> an installed FEX
#                                     tree (default: install-fex). Both are staged in install.next and
#                                     install-fex.next, `install` signs the loader copies there, then a self-check runs
#                                     it (--version and --host-mode of each loader copy macOS lets run; in a throwaway
#                                     prefix hello aarch64, x86_64 and, in full/profile mode, i686, and vkprobe x86_64
#                                     and i686 when available). A stage that passes is recorded with the
#                                     digests of both trees (.kk-upgrade-checked) and left there: nothing is swapped.
#   ./crispy.sh upgrade --swap     make the checked stage live, if both trees are still exactly what passed and no
#                                     Wine program of the installs runs: install -> install.prev, install.next ->
#                                     install (install-fex the same; an older install.prev is deleted). A build
#                                     tree is not changed (its `make install` builds what is out of date).
#   ./crispy.sh --stage run|prefix|check|mode ...   the same command on the stage `upgrade` checked, before
#                                     the swap (CRISPY_STAGE=1 does the same): Wine from install.next and FEX from
#                                     install-fex.next, in their own prefix, prefix-stage (prefix-stage-noent in noent
#                                     mode). It starts as an APFS clone of the live prefix (cp -c -R, at the first
#                                     staged run, with no Wine running there), so the staged Wine's prefix update and
#                                     whatever a test changes never reach the live prefix; a WINEPREFIX naming a live
#                                     prefix is refused. Only on a stage still as checked; delete prefix-stage to
#                                     clone the live prefix again.
#   ./crispy.sh rollback-install   swap install and install.prev back (install-fex too); again to redo
#   ./crispy.sh prefix             create or update the prefix (emulators, DLL overrides, NGX runtime)
#   ./crispy.sh run <program> [args...]    run a Windows program (Windows or Unix path). A prefix not set up for
#                                     this Wine yet (new, or after upgrade --swap or rollback-install) is set up first
#                                     as `prefix` does, within KK_PREFIX_UPDATE_TIMEOUT seconds (600)
#   ./crispy.sh check              the modes this Mac can run (SIP/AMFI state, which loader copies exist, the one
#                                     chosen and why), then what macOS grants this Wine (x18, TSO, 4K pages, low
#                                     memory, write then execute) and how the loader is signed (authority, profile)
#   ./crispy.sh mode [auto|full|noent|profile]   which signed loader copy runs Wine (see "Modes" below), saved in
#                                     crispy.conf; CRISPY_MODE overrides it for one run. Without an argument,
#                                     shows the setting, each mode's availability and the one a run would use.
#   ./crispy.sh identity [<name or SHA-1>|none]   the code signing identity (Apple Development or Developer ID)
#                                     `install` signs the profile mode's loader with; without an argument, shows it
#                                     and the identities in the keychain
#   ./crispy.sh hud on|off         Metal performance HUD in every Wine window (off by default; MTL_HUD_ENABLED=1 or
#                                     =0 overrides it for one run, as test runs do). KK_HUD_EXE=a.exe,b.exe (or
#                                     "games": the prefix's D3D12 games) shows it in those programs only.
#   ./crispy.sh gamemode on|off|system   macOS Game Mode while a program runs: forced on, forced off, or left as
#                                     it is (default). Only the preference is saved; `run` applies it when the program
#                                     starts and restores the policy it found when it ends (Wine games aren't recognised
#                                     as games, so Game Mode rarely engages by itself). KK_GAME_MODE=on|off|system
#                                     overrides it for one run. `gamemode status` shows both. The policy to restore is
#                                     kept on disk while a run has it changed, so if the run is killed (a crash), the
#                                     next run, `gamemode recover` or Crispy at launch restores it. With several
#                                     programs running at once, the last one to end restores it.
#   ./crispy.sh fsr metalfx|amd    FSR 3.1 through MetalFX (crispier-ffx, default) or the game's own AMD FidelityFX DLL,
#                                     with the queues AMD's frame generation wants. KK_AMD_FSR=1|0 overrides it for one
#                                     run.
#   ./crispy.sh msync on|off       msync: Wine's waits, events, mutexes and semaphores in the process through Mach
#                                     semaphores instead of a wineserver round trip each (as CrossOver's WINEMSYNC).
#                                     Off by default. A Wine session is all msync or none: change it with no Wine
#                                     program running (`run` refuses a program whose mode differs from the running
#                                     session's). WINEMSYNC=1|0 overrides it for one run.
#   ./crispy.sh d3d12 on|off|status [game.exe]   D3D12 through vkd3d-proton on Crispier for that game (all games
#                                     without a name): its d3d12/d3d12core load, with Crispier's own identity and
#                                     the D3D12 experimental switches. Off by default, so Vulkan games are untouched.
#                                     KK_D3D12=1|0 overrides it for one run. DXGI reports an NVIDIA GPU (as Vulkan
#                                     mode does; games pick render paths by vendor) and the game offers DLSS (crispier-ngx
#                                     on MetalFX); KK_D3D12_DLSS=0 reports Apple.
#   Several programs can run in one prefix at once (each its own `run`): they share its Wine session, so they must
#                                     agree on msync and on the Wine install (CRISPY_ROOT); a run that doesn't is
#                                     refused with a message. KK_WORKDIR=<folder> starts a program there instead of in
#                                     its own folder (a shortcut's working folder). WINEMAC_APP_NAME=<name> names the
#                                     program in the Mac menu bar, its app menu and Force Quit (Crispy passes the
#                                     entry's name; without it Wine takes the program's version information or file
#                                     name). Wine's desktop integration
#                                     (winemenubuilder: Mac menu entries, file associations) is off (KK_MENUBUILDER=1
#                                     keeps it) and `prefix` makes the prefix's Windows Desktop a folder of its own
#                                     instead of a link to the Mac's Desktop (KK_DESKTOP_LINK=1 keeps the link).
#   KK_LAUNCHER=1 (Crispy's Plain mode)   a launcher run: the D3D12 games of the prefix (.kk-appdefaults) it
#                                     starts get D3D12 mode's environment (not its DLLs); Metal HUD (when on)
#                                     in those games only, not the launcher (KK_LAUNCHER_HUD=1: everywhere) and
#                                     WINE_ARM64EC_PATCHABLE=default,native
#                                     (the launchers' overlays hook DXVK/vkd3d).
#   KK_DXVK_MODE=1 (one run; Crispy's Auto sets it for D3D11/D3D10/D3D9 games)   DXVK's dxgi/d3d11/d3d10core (d3d9 when built)
#                                     on Crispier instead of Wine's wined3d, with D3D12 mode's identity (Crispier
#                                     for Vulkan, NVIDIA through DXGI unless KK_D3D12_DLSS=0). D3D12 mode wins if both.
#
# Everything it uses is in one folder, ~/Library/Crispy (CRISPY_ROOT), put there by the repository's build.sh:
# install/ (Wine), install-fex/ (FEX), driver/ (Crispier), lib/ (vkd3d-proton, DXVK, crispier-ngx, crispier-ffx, the
# NVAPI stub), toolchain/ (llvm-mingw), prefix/ and bottles/. docs/launcher.md lists every variable this script reads
# and sets.
#
# Modes. The loader needs Apple's cross-architecture-support entitlement for the low 4GB, hardware TSO and 4K pages;
# with SIP on, macOS kills an ad-hoc signed program that claims it before it runs. One install (our Wine, which
# runs with or without the entitlement, and FEX) serves every mode: `install` makes a signed copy of the same loader
# for each way this Mac may run Wine, all next to ntdll.so, and every Wine program of a run (wine, wineboot,
# wineserver's clients and the processes they start) uses the copy of the mode chosen for it (WINELOADER for the
# programs bin/ starts; a Wine process runs its children with the copy it runs from):
#   full     lib/wine/aarch64-unix/wine, ad-hoc signed with the entitlement: hardware TSO, 4K pages, low 4 GB, 32-bit
#            programs. Only with SIP off and amfi_get_out_of_my_way=1 in boot-args.
#   noent    lib/wine/aarch64-unix/wine-noent, a copy ad-hoc signed with no restricted entitlement (only the hardened
#            runtime's allow-jit and the like), so it runs with SIP on: 16K pages, the shared data page above 4 GB,
#            software TSO, 64-bit programs only (`run` refuses a 32-bit one; Wine itself refuses one too). Prefixes
#            are shared with full mode: a prefix made or updated in noent mode is recorded as such
#            (.kk-prefix-mode), since its 32-bit part (syswow64, the i386 emulator) is missing or old, and the
#            first full mode run in it sets that part up.
#   profile  a copy as the executable of an app bundle next to ntdll.so (lib/wine/aarch64-unix/WineLoader.app),
#            signed with an Apple Development/Developer ID identity (`identity`) and a provisioning profile that grants
#            the entitlement (signing/*.provisionprofile; a paid team): full mode with SIP on. Same prefix as full.
#   auto     (default) profile if its signature and profile are valid (an Apple-issued certificate of the profile's
#            team that the profile lists, the profile's App ID, a profile Apple signed) and, unless AMFI is off in this
#            boot, macOS starts its loader; else full if SIP and the AMFI boot-arg let it run; else noent if it is
#            installed and macOS starts its loader; else an error saying what each mode lacks. A loader is started
#            with --version (no GPU) once per copy and boot, kept in .kk-exec-checks.
set -euo pipefail

root="${CRISPY_ROOT:-$HOME/Library/Crispy}"
# --stage (or CRISPY_STAGE=1): the stage `upgrade` checked, in its own prefixes (stageSetup, prepareStagePrefix)
stage=0
if [ "${1:-}" = --stage ]; then stage=1; shift; fi
case "${CRISPY_STAGE:-0}" in 0|"") ;; *) stage=1 ;; esac
if [ "$stage" = 1 ]; then
  install="$root/install.next" fexInstall="$root/install-fex.next"
else
  # CRISPY_INSTALL and CRISPY_FEX point a run at another Wine and FEX install (upgrade's check of its stage)
  install="${CRISPY_INSTALL:-$root/install}" fexInstall="${CRISPY_FEX:-$root/install-fex}"
fi

# The prefix unless WINEPREFIX names one: prefix, and on the stage ($1, this run's by default) prefix-stage
defaultPrefix() {
  local base
  case "${1:-$stage}" in
    0) base=prefix ;;
    1) base=prefix-stage ;;
    *) echo "crispy.sh: defaultPrefix: 0 or 1, not \`$1\`" >&2; return 2 ;;
  esac
  echo "$root/$base"
}

prefix="${WINEPREFIX:-$(defaultPrefix)}"
kkDriver="${KK_DRIVER:-$root/driver}"
kkFfx="${KK_FFX:-$root/lib/crispier-ffx/amd_fidelityfx_vk.dll}"
# The same provider for D3D12 games (vkd3d-proton interop): FSR 3.1 upscaling through MetalFX
kkFfxDx12="${KK_FFX_DX12:-$root/lib/crispier-ffx/amd_fidelityfx_dx12.dll}"
kkNgx="${KK_NGX:-$root/lib/crispier-ngx/nvngx.dll}"
# vkd3d-proton as ARM64X DLLs, for arm64 and x86_64 (ARM64EC) games alike
kkVkd3d="${KK_VKD3D:-$root/lib/vkd3d-proton}"
# DXVK (v2.7.1, ARM64EC for x86_64 games): vkd3d-proton presents through its dxgi, Wine's dxgi can't. Its d3d11 and
# d3d10core come along, since Wine's d3d11 needs Wine's dxgi (games make D3D11 devices too)
kkDxvk="${KK_DXVK:-$root/lib/dxvk}"
# What D3D12 games run with: Crispier's identity (vkd3d-proton's NVIDIA paths fail on Metal) and the switches
# its D3D12 support needs
d3d12Experimental="custom_border,image_view_min_lod,unused_attachments,generic_as,rt_maintenance1,rt_hits,sparse_64k,geometry"
loader="$install/lib/wine/aarch64-unix/wine"
windowsDir="$install/lib/wine/aarch64-windows"
unixDir="$install/lib/wine/aarch64-unix"
ngxWinDir='C:\ProgramData\Crispier\ngx'
games="DOOMTheDarkAges.exe DOOMEternalx64vk.exe"
config="$root/crispy.conf"   # settings kept between runs (hud, gamemode)
gameModeRestore="$root/gamemode-restore"   # "<policy to restore> <pids of the runs that want it changed>" while one has
sessionFile="$prefix/.kk-session-msync"   # the msync mode of the session wineEnv last started in $prefix
# The loader copies of the modes (see Modes above), all in the one install; prefix above is the full mode's until
# selectMode sets it for the mode a run uses
fullInstall="$install"
noentLoader="$unixDir/wine-noent"
bundleName="WineLoader.app"
signingDir="$root/signing"
mode=""          # the mode chosen (pickMode), and why
modeWhy=""
runLoader="$loader"   # the loader executable the mode's Wine processes run from
prefixKind=full   # what a prefix is set up by: full (full and profile modes) or noent
self=""          # this script's absolute path (upgrade runs it again for the staged install)
swapHint=""      # the command to run again once Wine programs are quit (refuseRunningAny)

die() { echo "error: $*" >&2; exit 1; }
note() { echo "==> $*"; }

# Replace, never overwrite (as kk-install.sh does): a running Wine program may have the old file mapped (a DLL, a unix
# library), and a signed Mach-O rewritten in place can get the next process that loads it killed (Code Signature
# Invalid). A copy renamed over the old file is a new file; programs that have the old one keep it.
place() { cp "$1" "$2.new" && mv -f "$2.new" "$2"; }

# crispier-ngx in a prefix: Streamline's NGX loader (DOOM: The Dark Ages, GTA V Enhanced, Forza Horizon 6) loads only a runtime
# with a valid Authenticode signature, whatever EnableSignatureOverride says; unsigned, it never loads it, Streamline
# reports DLSS missing and Dark Ages dies when DLSS is picked in its menu. crispier-ngx is signed with a local certificate
# (KK_NGX_SIGNING, default signing/ngx, made on this Mac by build.sh) whose root is trusted in this prefix's root
# store only, never in macOS's. A release (Crispy.dmg) brings it signed already, with only its root's certificate
# (signing/ngx/release-ca.pem) and a .signed mark next to it. Without either, it is placed unsigned, with a warning.
ngxSigning="${KK_NGX_SIGNING:-$root/signing/ngx}"
ngxCanSign() { [ -f "$ngxSigning/leaf.pem" ] && [ -f "$ngxSigning/leaf.key" ] && [ -f "$ngxSigning/ca.pem" ] && command -v osslsigncode >/dev/null; }
# Signed: osslsigncode finds a signature; without osslsigncode (a release on a Mac without Homebrew), the release's copy
ngxSigned() {
  if ! command -v osslsigncode >/dev/null; then cmp -s "$1" "$kkNgx" && [ -f "${kkNgx%/*}/.signed" ]; return; fi
  local sig="$1.sig-check"; osslsigncode extract-signature -in "$1" -out "$sig" >/dev/null 2>&1; local r=$?; rm -f "$sig"; return $r
}
# ngxPlace <in.dll> <out.dll>: replace out with in, signed when it can be
ngxPlace() {
  if ngxSigned "$1" || ! ngxCanSign; then place "$1" "$2"; return; fi
  rm -f "$2.signing"
  osslsigncode sign -certs "$ngxSigning/leaf.pem" -key "$ngxSigning/leaf.key" -n "Crispier NGX runtime" -h sha256 \
    -in "$1" -out "$2.signing" >/dev/null && mv -f "$2.signing" "$2"
}
# The local roots (signing/ngx/*ca.pem: this Mac's and a release's) in the prefix's root store (crypt32 keeps
# certificates in the registry), once each. Needs only macOS's openssl and xxd.
ngxTrustCa() {
  local ca thumb der blob
  for ca in "$ngxSigning"/*ca.pem; do
    [ -f "$ca" ] || continue
    thumb="$(openssl x509 -in "$ca" -noout -fingerprint -sha1 | sed 's/.*=//; s/://g')"
    [ -n "$thumb" ] || continue
    grep -q "Certificates\\\\\\\\$thumb\]" "$prefix/system.reg" 2>/dev/null && continue
    der="$(openssl x509 -in "$ca" -outform DER | xxd -p | tr -d '\n')"
    # Serialized element: property 32 (CERT_CERT_PROP_ID), 1, length (little-endian), then the DER certificate
    blob="2000000001000000$(printf '%08x' $(( ${#der} / 2 )) | sed 's/\(..\)\(..\)\(..\)\(..\)/\4\3\2\1/')$der"
    (wine reg add "HKLM\\SOFTWARE\\Microsoft\\SystemCertificates\\Root\\Certificates\\$thumb" /v Blob /t REG_BINARY /d "$blob" /f >/dev/null) &&
      note "crispier-ngx: its signing root ($(basename "$ca")) trusted in this prefix"
  done
  return 0
}
# Before a Streamline game starts: a runtime placed unsigned (an older `prefix`, a copy by hand) gets signed in place,
# the same build; without the keys, a warning that DLSS won't be offered
ngxEnsureSigned() {
  local dll="$prefix/drive_c/ProgramData/Crispier/ngx/nvngx.dll"
  [ -f "$dll" ] || return 0
  # Signed already (a release's copy): its root must be trusted in this prefix too (a bottle made before the release)
  if ngxSigned "$dll"; then ngxTrustCa; return 0; fi
  if ngxCanSign; then
    ngxTrustCa
    ngxPlace "$dll" "$dll" && note "crispier-ngx: signed $ngxWinDir\\nvngx.dll (Streamline loads only a signed NGX runtime)"
  else
    note "warning: crispier-ngx in $ngxWinDir is unsigned and there are no signing keys in $ngxSigning: Streamline games won't offer DLSS"
  fi
}

# Before a Streamline game starts: the prefix's NVAPI stub is the current build (KK_NVAPI_STUB, default
# lib/nvapi/nvapi64.dll). An older copy left in a prefix turned itself off under Streamline and reported driver 0.0.0, so
# Streamline unloaded DLSS-G and GTA V Enhanced failed its driver check.
nvapiStub="${KK_NVAPI_STUB:-$root/lib/nvapi/nvapi64.dll}"
nvapiEnsure() {
  local dll="$prefix/drive_c/windows/system32/nvapi64.dll"
  [ -f "$nvapiStub" ] && [ -d "${dll%/*}" ] || return 0
  cmp -s "$nvapiStub" "$dll" && return 0
  place "$nvapiStub" "$dll" && note "NVAPI stub updated in this prefix (C:\\windows\\system32\\nvapi64.dll)"
}

# The pids of wineservers started from this install (or the one named; any prefix)
installServers() {
  local pid exe bin
  bin="$(cd "${1:-$install}/bin" 2>/dev/null && pwd -P)" || return 0
  for pid in $(pgrep -x wineserver); do
    exe="$(ps -o comm= -p "$pid" 2>/dev/null)" || continue
    [ "$(cd "$(dirname "$exe")" 2>/dev/null && pwd -P)" = "$bin" ] && echo "$pid"
  done
  return 0
}

# The environment every Wine process of this install gets: Crispier's MetalFX driver (ray tracing, sparse resources,
# the NVX extensions and the 2 + 2,1 queues FSR frame generation wants are its defaults) with its identity
# and switches, and the NGX runtime.
wineEnv() {
  checkPrefixKind
  export WINEPREFIX="$prefix"
  export WINEMSYNC="${WINEMSYNC:-$(configValue msync || true)}"
  [ -n "$WINEMSYNC" ] || unset WINEMSYNC
  # A Wine session is all msync or none: the mode of a session this starts (run, prefix, wineboot) is kept in the
  # prefix, written just before its wineserver starts, for `run` to compare against
  if ! prefixRunning; then mkdir -p "$prefix" && msyncMode "${WINEMSYNC:-}" > "$sessionFile"; fi
  # Services (e.g. a launcher's updater) get these from the run that started the session, not the registry alone.
  # FEX_*: FEX options set for a run (none by default) apply to x86 services as to every other x86 program.
  export WINE_SERVICES_INHERIT_ENV="${WINE_SERVICES_INHERIT_ENV:-DXVK_*,VKD3D_*,KK_*,MESA_KK_*,FEX_*}"
  export VK_DRIVER_FILES="$kkDriver/icd.d/crispier_icd.json"
  export KK_VENDOR_ID="${KK_VENDOR_ID:-nvidia}" KK_DRIVER_ID="${KK_DRIVER_ID:-nvidia}"
  # Wine's DXGI (wined3d) reports the PCI IDs Vulkan does: Streamline (DLSS, DLSS-G, Reflex in Vulkan games) takes the
  # Vulkan physical device whose deviceID is the DXGI adapter's DeviceId, and wined3d otherwise names the RTX 4070 a
  # GeForce 6800 (0x0041), so DLSS was never offered. Keys already in WINE_D3D_CONFIG come first and win.
  local gpuPci=
  case "$KK_VENDOR_ID" in
    nvidia) gpuPci="VideoPciVendorID=0x10de,VideoPciDeviceID=0x2786" ;;
    amd) gpuPci="VideoPciVendorID=0x1002,VideoPciDeviceID=0x73bf" ;;
    *:*) gpuPci="VideoPciVendorID=0x${KK_VENDOR_ID%%:*},VideoPciDeviceID=0x$(printf %s "$KK_VENDOR_ID" | cut -d: -f2)" ;;
  esac
  [ -z "$gpuPci" ] || export WINE_D3D_CONFIG="${WINE_D3D_CONFIG:+$WINE_D3D_CONFIG,}$gpuPci"
  export KK_REPORT_EXTENSIONS="${KK_REPORT_EXTENSIONS:-VK_NV_mesh_shader}"
  # KK_SYNC_DEBUG (stall and GPU-timeout reports) is for diagnosing only: off unless the environment sets it
  # 64-bit buffer atomics (emulated; DOOM: The Dark Ages' ray tracing needs them), off unless KK_ATOMIC64_EMULATION=1:
  # with them on, Dark Ages still times the GPU out or stalls it (the stable configuration is atomics off, ICB off)
  export KK_ATOMIC64_EMULATION="${KK_ATOMIC64_EMULATION:-0}"
  # GPU-built indirect-count draws (KK_ICB_DRAWS) are on for DOOM: The Dark Ages only (icbDefault), off elsewhere
  export WINE_NVNGX_PATH="${WINE_NVNGX_PATH:-$ngxWinDir}"
  # Wine dlopens FreeType, GnuTLS and the Vulkan loader by name; macOS only looks in /usr/lib by default
  export DYLD_FALLBACK_LIBRARY_PATH="${DYLD_FALLBACK_LIBRARY_PATH:+$DYLD_FALLBACK_LIBRARY_PATH:}$(brew --prefix 2>/dev/null || echo /opt/homebrew)/lib:/usr/lib"
  export WINEDEBUG="${WINEDEBUG:--all}"
  # No Mac menu entries, file associations or desktop links from Wine (winemenubuilder): Crispy adds programs to its
  # library from their Windows shortcuts instead. KK_MENUBUILDER=1 keeps Wine's.
  if [ -n "$(menuOverride)" ]; then
    case ";${WINEDLLOVERRIDES:-};" in
      *winemenubuilder*) ;;
      *) export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:+$WINEDLLOVERRIDES;}$(menuOverride)" ;;
    esac
  fi
  # Metal's performance HUD (frame rate, frame times, GPU memory), off unless turned on with "hud on"
  local hud=0
  [ -f "$config" ] && hud="$(sed -n 's/^hud=//p' "$config")"
  export MTL_HUD_ENABLED="${MTL_HUD_ENABLED:-${hud:-0}}"
  # The HUD in some programs only (our winemac.drv sets MTL_HUD_ENABLED per program from KK_HUD_EXE): "games" names
  # the prefix's D3D12 games (launcherGames)
  if [ "${KK_HUD_EXE:-}" = games ]; then
    KK_HUD_EXE="$(launcherGames | paste -sd, -)"; export KK_HUD_EXE="${KK_HUD_EXE:-none}"
  fi
}

wine() { wineEnv; "$install/bin/wine" "$@"; }

# The Dock names a running program's tile after the file of its executable (macOS 27 takes the bundle path; an
# unbundled process can't change it), so `run` starts the program through a hard link of the loader named after it:
# same file, signature and folder (the loader finds ntdll.so next to itself; Wine still starts the processes the
# program starts through the loader itself). Links are listed in $dockNames, made again when `install` replaced the
# loader (a link keeps the old file) and the oldest dropped beyond 100. Anything that fails: plain `wine`.
dockNames="$unixDir/.kk-dock-names"

# The name the Dock shows for the program: WINEMAC_APP_NAME (Crispy's entry name), else an .exe's file name without
# ".exe"; nothing for Wine's own commands (winecfg, start). '/' and ':' become look-alikes; no control characters or
# leading dots; at most 60 characters.
dockName() {
  local name="${WINEMAC_APP_NAME:-}" base LC_ALL=en_US.UTF-8
  if [ -z "$name" ]; then
    base="${1//\\//}"; base="${base##*/}"
    case "$base" in *.[eE][xX][eE]) name="${base%.*}" ;; *) return 0 ;; esac
  fi
  name="${name//:/∶}"; name="${name//\//∕}"   # look-alikes: a file name has no '/' and Finder shows ':' as '/'
  name="$(printf '%s' "$name" | LC_ALL=C tr -d '\000-\037\177')"
  name="${name#"${name%%[!. ]*}"}"
  name="${name:0:60}"
  name="${name%"${name##*[! ]}"}"
  [ -n "$name" ] && [ "$name" != wine ] && printf '%s\n' "$name"
  return 0
}

# Drop links the loader no longer is (replaced by `install`) and the oldest beyond 100
cleanDockNames() {
  local name keep=()
  [ -f "$dockNames" ] || return 0
  while IFS= read -r name; do
    [ -n "$name" ] || continue
    if [ "$unixDir/$name" -ef "$loader" ] || [ "$unixDir/$name" -ef "$noentLoader" ]; then keep+=("$name"); else rm -f "$unixDir/$name"; fi
  done < "$dockNames"
  while [ ${#keep[@]} -gt 100 ]; do rm -f "$unixDir/${keep[0]}"; keep=("${keep[@]:1}"); done
  if [ ${#keep[@]} -gt 0 ]; then printf '%s\n' "${keep[@]}"; fi > "$dockNames.$$" && mv -f "$dockNames.$$" "$dockNames"
}

# The loader's hard link named $1 (made or refreshed; listed last as the most recent), nothing if it can't be made
# or another file has that name
dockLoader() {
  local name="$1" link="$unixDir/$1" tmp="$unixDir/.kk-dock-$$"
  [ -f "$runLoader" ] || return 0
  if [ -e "$link" ] || [ -L "$link" ]; then
    if ! [ "$link" -ef "$runLoader" ]; then
      grep -qxF -- "$name" "$dockNames" 2>/dev/null || return 0
      ln -f "$runLoader" "$tmp" 2>/dev/null && mv -f "$tmp" "$link" 2>/dev/null || { rm -f "$tmp"; return 0; }
    fi
  else
    ln "$runLoader" "$link" 2>/dev/null || return 0
  fi
  { grep -vxF -- "$name" "$dockNames" 2>/dev/null; printf '%s\n' "$name"; } > "$dockNames.$$" &&
    mv -f "$dockNames.$$" "$dockNames" || rm -f "$dockNames.$$"
  printf '%s\n' "$link"
}

# `run`'s Wine: the program started through its named loader link (as `wine` starts it: the loader with
# WINELOADERNOEXEC=1, so it doesn't take its own name for one of Wine's commands), else plain `wine`
runWine() {
  local name link=""
  name="$(dockName "$1")"
  # A profile only covers the bundle's own executable: no other name for it
  if [ -n "$name" ] && [ "$mode" != profile ]; then
    cleanDockNames 2>/dev/null || true
    link="$(dockLoader "$name")"
  fi
  if [ -n "$link" ]; then
    wineEnv
    WINELOADERNOEXEC=1 "$link" "$@"
  else
    wine "$@"
  fi
}

# The DLL override that turns winemenubuilder off (empty with KK_MENUBUILDER=1)
menuOverride() { [ "${KK_MENUBUILDER:-0}" = 1 ] || echo "winemenubuilder.exe=d"; }

# --- Modes: which signed loader copy runs Wine (see Modes at the top) ---

# SIP as csrutil reports it: off, on, custom (a custom configuration) or unknown (no csrutil, output not recognised)
sipState() {
  local out; out="$(csrutil status 2>/dev/null || true)"
  case "$out" in
    *"Custom Configuration"*|*"custom configuration"*) echo custom ;;
    *"status: disabled"*) echo off ;;
    *"status: enabled"*) echo on ;;
    *) echo unknown ;;
  esac
}

# Whether boot-args ($1) turn AMFI's checks off: amfi_get_out_of_my_way with a nonzero value (decimal or hex), or
# alone (the kernel reads a flag without a value as 1). The base is explicit (a leading 0 is decimal, never octal:
# "08" must not abort the script), and the words are split without globbing (a boot-arg may hold * or ?).
amfiArgOn() {
  local w v n words=()
  read -ra words <<< "$1" || true
  for w in ${words[@]+"${words[@]}"}; do
    case "$w" in
      amfi_get_out_of_my_way) return 0 ;;
      amfi_get_out_of_my_way=*)
        v="${w#*=}"
        [[ "$v" =~ ^(0[xX][0-9a-fA-F]+|[0-9]+)$ ]] || continue
        case "$v" in 0[xX]*) n=$((16#${v:2})) ;; *) n=$((10#$v)) ;; esac
        [ "$n" = 0 ] || return 0 ;;
    esac
  done
  return 1
}

# This boot's boot-args (kern.bootargs), and the next boot's (NVRAM)
bootArgsNow() { sysctl -n kern.bootargs 2>/dev/null; }
bootArgsNext() { nvram boot-args 2>/dev/null | sed -E 's/^boot-args[[:space:]]*//' || true; }

# AMFI is off in this boot (SIP off and the boot-arg): macOS starts any signed program, whatever it claims
amfiOff() { local args; [ "$(sipState)" = off ] && args="$(bootArgsNow)" && amfiArgOn "$args"; }

# --- Exec checks: whether macOS starts a loader copy at all. Its signature can look right and AMFI still refuse it
# (a layout or entitlement only an Apple-provisioned program may have), so the loader runs `--version` (no GPU, no
# prefix) and the result is kept per copy and boot in $execChecks ("<mode> <hash> <boot> <status>").
execChecks="$root/.kk-exec-checks"

# This boot (kern.boottime): a restart may change SIP or the boot-args, so it redoes the checks
bootId() { sysctl -n kern.boottime 2>/dev/null | sed -En 's/.*sec = ([0-9]+), usec = ([0-9]+).*/\1.\2/p'; }

# Runs $1 --version, killed after $2 seconds (15 by default); prints its exit status, 124 when it timed out
versionStatus() {
  local exe="$1" secs="${2:-15}" pid status=0 i
  "$exe" --version </dev/null >/dev/null 2>&1 &
  pid=$!
  for ((i = 0; i < secs * 10; i++)); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
  if kill -0 "$pid" 2>/dev/null; then
    kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    echo 124
    return
  fi
  wait "$pid" || status=$?
  echo "$status"
}

# The --version status of the loader copy of mode $1 ($2, identified by $3: its sha1 or cdhash), run once per copy
# and boot; a timeout isn't kept (it may pass next time), nor a result without a hash or a boot to file it under
execStatus() {
  local what="$1" exe="$2" hash="$3" boot status=""
  boot="$(bootId)"
  if [ -n "$hash" ] && [ -n "$boot" ] && [ -f "$execChecks" ]; then
    status="$(awk -v w="$what" -v h="$hash" -v b="$boot" '$1 == w && $2 == h && $3 == b { s = $4 } END { print s }' \
      "$execChecks" 2>/dev/null || true)"
  fi
  if [ -z "$status" ]; then
    status="$(versionStatus "$exe")"
    if [ "$status" != 124 ] && [ -n "$hash" ] && [ -n "$boot" ]; then
      { { grep -v "^$what " "$execChecks" 2>/dev/null || true; echo "$what $hash $boot $status"; } > "$execChecks.new" &&
        mv -f "$execChecks.new" "$execChecks"; } 2>/dev/null || rm -f "$execChecks.new" 2>/dev/null || true
    fi
  fi
  echo "$status"
}

# What an exec check's status ($1) says about mode $2's loader; nothing when it ran
execProblem() {
  case "$1" in
    0) ;;
    137|9) echo "macOS refused the $2 loader (exit $1)" ;;
    124) echo "the $2 loader didn't finish --version in 15 s" ;;
    *) echo "the $2 loader doesn't start (exit $1)" ;;
  esac
}

# Whether macOS lets the ad-hoc signed full loader have its entitlement in this boot: SIP off and the AMFI boot-arg.
# A custom SIP configuration (or csrutil output this doesn't know) is settled by running the full loader once
# (`wine --version`, no GPU): macOS kills it at exec if it refuses. permitWhy says why, either way.
permitWhy=""
permitResult=""
fullPermitted() {
  [ -n "$permitResult" ] || { checkFullPermitted && permitResult=0 || permitResult=1; }
  return "$permitResult"
}
checkFullPermitted() {
  local sip args where="this boot"
  sip="$(sipState)"
  if ! args="$(bootArgsNow)"; then args="$(bootArgsNext)"; where="NVRAM"; fi
  if ! amfiArgOn "$args"; then
    permitWhy="no amfi_get_out_of_my_way=1 in boot-args ($where)"
    [ "$where" = NVRAM ] || ! amfiArgOn "$(bootArgsNext)" || permitWhy+="; NVRAM has it: restart to apply"
    return 1
  fi
  case "$sip" in
    off) permitWhy="SIP is off and amfi_get_out_of_my_way=1 is set"; return 0 ;;
    on) permitWhy="SIP is on (macOS ignores amfi_get_out_of_my_way with SIP on)"; return 1 ;;
  esac
  local what="a custom SIP configuration"; [ "$sip" = custom ] || what="SIP state unknown (csrutil)"
  local full="$fullInstall/lib/wine/aarch64-unix/wine" status
  if [ ! -x "$full" ]; then permitWhy="$what, amfi_get_out_of_my_way=1, and no full loader to try"; return 1; fi
  status="$(versionStatus "$full")"
  if [ "$status" = 137 ] || [ "$status" = 9 ]; then
    permitWhy="$what with amfi_get_out_of_my_way=1, but macOS killed the entitled loader"
    return 1
  fi
  permitWhy="$what with amfi_get_out_of_my_way=1, and the entitled loader runs"
  return 0
}

# Each mode's readiness: returns 0 when its loader copy is there and usable, else sets <mode>Why to what's missing
fullWhy="" noentWhy="" profileModeWhy=""
fullInstalled() {
  local full="$fullInstall/lib/wine/aarch64-unix/wine"
  if [ ! -x "$full" ]; then fullWhy="Wine isn't installed in $fullInstall"; return 1; fi
  if ! entitlementsOf "$full" | grep -q 'com\.apple\.developer\.cross-architecture-support'; then
    fullWhy="its loader isn't signed with the entitlement (crispy.sh install)"
    return 1
  fi
  fullWhy=""
}

# noent's loader copy: next to ntdll.so of a Wine that runs without the entitlement and runs a session's
# processes with the copy that started it, with FEX installed, signed ad-hoc with no entitlement SIP refuses, and
# started by macOS (its `--version`, once per copy and boot). Checked once per run.
# What keeps the installed Wine from running in noent mode, or nothing: it must be our Wine (ntdll runs without the low
# 4 GB) and run new processes with the loader copy that's running or WINELOADER's (else they'd get the full loader)
noentWineProblem() {
  local ntdll="$fullInstall/lib/wine/aarch64-unix/ntdll.so"
  if [ ! -f "$ntdll" ]; then echo "Wine isn't installed in $fullInstall"
  elif ! LC_ALL=C grep -qa 'programs need the low 4GB' "$ntdll" 2>/dev/null; then
    echo "this Wine can't run without the entitlement (needs the Wine this repository builds, in $fullInstall)"
  elif ! LC_ALL=C grep -qa "isn't a loader of this Wine" "$ntdll" 2>/dev/null; then
    echo "this Wine's ntdll.so would start new processes with the full loader (needs Wine's loader copy change)"
  fi
}
noentResult=""
noentInstalled() {
  [ -n "$noentResult" ] || { checkNoentInstalled && noentResult=0 || noentResult=1; }
  return "$noentResult"
}
checkNoentInstalled() {
  local l="$noentLoader"
  noentWhy="$(noentWineProblem)"
  [ -z "$noentWhy" ] || return 1
  if [ ! -x "$l" ]; then noentWhy="no $(basename "$l") next to the loader (crispy.sh install)"; return 1; fi
  if [ ! -f "$fullInstall/lib/wine/aarch64-windows/libarm64ecfex.dll" ]; then
    noentWhy="FEX isn't installed yet (crispy.sh install)"
    return 1
  fi
  if ! codesign --verify "$l" >/dev/null 2>&1; then noentWhy="its loader isn't signed (crispy.sh install)"; return 1; fi
  local bad status problem
  bad="$(restrictedEntitlements "$l")"
  if [ -n "$bad" ]; then
    noentWhy="its loader claims entitlements an ad-hoc signature can't have with SIP on ($bad; crispy.sh install re-signs it)"
    return 1
  fi
  # Nothing above proves macOS starts it (its layout or another key may still need the entitlement): it has to run
  status="$(execStatus noent "$l" "$(shasum -a 1 < "$l" | cut -c1-40)")"
  problem="$(execProblem "$status" noent)"
  if [ -n "$problem" ]; then noentWhy="$problem"; return 1; fi
  noentWhy=""
}

# The profile mode's bundle: signed by an identity Apple issued to the profile's team, whose certificate the profile
# lists, with the profile's App ID and the entitlement; an embedded profile Apple signed that's current, grants the
# entitlement and covers this Mac; a Wine that runs its processes from the bundle (loader/bundle change); and, unless
# AMFI is off in this boot (where starting it proves nothing), a loader macOS starts. Checked once per run.
profileResult=""
profileReady() {
  [ -n "$profileResult" ] || { checkProfileReady && profileResult=0 || profileResult=1; }
  return "$profileResult"
}
checkProfileReady() {
  local bundle="$fullInstall/lib/wine/aarch64-unix/$bundleName" dir problem authority status cdhash
  if [ ! -d "$bundle" ]; then
    profileModeWhy="no $bundleName (crispy.sh install, with an identity and $signingDir/*.provisionprofile)"
    return 1
  fi
  if ! LC_ALL=C grep -qa '/Contents/MacOS' "$fullInstall/lib/wine/aarch64-unix/ntdll.so" 2>/dev/null; then
    profileModeWhy="this Wine's ntdll.so can't run its processes from $bundleName (needs Wine's loader/bundle change)"
    return 1
  fi
  if ! codesign --verify --strict "$bundle" >/dev/null 2>&1; then
    profileModeWhy="$bundleName's signature isn't valid (crispy.sh install)"
    return 1
  fi
  authority="$(codesign -dvv "$bundle" 2>&1 | sed -n 's/^Authority=//p' | head -1)"
  if [ -z "$authority" ]; then profileModeWhy="$bundleName is signed ad-hoc, not by an identity"; return 1; fi
  if ! entitlementsOf "$bundle" | grep -q 'com\.apple\.developer\.cross-architecture-support'; then
    profileModeWhy="$bundleName isn't signed with the entitlement"
    return 1
  fi
  dir="$(mktemp -d)"
  if ! decodeProfile "$bundle/Contents/embedded.provisionprofile" "$dir/p.plist"; then
    problem="no readable embedded.provisionprofile"
  else
    problem="$(profileProblem "$dir/p.plist")"
    [ -n "$problem" ] || problem="$(profileSignerProblem "$bundle/Contents/embedded.provisionprofile")"
    [ -z "$problem" ] || problem="its profile: $problem"
    [ -n "$problem" ] || problem="$(signatureProblem "$bundle" "$dir/p.plist")"
  fi
  rm -rf "$dir"
  if [ -n "$problem" ]; then profileModeWhy="$problem"; return 1; fi
  profileModeWhy="signed by $authority"
  amfiOff && return 0
  # What AMFI accepts is only known by starting it: once per bundle (cdhash) and boot
  cdhash="$(codesign -dvvv "$bundle" 2>&1 | sed -n 's/^CDHash=//p' | head -1)"
  status="$(execStatus profile "$bundle/Contents/MacOS/wine" "$cdhash")"
  problem="$(execProblem "$status" profile)"
  if [ -n "$problem" ]; then profileModeWhy="$problem: AMFI doesn't accept its signature and profile"; return 1; fi
  profileModeWhy="signed by $authority; macOS starts it"
}

# The mode setting, and where it comes from
modeSetting() {
  if [ -n "${CRISPY_MODE:-}" ]; then echo "$CRISPY_MODE"; return; fi
  local m; m="$(configValue mode || true)"
  echo "${m:-auto}"
}
modeSource() {
  if [ -n "${CRISPY_MODE:-}" ]; then echo "CRISPY_MODE"
  elif [ -n "$(configValue mode || true)" ]; then echo "crispy.conf"; else echo "default"; fi
}

# Picks the mode a run uses (mode, modeWhy); returns 1 when none can, modeWhy then says what each lacks. A mode set
# explicitly is used if it's there: full always (as before: `run` warns when macOS will likely refuse it), noent and
# profile only when installed and valid.
pickMode() {
  local want; want="$(modeSetting)"
  mode="" modeWhy=""
  case "$want" in
    full)
      mode=full
      if fullPermitted; then modeWhy="set to full; $permitWhy"; else modeWhy="set to full; macOS will likely refuse it: $permitWhy"; fi ;;
    noent)
      noentInstalled || { modeWhy="mode noent is set, but $noentWhy"; return 1; }
      mode=noent modeWhy="set to noent" ;;
    profile)
      profileReady || { modeWhy="mode profile is set, but $profileModeWhy"; return 1; }
      mode=profile modeWhy="set to profile; $profileModeWhy" ;;
    auto)
      if profileReady; then mode=profile modeWhy="auto: the provisioned loader is valid ($profileModeWhy)"; return 0; fi
      local fullOk=0; fullInstalled && fullPermitted && fullOk=1
      if [ "$fullOk" = 1 ]; then mode=full modeWhy="auto: $permitWhy"; return 0; fi
      [ -n "$fullWhy" ] || fullWhy="$permitWhy"
      if noentInstalled; then mode=noent modeWhy="auto: full can't run here ($fullWhy), no valid profile"; return 0; fi
      modeWhy="no mode can run Wine here. full: $fullWhy. noent: $noentWhy. profile: $profileModeWhy"
      return 1 ;;
    *) die "unknown mode '$want' ($(modeSource)): auto, full, noent or profile" ;;
  esac
}

# Points the loader and the prefix at the chosen mode's (one install for all modes)
applyMode() {
  prefixKind=full
  # The mode's copy runs every process: bin/wine (and wineboot) exec the copy WINELOADER names, and a Wine process
  # starts its children with the copy it runs from
  case "$mode" in
    profile) runLoader="$unixDir/$bundleName/Contents/MacOS/wine" ;;
    noent) runLoader="$noentLoader" prefixKind=noent ;;
    *) runLoader="$loader" ;;
  esac
  if [ "$runLoader" = "$loader" ]; then unset WINELOADER; else export WINELOADER="$runLoader"; fi
  prefix="${WINEPREFIX:-$(defaultPrefix)}"
  sessionFile="$prefix/.kk-session-msync"
}

# For commands that run Wine: the mode, or an error saying why none can run
selectMode() {
  pickMode || die "$modeWhy"
  applyMode
}

# A prefix is set up by full/profile Wine or by noent Wine, never both: the 32-bit setup is mode-specific (noent
# Wine offers no WoW64, so its prefixes have no syswow64 and no i386 emulator registered; a full prefix has both), and
# one session's processes all run with one loader copy. Each prefix records which set it up (.kk-prefix-mode; a
# prefix from before modes, with no record, was full's). The record decides once it's there: a new prefix's system.reg
# only appears when its wineserver first saves the registry, which may be after other runs have started in it.
checkPrefixKind() {
  [ -n "$(prefixRecord)" ] || { mkdir -p "$prefix" && echo "$prefixKind" > "$prefix/.kk-prefix-mode"; }
}
# What $prefix's 32-bit part is set up for: full, noent (none, or older than the prefix), nothing for a new prefix
prefixRecord() {
  if [ -s "$prefix/.kk-prefix-mode" ]; then cat "$prefix/.kk-prefix-mode"
  elif [ -f "$prefix/system.reg" ]; then echo full; fi
}

# The machine of a PE executable (4 hex digits: 014c i386, 01c4 ARMv7, 8664 x86_64, aa64 arm64), or nothing
peMachine() {
  local f="$1" off
  [ "$(od -An -tx1 -N2 "$f" 2>/dev/null | tr -d ' \n')" = 4d5a ] || return 1
  off="$(od -An -tu4 -j60 -N4 "$f" 2>/dev/null | tr -d ' \n')"
  [ -n "$off" ] && [ "$(od -An -tx1 -j"$off" -N4 "$f" 2>/dev/null | tr -d ' \n')" = 50450000 ] || return 1
  od -An -tx1 -j$((off + 4)) -N2 "$f" | awk '{ print $2 $1 }'
}

# An unsigned little-endian integer of $3 bytes (2 or 4) at offset $2 of file $1, or nothing past its end
peU() { od -An -tu"$3" -j"$2" -N"$3" "$1" 2>/dev/null | tr -d ' \n'; }

# Whether an i386 PE ($1) is a .NET AnyCPU program, which Wine runs as a 64-bit process (mscoree): a PE32 whose CLR
# header (data directory 14) says IL only (0x1), without 32BITREQUIRED (0x2) or 32BITPREFERRED (0x20000)
peAnyCpu() {
  local f="$1" pe opt count rva sections optSize sec i vsize va raw ptr span flags
  pe="$(peU "$f" 60 4)"; [ -n "$pe" ] || return 1
  opt=$((pe + 24))
  [ "$(peU "$f" "$opt" 2)" = 267 ] || return 1   # 0x10b: PE32
  count="$(peU "$f" $((opt + 92)) 4)"; [ -n "$count" ] && [ "$count" -ge 15 ] || return 1
  rva="$(peU "$f" $((opt + 0xD0)) 4)"; [ -n "$rva" ] && [ "$rva" != 0 ] || return 1
  sections="$(peU "$f" $((pe + 6)) 2)" optSize="$(peU "$f" $((pe + 20)) 2)"
  [ -n "$sections" ] && [ -n "$optSize" ] || return 1
  sec=$((opt + optSize))
  for ((i = 0; i < sections && i < 96; i++, sec += 40)); do
    vsize="$(peU "$f" $((sec + 8)) 4)" va="$(peU "$f" $((sec + 12)) 4)"
    raw="$(peU "$f" $((sec + 16)) 4)" ptr="$(peU "$f" $((sec + 20)) 4)"
    [ -n "$vsize" ] && [ -n "$va" ] && [ -n "$raw" ] && [ -n "$ptr" ] || return 1
    span=$((vsize > raw ? vsize : raw))
    if ((rva >= va && rva < va + span)); then
      flags="$(peU "$f" $((rva - va + ptr + 16)) 4)"
      [ -n "$flags" ] && (((flags & 0x1) && !(flags & 0x2) && !(flags & 0x20000)))
      return
    fi
  done
  return 1
}

# The Unix path of a program given to `run` (a Unix path, or a Windows one on a drive of the prefix), or nothing
unixProgramPath() {
  local p="$1" drive rest
  if [ -f "$p" ]; then echo "$p"; return; fi
  if [[ "$p" =~ ^([A-Za-z]):[\\/](.*)$ ]]; then
    drive="$(echo "${BASH_REMATCH[1]}" | tr 'A-Z' 'a-z')" rest="${BASH_REMATCH[2]//\\//}"
    [ -f "$prefix/dosdevices/$drive:/$rest" ] && echo "$prefix/dosdevices/$drive:/$rest"
  fi
  return 0
}

# noent mode runs 64-bit programs only (no low 4 GB for 32-bit ones): refuse a 32-bit program before Wine starts it
refuse32Bit() {
  [ "$mode" = noent ] || return 0
  local path machine
  path="$(unixProgramPath "$1")"
  [ -n "$path" ] && machine="$(peMachine "$path")" || return 0
  # A .NET AnyCPU program has an i386 header but runs as a 64-bit process
  if [ "$machine" = 014c ] && peAnyCpu "$path"; then return 0; fi
  case "$machine" in
    014c|01c0|01c2|01c4)
      die "$(basename "$path") is a 32-bit Windows program, and noent mode runs 64-bit programs only. Run it in" \
        "full mode (SIP off + amfi_get_out_of_my_way=1) or profile mode (a provisioned loader): crispy.sh mode" ;;
  esac
}

# Each mode's availability, the setting and the mode a run would use (`mode`, `check`; Crispy reads these lines)
modeReport() {
  local sip args now next
  sip="$(sipState)"
  echo "setting: $(modeSetting) ($(modeSource))"
  echo "SIP: $sip ($(csrutil status 2>/dev/null | head -1 || echo "no csrutil"))"
  [ "$sip" != custom ] || csrutil status 2>/dev/null | sed -En 's/^[[:space:]]+([A-Za-z].*: (en|dis)abled)\.?$/  \1/p'
  now="$(bootArgsNow || echo "?")" next="$(bootArgsNext)"
  echo "boot-args: this boot: ${now:-none}; NVRAM (next boot): ${next:-none}"
  local full=available
  if ! fullInstalled; then full="unavailable: $fullWhy"
  elif fullPermitted; then full="available ($permitWhy)"; else full="unavailable: $permitWhy"; fi
  echo "full: $full"
  if noentInstalled; then echo "noent: available ($noentLoader)"; else echo "noent: unavailable: $noentWhy"; fi
  if profileReady; then echo "profile: available ($profileModeWhy)"; else echo "profile: unavailable: $profileModeWhy"; fi
  if pickMode; then
    applyMode
    echo "active: $mode ($modeWhy)"
    echo "loader: $runLoader"
    echo "prefix: $prefix"
    echo "wineserver: $install/bin/wineserver"
    [ "$stage" = 0 ] || echo "stage: $install, FEX $fexInstall"
  else
    echo "active: none ($modeWhy)"
  fi
}

cmdMode() {
  case "${1:-}" in
    auto|full|noent|profile)
      setConfigValue mode "$1"
      note "mode: $1 (from the next run)"
      [ -z "${CRISPY_MODE:-}" ] || note "CRISPY_MODE=$CRISPY_MODE overrides it in this environment"
      modeReport ;;
    ""|status) modeReport ;;
    *) die "usage: $0 mode [auto|full|noent|profile]" ;;
  esac
}

# Refuses to install into a Wine install whose programs are running, unless told to (KK_INSTALL_FORCE=1): they have
# its files mapped (place() keeps even a forced install from changing files under them)
refuseRunning() {
  local servers; servers="$(installServers "$1" | tr '\n' ' ')"
  [ -n "$servers" ] || return 0
  [ "${KK_INSTALL_FORCE:-0}" = 1 ] ||
    die "Wine programs of $1 are running (wineserver ${servers% }): quit them first, or KK_INSTALL_FORCE=1"
  note "Wine programs of $1 are running (wineserver ${servers% }); installing anyway (KK_INSTALL_FORCE=1)"
}

# FEX, crispier-ffx and the Homebrew library links into the Wine install ($1, FEX from $2). The i386 emulator is there for
# full and profile modes; noent never uses it (Wine refuses an i386 process
# without the low 4 GB)
installTree() {
  local tree="$1" fex="$2" f
  local windows="$tree/lib/wine/aarch64-windows" unix="$tree/lib/wine/aarch64-unix"
  for f in lib{arm64ec,wow64}fex; do
    place "$fex/lib/wine/aarch64-windows/$f.dll" "$windows/$f.dll"
    place "$fex/lib/wine/aarch64-unix/$f.so" "$unix/$f.so"
  done
  note "FEX: libarm64ecfex.dll (x86_64) and libwow64fex.dll (i386) with their unix libraries"
  # crispier-ffx is a Wine builtin, so a DllOverrides "builtin" entry puts it in place of a game's own copy
  if [ -f "$kkFfx" ]; then place "$kkFfx" "$windows/amd_fidelityfx_vk.dll"; note "crispier-ffx (ARM64EC) installed as a builtin"; fi
  if [ -f "$kkFfxDx12" ]; then place "$kkFfxDx12" "$windows/amd_fidelityfx_dx12.dll"; note "crispier-ffx for D3D12 (ARM64EC) installed as a builtin"; fi
  # Wine dlopens the Vulkan loader, FreeType and GnuTLS by name. Its unix libraries search their own folder first
  # (LC_RPATH @loader_path/), so links there find Homebrew's copies without DYLD_FALLBACK_LIBRARY_PATH, which dyld
  # drops for restricted processes (SIP on with a provisioned entitlement). Homebrew's lib/ links survive upgrades.
  # A release brings its own copies there (build.sh release), which stay.
  local brewLib lib; brewLib="$(brew --prefix 2>/dev/null || echo /opt/homebrew)/lib"
  for lib in libvulkan.1.dylib libfreetype.6.dylib libgnutls.30.dylib; do
    if [ -f "$unix/$lib" ] && [ ! -L "$unix/$lib" ]; then
      continue
    elif [ -e "$brewLib/$lib" ]; then
      ln -sfn "$brewLib/$lib" "$unix/$lib.new" && mv -f "$unix/$lib.new" "$unix/$lib"
    else
      note "warning: $brewLib/$lib is missing (brew install vulkan-loader freetype gnutls)"
    fi
  done
  note "Vulkan loader, FreeType and GnuTLS linked next to Wine's unix libraries"
}

# The entitlements the noent loader is signed with: none that macOS restricts (com.apple.developer.*), only ones an
# ad-hoc signature may carry with SIP on. They matter only under the hardened runtime, which the loader isn't
# signed with; they say what it does (JIT, executable memory) should it ever be.
writeNoentEntitlements() {
  cat > "$1" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>com.apple.security.cs.allow-jit</key>
	<true/>
	<key>com.apple.security.cs.allow-unsigned-executable-memory</key>
	<true/>
	<key>com.apple.security.cs.disable-executable-page-protection</key>
	<true/>
	<key>com.apple.security.cs.disable-library-validation</key>
	<true/>
</dict>
</plist>
EOF
}

# A program's entitlements as XML (none: empty)
entitlementsOf() { codesign -d --entitlements - --xml "$1" 2>/dev/null || true; }

# The entitlements of a program ($1) an ad-hoc signature can't carry with SIP on, space-separated: every key but the
# hardened runtime's com.apple.security.cs.* (com.apple.developer.*, com.apple.private.*, any other restricted one)
restrictedEntitlements() {
  local keys; keys="$(entitlementsOf "$1" | grep -o '<key>[^<]*</key>' | sed 's/<[^>]*>//g' || true)"
  grep -v '^com\.apple\.security\.cs\.' <<< "$keys" | grep -v '^$' | tr '\n' ' ' | sed 's/ *$//' || true
}

# Signs a copy of the loader $1 ad-hoc with the entitlements file $2 and renames it over $3 (the loader itself by
# default): running Wine processes keep the file they started from
signLoaderCopy() {
  local dest="${3:-$1}"
  cp "$1" "$dest.new"
  codesign -f -s - --entitlements "$2" "$dest.new" 2>&1 | grep -v "replacing existing signature" || true
  mv -f "$dest.new" "$dest"
}

# A provisioning profile's contents ($1) as a plist ($2)
decodeProfile() { security cms -D -i "$1" > "$2" 2>/dev/null && plutil -lint "$2" >/dev/null 2>&1; }
plistValue() { plutil -extract "$2" raw -o - "$1" 2>/dev/null; }
# A value by PlistBuddy path (":Entitlements:com.apple.application-identifier": keys with dots)
plistKey() { /usr/libexec/PlistBuddy -c "Print $2" "$1" 2>/dev/null; }

# This Mac's provisioning UDID (what a development profile's ProvisionedDevices lists)
macUdid() { system_profiler SPHardwareDataType 2>/dev/null | sed -n 's/.*Provisioning UDID: //p'; }

# What makes a decoded provisioning profile ($1) unusable for the loader here: expired, no cross-architecture-support
# entitlement, this Mac not in its devices. Nothing when it's usable.
profileProblem() {
  local plist="$1" expires udid
  expires="$(plistValue "$plist" ExpirationDate || true)"
  if [ -z "$expires" ]; then echo "it has no expiration date (not a provisioning profile?)"; return; fi
  if [[ "$expires" < "$(date -u +%Y-%m-%dT%H:%M:%SZ)" ]]; then echo "it expired $expires"; return; fi
  if ! plutil -extract Entitlements json -o - "$plist" 2>/dev/null | grep -q '"com.apple.developer.cross-architecture-support"'; then
    echo "it doesn't grant com.apple.developer.cross-architecture-support (a paid team's App ID with the capability)"
    return
  fi
  [ "$(plistValue "$plist" ProvisionsAllDevices || true)" = true ] && return
  udid="$(macUdid)"
  if ! plutil -extract ProvisionedDevices json -o - "$plist" 2>/dev/null | grep -q "\"${udid:-none}\""; then
    echo "this Mac (provisioning UDID ${udid:-unknown}) isn't one of its devices"
  fi
}

# Why a provisioning profile file ($1) wasn't signed by Apple: its CMS signature must verify against the system's
# roots (security cms reports GoodSignature) and come from Apple's provisioning profile signing certificate. Nothing
# when it was.
profileSignerProblem() {
  local info id status
  info="$(security cms -D -n -h 0 -i "$1" 2>/dev/null || true)"
  id="$(sed -En 's/.*signer0\.id="([^"]*)".*/\1/p' <<< "$info" | head -1)"
  status="$(sed -En 's/.*signer0\.status=([A-Za-z]+).*/\1/p' <<< "$info" | head -1)"
  [ "$status" = GoodSignature ] || { echo "Apple didn't sign it (signature: ${status:-none}${id:+, by \"$id\"})"; return; }
  case "$id" in *"Provisioning Profile Signing") ;; *) echo "Apple's profile signing certificate didn't sign it (\"$id\")" ;; esac
}

# The SHA-1 of a DER certificate file (upper case, as security find-identity prints it)
certSha1() { shasum -a 1 < "$1" | cut -c1-40 | tr a-f A-F; }

# The SHA-1s of the certificates a decoded profile ($1) lets sign (DeveloperCertificates), one per line
profileCertHashes() {
  local i=0 b64
  while b64="$(plutil -extract "DeveloperCertificates.$i" raw -o - "$1" 2>/dev/null)" && [ -n "$b64" ]; do
    base64 -D <<< "$b64" | shasum -a 1 | cut -c1-40 | tr a-f A-F
    i=$((i + 1))
  done
}

# The App ID a signature's (or a profile's) entitlements file ($1) names: macOS's key, else iOS's
appIdOf() { plistKey "$1" :com.apple.application-identifier || plistKey "$1" :application-identifier || true; }

# Why the signature of a bundle ($1) doesn't match its decoded profile ($2) as AMFI checks it: a certificate Apple
# issued to the profile's team (not a test or self-signed one, not another team's), one of the profile's
# DeveloperCertificates, and the profile's App ID (or one its wildcard covers). Nothing when it matches.
signatureProblem() {
  local bundle="$1" plist="$2" team dir leaf want have sigTeam
  team="$(plistKey "$plist" :TeamIdentifier:0 || true)"
  [ -n "$team" ] || { echo "its profile names no team"; return; }
  if ! codesign --verify --strict -R="anchor apple generic and certificate leaf[subject.OU] = \"$team\"" "$bundle" \
       >/dev/null 2>&1; then
    echo "$bundleName isn't signed by a certificate Apple issued to the profile's team ($team)"
    return
  fi
  dir="$(mktemp -d)"
  codesign -d --extract-certificates="$dir/c" "$bundle" >/dev/null 2>&1 || true
  leaf=""; [ -s "$dir/c0" ] && leaf="$(certSha1 "$dir/c0")"
  if [ -z "$leaf" ] || ! grep -qx -- "$leaf" <<< "$(profileCertHashes "$plist")"; then
    rm -rf "$dir"
    echo "$bundleName's signing certificate (${leaf:-none}) isn't one of its profile's DeveloperCertificates"
    return
  fi
  plutil -extract Entitlements xml1 -o "$dir/want.plist" "$plist" 2>/dev/null || true
  entitlementsOf "$bundle" > "$dir/have.plist"
  want="$(appIdOf "$dir/want.plist")" have="$(appIdOf "$dir/have.plist")"
  sigTeam="$(plistKey "$dir/have.plist" :com.apple.developer.team-identifier || true)"
  rm -rf "$dir"
  if [ -z "$have" ] || { [ "$have" != "$want" ] && { [ "${want: -1}" != "*" ] || [[ "$have" != "${want%\*}"* ]]; }; }; then
    echo "$bundleName's App ID (${have:-none}) isn't its profile's (${want:-none})"
    return
  fi
  if [ -n "$sigTeam" ] && [ "$sigTeam" != "$team" ]; then
    echo "$bundleName's team identifier ($sigTeam) isn't its profile's ($team)"
  fi
}

# The SHA-1s of the valid code signing identities (in keychain $2, or the default ones) that a name or SHA-1 ($1)
# names, as codesign -s matches them, one per line
identityHashes() {
  security find-identity -v -p codesigning ${2:+"$2"} 2>/dev/null |
    awk -v id="$1" '$2 ~ /^[0-9A-F]+$/ && length($2) == 40 {
      name = $0; sub(/^[^"]*"/, "", name); sub(/"[^"]*$/, "", name)
      if (toupper(id) == $2 || index(name, id)) print $2 }' | sort -u
}

# The provisioning profile `install` signs the bundle with: the newest usable one in $signingDir (Apple-signed,
# current, granting the entitlement to this Mac) that lists one of the identity's certificates ($1: their SHA-1s), in
# pickedProfile, with that certificate's SHA-1 in pickedIdentity; profileWhy says why there is none
profileWhy=""
pickedProfile=""
pickedIdentity=""
pickProfile() {
  local hashes="$1" f plist problem first="" dir h certs; dir="$(mktemp -d)"
  plist="$dir/profile.plist"
  # newest first
  while IFS= read -r f; do
    [ -f "$f" ] || continue
    pickedIdentity=""
    if ! decodeProfile "$f" "$plist"; then problem="it can't be decoded"; else problem="$(profileProblem "$plist")"; fi
    [ -n "$problem" ] || problem="$(profileSignerProblem "$f")"
    if [ -z "$problem" ]; then
      certs="$(profileCertHashes "$plist")"
      for h in $hashes; do grep -qx -- "$h" <<< "$certs" && { pickedIdentity="$h"; break; }; done
      [ -n "$pickedIdentity" ] || problem="it doesn't list the signing identity's certificate ($(echo $hashes | tr ' ' ','))"
    fi
    if [ -z "$problem" ]; then rm -rf "$dir"; pickedProfile="$f"; return 0; fi
    [ -n "$first" ] || first="$(basename "$f"): $problem"
  done < <(ls -t "$signingDir"/*.provisionprofile 2>/dev/null)
  rm -rf "$dir"
  profileWhy="${first:-no provisioning profile in $signingDir (*.provisionprofile)}"
  return 1
}

# The signing identity for the profile mode's loader (`identity`), and the keychain it's in (CRISPY_KEYCHAIN or
# keychain= in crispy.conf; the default keychains otherwise)
signingIdentity() { local i="${CRISPY_IDENTITY:-$(configValue identity || true)}"; [ "$i" = none ] || echo "$i"; }
signingKeychain() { echo "${CRISPY_KEYCHAIN:-$(configValue keychain || true)}"; }

# The profile mode's loader: a copy of the full loader as the executable of WineLoader.app next to ntdll.so, with the
# provisioning profile embedded, signed with the identity and the entitlements the profile grants. Skipped, with a
# note saying why, without an identity or a usable profile.
installProfile() {
  local identity keychain profile dir bundle new appId team bundleId idPrefix hashes problem
  identity="$(signingIdentity)"
  keychain="$(signingKeychain)"
  bundle="$fullInstall/lib/wine/aarch64-unix/$bundleName"
  if [ -z "$identity" ]; then
    note "profile: skipped (no signing identity: crispy.sh identity \"Apple Development: …\" or \"Developer ID Application: …\")"
    return 0
  fi
  # The identity's certificates (a valid identity only: an untrusted one never chains to Apple), and a profile that
  # lists one of them; the bundle is signed with that very certificate (its SHA-1), never another of the same name
  hashes="$(identityHashes "$identity" "$keychain")"
  if [ -z "$hashes" ]; then
    note "profile: skipped (\"$identity\" isn't a valid code signing identity in the keychain${keychain:+ $keychain}:" \
      "security find-identity -v -p codesigning)"
    return 0
  fi
  if ! pickProfile "$hashes"; then note "profile: skipped ($profileWhy)"; return 0; fi
  profile="$pickedProfile"
  dir="$(mktemp -d)"
  decodeProfile "$profile" "$dir/profile.plist"
  # The bundle identifier and the entitlements Xcode signs with: the profile's App ID (a wildcard one gets a name)
  appId="$(plistKey "$dir/profile.plist" :Entitlements:com.apple.application-identifier ||
           plistKey "$dir/profile.plist" :Entitlements:application-identifier || true)"
  team="$(plistKey "$dir/profile.plist" :TeamIdentifier:0 || true)"
  [ -n "$team" ] || team="${appId%%.*}"
  idPrefix="${appId%%.*}"; [ -n "$appId" ] || idPrefix="$team"
  bundleId="${appId#*.}"
  case "$bundleId" in ""|"*") bundleId="org.crispier.crispy.wine" ;; *"*") bundleId="${bundleId%\*}winearm64" ;; esac
  new="$bundle.new"
  rm -rf "$new"
  mkdir -p "$new/Contents/MacOS"
  cp "$loader" "$new/Contents/MacOS/wine"
  cp "$profile" "$new/Contents/embedded.provisionprofile"
  cat > "$new/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key><string>English</string>
	<key>CFBundleExecutable</key><string>wine</string>
	<key>CFBundleIdentifier</key><string>$bundleId</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>CFBundleName</key><string>Wine</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleShortVersionString</key><string>1.0</string>
	<key>CFBundleVersion</key><string>1</string>
	<key>NSPrincipalClass</key><string>WineApplication</string>
	<key>LSUIElement</key><string>1</string>
</dict>
</plist>
EOF
  {
    cat <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>com.apple.developer.cross-architecture-support</key>
	<true/>
EOF
    [ -z "$team" ] || printf '\t<key>com.apple.application-identifier</key>\n\t<string>%s</string>\n\t<key>com.apple.developer.team-identifier</key>\n\t<string>%s</string>\n' "$idPrefix.$bundleId" "$team"
    printf '</dict>\n</plist>\n'
  } > "$dir/loader.entitlements"
  if ! codesign -f -s "$pickedIdentity" ${keychain:+--keychain "$keychain"} --timestamp=none \
         --entitlements "$dir/loader.entitlements" "$new" > "$dir/sign.log" 2>&1 ||
     ! codesign --verify --strict "$new" >> "$dir/sign.log" 2>&1; then
    note "profile: skipped (signing $bundleName failed: $(grep -v 'replacing existing signature' "$dir/sign.log" | tr '\n' ' '))"
    rm -rf "$new" "$dir"
    return 0
  fi
  # What profileReady will check: never put a bundle in place that doesn't match its profile
  problem="$(signatureProblem "$new" "$dir/profile.plist")"
  if [ -n "$problem" ]; then
    note "profile: skipped (the signed $bundleName doesn't match $(basename "$profile"): $problem)"
    rm -rf "$new" "$dir"
    return 0
  fi
  rm -rf "$dir"
  # A new bundle in place of the old: running Wine processes keep the files they started from
  if [ -d "$bundle" ]; then mv "$bundle" "$bundle.old.$$"; fi
  mv "$new" "$bundle"
  rm -rf "$bundle.old.$$"
  note "profile: $bundleName signed by \"$identity\" ($pickedIdentity) with $(basename "$profile") ($idPrefix.$bundleId)"
}

# Saves a value that may hold any character but a newline (an identity's name)
setConfigText() {
  touch "$config"
  { grep -v "^$1=" "$config" || true; echo "$1=$2"; } > "$config.new" && mv -f "$config.new" "$config"
}

cmdIdentity() {
  local keychain; keychain="$(signingKeychain)"
  case "${1:-}" in
    "")
      echo "identity: $(signingIdentity || true)" | sed 's/: $/: none (the profile mode is not signed by install)/'
      security find-identity -v -p codesigning ${keychain:+"$keychain"} 2>/dev/null || true ;;
    -h|--help) die "usage: $0 identity [<name or SHA-1>|none]" ;;
    *)
      setConfigText identity "$1"
      note "signing identity for the profile mode: $1 (used by the next install)" ;;
  esac
}

cmdInstall() {
  [ -x "$loader" ] || die "Wine isn't installed in $install (crispy.sh upgrade <Wine build tree>)"
  [ -f "$fexInstall/lib/wine/aarch64-windows/libarm64ecfex.dll" ] || die "FEX isn't built (see ARM64-WRAPPER.md)"
  refuseRunning "$install"
  installTree "$install" "$fexInstall"
  # One install, a signed copy of its loader per mode. full: the loader itself, with the entitlement
  cat > "$root/wine.entitlements" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>com.apple.developer.cross-architecture-support</key>
	<true/>
</dict>
</plist>
EOF
  signLoaderCopy "$loader" "$root/wine.entitlements"
  note "full: $(basename "$loader") signed (ad-hoc) with the cross-architecture-support entitlement"
  # noent: a copy next to it with no restricted entitlement, when this Wine can run that way
  local problem; problem="$(noentWineProblem)"
  if [ -n "$problem" ]; then
    rm -f "$noentLoader"
    note "noent: skipped ($problem)"
  else
    writeNoentEntitlements "$root/noent.entitlements"
    signLoaderCopy "$loader" "$root/noent.entitlements" "$noentLoader"
    local bad; bad="$(restrictedEntitlements "$noentLoader")"
    [ -z "$bad" ] || die "noent: $(basename "$noentLoader") still carries entitlements SIP refuses after signing: $bad"
    note "noent: $(basename "$noentLoader") signed (ad-hoc) without restricted entitlements (runs with SIP on)"
  fi
  # profile: the bundle, with a signing identity and a provisioning profile
  installProfile
}

# --- upgrade, rollback-install: a new Wine and FEX staged next to the live ones and swapped in by renaming ---

# Runs a command ($3...) with its output in $2, killed after $1 seconds; returns its status (124: timed out)
runLimited() {
  local secs="$1" log="$2" pid status=0 i
  shift 2
  "$@" > "$log" 2>&1 < /dev/null &
  pid=$!
  for ((i = 0; i < secs * 10; i++)); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
  if kill -0 "$pid" 2>/dev/null; then
    kill -TERM "$pid" 2>/dev/null || true
    sleep 1
    kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    return 124
  fi
  wait "$pid" || status=$?
  return "$status"
}

# A copy of the tree $1 at $2 (an APFS clone when it can be)
cloneTree() {
  cp -cR "$1" "$2" 2>/dev/null && return 0
  rm -rf "$2"
  cp -R "$1" "$2"
}

# A test program ($1: hello or vkprobe) for $2 (aarch64, x86_64 or i686): tests/ in the root or next to this
# script, else built from tests/$1.c with the root's llvm-mingw into $3
testExe() {
  local name="$1" arch="$2" dir="$3" d cc
  for d in "$root/tests" "$(dirname "$self")/tests"; do
    [ -f "$d/$name-$arch.exe" ] && { echo "$d/$name-$arch.exe"; return 0; }
  done
  cc="$(ls -d "$root"/toolchain/*/bin/"$arch"-w64-mingw32-clang 2>/dev/null | head -1)"
  for d in "$root/tests" "$(dirname "$self")/tests"; do
    if [ -n "$cc" ] && [ -f "$d/$name.c" ] && "$cc" -O2 "$d/$name.c" -o "$dir/$name-$arch.exe" > /dev/null 2>&1; then
      echo "$dir/$name-$arch.exe"
      return 0
    fi
  done
  return 1
}

# The self-check of a staged install ($1, FEX $2): each loader copy macOS lets run starts (--version, --host-mode),
# then a throwaway prefix is made and test programs run in it, in the mode a run would pick: hello as aarch64 and
# x86_64, and in a mode with 32-bit programs (full, profile) as i686 too, since FEX's libwow64fex runs every 32-bit
# launcher, installer and helper there; then vkprobe (Crispier through the Vulkan loader: an instance and a GPU)
# as x86_64, and as i686 in those modes, when tests/ has it or can build it
upgradeCheck() {
  local next="$1" fexNext="$2" dir="$root/.upgrade-check" copy exe pfx st=0 out runMode="" t name arch want required
  local unix="$next/lib/wine/aarch64-unix"
  rm -rf "$dir" && mkdir -p "$dir"
  for copy in wine wine-noent; do
    exe="$unix/$copy"
    [ -x "$exe" ] || continue
    if [ "$copy" = wine ] && ! fullPermitted; then note "check: $copy not started ($permitWhy)"; continue; fi
    runLimited 15 "$dir/$copy-version.log" "$exe" --version || { echo "error: $copy --version failed (exit $?): $(tail -3 "$dir/$copy-version.log")" >&2; return 1; }
    runLimited 15 "$dir/$copy-host-mode.log" "$exe" --host-mode || { echo "error: $copy --host-mode failed (exit $?): $(tail -3 "$dir/$copy-host-mode.log")" >&2; return 1; }
    note "check: $copy: $(head -1 "$dir/$copy-version.log"), $(head -1 "$dir/$copy-host-mode.log")"
  done
  pfx="$(mktemp -d "$root/.upgrade-prefix.XXXXXX")"
  local env=(env CRISPY_INSTALL="$next" CRISPY_FEX="$fexNext" WINEPREFIX="$pfx" KK_GAME_MODE=system MTL_HUD_ENABLED=0)
  runLimited 900 "$dir/prefix.log" "${env[@]}" bash "$self" prefix || st=$?
  if [ "$st" = 0 ]; then
    # name|arch|what its output must have (an extended regular expression)|required. The 32-bit ones are added
    # once the first run says which mode the prefix is in
    local tests=("hello|aarch64|hello from 64-bit|1" "hello|x86_64|hello from 64-bit|1" "vkprobe|x86_64|^64-bit: [1-9]|0")
    for ((t = 0; t < ${#tests[@]}; t++)); do
      IFS="|" read -r name arch want required <<< "${tests[$t]}"
      if ! exe="$(testExe "$name" "$arch" "$dir")"; then
        if [ "$required" = 1 ]; then
          echo "error: no $name-$arch.exe (in $root/tests, or tests/$name.c and llvm-mingw in $root/toolchain)" >&2
          st=1
          break
        fi
        note "check: $name $arch skipped (no $name-$arch.exe, nor tests/$name.c and llvm-mingw to build it)"
        continue
      fi
      runLimited 180 "$dir/$name-$arch.log" "${env[@]}" bash "$self" run "$exe" || st=$?
      if [ "$st" = 0 ] && out="$(grep -a -E -m1 "$want" "$dir/$name-$arch.log")"; then
        if [ -z "$runMode" ]; then
          runMode="$(sed -n 's/^==> mode: \([a-z]*\) .*/\1/p' "$dir/$name-$arch.log" | head -1)"
          note "check: $(grep -a -m1 '^==> mode' "$dir/$name-$arch.log" | sed 's/^==> //' | cut -c1-140)"
          case "$runMode" in
            full|profile) tests+=("hello|i686|hello from 32-bit|1" "vkprobe|i686|^32-bit: [1-9]|0") ;;
            *) note "check: no 32-bit programs in $runMode mode (hello and vkprobe i686 not run)" ;;
          esac
        fi
        note "check: $name $arch: $(echo "$out" | sed 's/^ *//' | cut -c1-120)"
      else
        echo "error: $name $arch failed (exit $st): $(grep -av '^==>' "$dir/$name-$arch.log" | tail -3)" >&2
        st=1
        break
      fi
    done
  else
    echo "error: making a prefix failed (exit $st): $(tail -3 "$dir/prefix.log")" >&2
  fi
  WINEPREFIX="$pfx" "$next/bin/wineserver" -k > /dev/null 2>&1 || true
  WINEPREFIX="$pfx" runLimited 30 /dev/null "$next/bin/wineserver" -w || true
  rm -rf "$pfx"
  [ "$st" = 0 ] && rm -rf "$dir"
  return "$st"
}

# The digests of a staged tree ($2: install.next or install-fex.next), as .kk-upgrade-checked records them for the
# check that passed. content ($1): every file's sha256 (upgrade --swap; ~7 s for a 2.3 GB install); files: every
# path's size, mtime and link target (each staged run; instant). Nothing (and status 1) when the tree isn't there.
treeDigest() {
  [ -d "$2" ] || return 1
  (
    cd "$2" || exit 1
    # Not part of what was checked: the loader's Dock-named hard links and their list, which runs add and remove (only
    # names of the very same file as the loader next to them)
    local u=lib/wine/aarch64-unix l; local -a skip=(! -path "./.kk-upgrade-checked*" ! -path "./$u/.kk-dock-names*")
    for l in wine wine-noent; do
      [ ! -f "$u/$l" ] || skip+=(! \( -path "./$u/*" -samefile "$u/$l" ! -name "$l" \))
    done
    if [ "$1" = content ]; then
      find . -type f "${skip[@]}" -print0 | LC_ALL=C sort -z | xargs -0 shasum -a 256
    else
      find . \( -type f -o -type l \) "${skip[@]}" -print0 | LC_ALL=C sort -z | xargs -0 stat -f '%N %z %m %Y'
    fi | shasum -a 256 | cut -c1-64
  )
}

# The FEX version a FEX DLL ($1) was built as: git describe of its source (FEX-2611.1-1-gb1cc50a, -dirty with
# uncommitted changes), which FEX's CMake reads when it configures; "unknown" when the DLL has none
fexVersionOf() {
  local v
  v="$(LC_ALL=C grep -aoE 'FEX-[0-9]+(\.[0-9]+)*-[0-9]+-g[0-9a-f]{7,}(-dirty)?' "$1" 2>/dev/null | head -1 || true)"
  echo "${v:-unknown}"
}

# Records the stage ($1 Wine, $2 FEX) as checked: both digests of both trees, and the sha256 of the files that
# decide how Wine runs (to compare by hand)
recordStage() {
  local next="$1" fexNext="$2" f
  {
    echo "content $(treeDigest content "$next") $(treeDigest content "$fexNext")"
    echo "files $(treeDigest files "$next") $(treeDigest files "$fexNext")"
    for f in bin/wine bin/wineserver lib/wine/aarch64-unix/{wine,wine-noent,ntdll.so,libarm64ecfex.so,libwow64fex.so} \
             lib/wine/aarch64-windows/{ntdll.dll,libarm64ecfex.dll,libwow64fex.dll}; do
      [ -f "$next/$f" ] && echo "sha256 $(shasum -a 256 < "$next/$f" | cut -c1-64) $f"
    done
  } > "$root/.kk-upgrade-checked.new" && mv -f "$root/.kk-upgrade-checked.new" "$next/.kk-upgrade-checked"
}

# Why the stage ($1 Wine, $2 FEX) isn't the one that passed its check, by the digest kind $3; nothing when it is
stageProblem() {
  local next="$1" fexNext="$2" kind="$3" record="$1/.kk-upgrade-checked" want have
  [ -d "$next" ] || { echo "there is no staged install ($next)"; return; }
  [ -d "$fexNext" ] || { echo "there is no staged FEX ($fexNext)"; return; }
  want="$(sed -n "s/^$kind //p" "$record" 2>/dev/null | head -1)"
  [ -n "$want" ] || { echo "$next hasn't passed its check (or was checked by an older crispy.sh)"; return; }
  have="$(treeDigest "$kind" "$next") $(treeDigest "$kind" "$fexNext")" || true
  [ "$have" = "$want" ] || echo "$next or $fexNext changed after its check"
}

# Refuses when a Wine program of one of the installs named runs: they have its files mapped, and its directory
# is about to be renamed
refuseRunningAny() {
  local d servers=""
  for d in "$@"; do servers+="$(installServers "$d" | tr '\n' ' ')"; done
  [ -z "$servers" ] || die "Wine programs of this install are running (wineserver ${servers% }): quit them first" \
    "(wineserver -k), then $0 ${swapHint:-upgrade --swap}"
}

# Swaps the staged installs in: $1 -> $1.prev and $1.next -> $1 for install and install-fex (an older .prev is
# deleted once both swapped); everything put back if a rename fails
swapStaged() {
  local d stamp=".discard-$$" done=()
  for d in "$root/install" "$root/install-fex"; do
    [ -d "$d.next" ] || continue
    if [ -e "$d.prev" ]; then mv "$d.prev" "$d.prev$stamp" || break; fi
    if [ -e "$d" ] && ! mv "$d" "$d.prev"; then mv "$d.prev$stamp" "$d.prev" 2>/dev/null || true; break; fi
    if ! mv "$d.next" "$d"; then
      mv "$d.prev" "$d" 2>/dev/null || true
      mv "$d.prev$stamp" "$d.prev" 2>/dev/null || true
      break
    fi
    done+=("$d")
  done
  if [ -d "$root/install.next" ] || [ -d "$root/install-fex.next" ]; then
    for d in ${done[@]+"${done[@]}"}; do
      mv "$d" "$d.next" && mv "$d.prev" "$d" && { mv "$d.prev$stamp" "$d.prev" 2>/dev/null || true; }
    done
    die "renaming the staged install in failed; the live install is as it was"
  fi
  for d in "$root/install" "$root/install-fex"; do rm -rf "$d.prev$stamp"; done
  rm -f "$root/install/.kk-upgrade-checked"
}

cmdUpgrade() {
  local next="$root/install.next" fexNext="$root/install-fex.next" src fexSrc prefixDir destDir wineSrc d problem same fex
  self="$(cd "$(dirname "$0")" && pwd -P)/$(basename "$0")"
  [ -z "${CRISPY_INSTALL:-}${CRISPY_FEX:-}" ] || die "upgrade replaces $root/install itself: unset CRISPY_INSTALL and CRISPY_FEX"
  install="$root/install" fexInstall="$root/install-fex"
  if [ "${1:-}" = --swap ]; then
    [ $# = 1 ] || die "usage: $0 upgrade --swap (swaps the stage upgrade made and checked; stage first: $0 upgrade <wine> [<fex>])"
    # Exactly the trees that passed: a stage changed since (a rebuild into it, a file edited) is checked again first
    note "checking the stage is what passed its check (sha256 of every file)"
    problem="$(stageProblem "$next" "$fexNext" content)"
    [ -z "$problem" ] || die "not swapping: $problem. Stage it again: $0 upgrade <wine> [<fex>]"
    refuseRunningAny "$install" "$next"
    swapStaged
    note "upgraded: $install is $(head -1 "$install/.kk-upgrade-version" 2>/dev/null || echo the staged Wine)$( [ ! -d "$root/install.prev" ] || echo "; the previous one is $root/install.prev ($0 rollback-install)")"
    for d in "$(defaultPrefix 1)" "$(defaultPrefix 1)-noent"; do
      [ ! -e "$d" ] || note "$d is no longer used by anything: rm -rf it when its game settings aren't needed"
    done
    note "next: the first run in each prefix sets it up for this Wine first (as $0 prefix does; under a time limit)"
    return
  fi
  [ "${1:-}" != --stage-only ] || shift
  [ -n "${1:-}" ] && [ $# -le 2 ] ||
    die "usage: $0 upgrade [--stage-only] <Wine build tree or installed tree> [<FEX installed tree>] | upgrade --swap"
  src="$(cd "$1" 2>/dev/null && pwd -P)" || die "no such directory: $1"
  fexSrc="$(cd "${2:-$fexInstall}" 2>/dev/null && pwd -P)" || die "no such directory: ${2:-$fexInstall}"
  for d in "$install" "$root/install.prev" "$next"; do
    [ "$src" != "$(cd "$d" 2>/dev/null && pwd -P)" ] || die "$1 is $d: upgrade from a build tree or another install"
  done
  for d in "$root/install-fex.prev" "$fexNext"; do
    [ "$fexSrc" != "$(cd "$d" 2>/dev/null && pwd -P)" ] || die "${2:-$fexInstall} is $d: upgrade FEX from another tree"
  done
  [ -f "$fexSrc/lib/wine/aarch64-windows/libarm64ecfex.dll" ] && [ -f "$fexSrc/lib/wine/aarch64-unix/libarm64ecfex.so" ] ||
    die "$fexSrc isn't a FEX install (lib/wine/aarch64-windows/libarm64ecfex.dll, lib/wine/aarch64-unix/libarm64ecfex.so)"
  refuseRunningAny "$next"
  setAsideStagePrefixes
  rm -rf "$next" "$fexNext" "$root/.install.stage"
  if [ -f "$src/Makefile" ] && prefixDir="$(sed -n 's/^prefix = //p' "$src/Makefile")" && [ -n "$prefixDir" ]; then
    destDir="$root/.install.stage"
    note "staging: make install from $src (DESTDIR $destDir)"
    PATH="$(ls -d "$root"/toolchain/*/bin 2>/dev/null | tr '\n' ':')$PATH" \
      make -C "$src" install DESTDIR="$destDir" > "$root/.upgrade-make.log" 2>&1 ||
      die "make install failed: $(tail -5 "$root/.upgrade-make.log") (log: $root/.upgrade-make.log)"
    [ -d "$destDir$prefixDir" ] || die "make install put nothing in $destDir$prefixDir"
    mv "$destDir$prefixDir" "$next" && rm -rf "$destDir" "$root/.upgrade-make.log"
    # The source tree the build is of (for the record of what was staged)
    wineSrc="$(sed -n 's/^srcdir = //p' "$src/Makefile")"
    case "$wineSrc" in ""|/*) ;; *) wineSrc="$src/$wineSrc" ;; esac
  elif [ -x "$src/bin/wine" ] && [ -f "$src/lib/wine/aarch64-unix/ntdll.so" ]; then
    note "staging: a copy of $src"
    cloneTree "$src" "$next"
  else
    die "$src is neither a configured Wine build tree (Makefile with a prefix) nor a Wine install (bin/wine, lib/wine/aarch64-unix/ntdll.so)"
  fi
  [ -x "$next/bin/wine" ] && [ -f "$next/lib/wine/aarch64-unix/ntdll.so" ] || die "the staged $next has no Wine"
  cloneTree "$fexSrc" "$fexNext"
  note "staged: Wine in $next, FEX in $fexNext (the live install is untouched)"
  CRISPY_INSTALL="$next" CRISPY_FEX="$fexNext" bash "$self" install ||
    die "signing the staged install failed; the live install is unchanged ($next kept)"
  upgradeCheck "$next" "$fexNext" || die "the staged install failed its check; the live install is unchanged ($next kept for a look, not swappable)"
  # What was staged, recorded with the stage (and covered by its digests): the Wine version (first line), the Wine
  # source commit for a build tree, and the FEX version built into its DLLs (git describe of its source) with their
  # sha256; FEX's line goes to install-fex.next too
  runLimited 15 "$next/.kk-upgrade-version" "$next/lib/wine/aarch64-unix/wine-noent" --version ||
    runLimited 15 "$next/.kk-upgrade-version" "$next/bin/wine" --version || true
  fex="fex: $(fexVersionOf "$fexNext/lib/wine/aarch64-windows/libarm64ecfex.dll"), from $fexSrc ($(for d in libarm64ecfex libwow64fex; do
    printf '%s.dll sha256 %s ' "$d" "$(shasum -a 256 < "$fexNext/lib/wine/aarch64-windows/$d.dll" | cut -c1-16)"; done | sed 's/ $//'))"
  {
    [ -z "${wineSrc:-}" ] || echo "wine source: $(cd "$wineSrc" 2>/dev/null && pwd -P || echo "$wineSrc") at" \
      "$(git -C "$wineSrc" describe --always --dirty --abbrev=12 2>/dev/null || echo "?") ($(git -C "$wineSrc" rev-parse HEAD 2>/dev/null || echo "not a git tree"))"
    echo "$fex"
    # crispier-ffx is copied in from its build at staging time: which one (and whether the live install has the same)
    for d in amd_fidelityfx_vk amd_fidelityfx_dx12; do
      [ -f "$next/lib/wine/aarch64-windows/$d.dll" ] || continue
      problem="$(shasum -a 256 < "$next/lib/wine/aarch64-windows/$d.dll" | cut -c1-16)" same=""
      if [ -f "$install/lib/wine/aarch64-windows/$d.dll" ]; then
        cmp -s "$next/lib/wine/aarch64-windows/$d.dll" "$install/lib/wine/aarch64-windows/$d.dll" &&
          same=" (as live)" || same=" (differs from the live install's)"
      fi
      echo "crispier-ffx: $d.dll sha256 $problem$same"
    done
  } >> "$next/.kk-upgrade-version"
  echo "$fex" > "$fexNext/.kk-upgrade-version"
  sed 's/^/==> staged /' "$next/.kk-upgrade-version"
  recordStage "$next" "$fexNext"
  note "staged and checked: $next is $(head -1 "$next/.kk-upgrade-version" 2>/dev/null || echo the new Wine), with $fexNext; the live install is unchanged"
  note "try it first: $0 --stage run <program> (in $(defaultPrefix 1), an APFS clone of the live prefix made at the first staged run: the live prefix is never touched)"
  note "then make it live: $0 upgrade --swap (the current install stays as install.prev for rollback-install)"
}

# Swaps $1 and $1.prev by renaming; returns 1, with both as they were, if a rename fails
swapPrev() {
  local d="$1"
  mv "$d" "$d.swap" || return 1
  if ! mv "$d.prev" "$d"; then mv "$d.swap" "$d"; return 1; fi
  if ! mv "$d.swap" "$d.prev"; then mv "$d" "$d.prev"; mv "$d.swap" "$d"; return 1; fi
}

cmdRollbackInstall() {
  [ -z "${CRISPY_INSTALL:-}${CRISPY_FEX:-}" ] || die "rollback-install swaps $root/install itself: unset CRISPY_INSTALL and CRISPY_FEX"
  install="$root/install"
  [ -d "$root/install.prev" ] || die "no $root/install.prev to go back to"
  swapHint="rollback-install"
  refuseRunningAny "$install" "$root/install.prev"
  swapPrev "$root/install" || die "renaming failed; the installs are as they were"
  if [ -d "$root/install-fex.prev" ] && ! swapPrev "$root/install-fex"; then
    swapPrev "$root/install" || true
    die "renaming install-fex failed; the installs are as they were"
  fi
  note "rolled back: $install is the previous Wine$( [ -f "$install/.kk-upgrade-version" ] && echo " ($(cat "$install/.kk-upgrade-version"))" || true); the one it replaced is $root/install.prev ($0 rollback-install again to redo)"
  note "next: the first run in each prefix sets it up for this Wine first (as $0 prefix does; under a time limit)"
}

# --- Staged runs (--stage): the checked stage in its own prefix ---

# A staged run: only commands that run Wine from the stage or report on it, never one that writes an install or the
# settings every run shares; and only while the stage is what passed upgrade's check (its files digest)
stageSetup() {
  case "${1:-}" in
    run|prefix|check) ;;
    mode) [ -z "${2:-}" ] || [ "$2" = status ] ||
      die "--stage: \`mode $2\` would change the setting of every run; CRISPY_MODE=$2 sets it for this one" ;;
    *) die "--stage is for run, prefix, check and mode: \`${1:-}\` would change the live install or the settings every run uses" ;;
  esac
  [ -z "${CRISPY_INSTALL:-}" ] || [ "$CRISPY_INSTALL" = "$install" ] ||
    die "--stage runs $install: unset CRISPY_INSTALL"
  [ -z "${CRISPY_FEX:-}" ] || [ "$CRISPY_FEX" = "$fexInstall" ] || die "--stage runs $fexInstall: unset CRISPY_FEX"
  local problem; problem="$(stageProblem "$install" "$fexInstall" files)"
  [ -z "$problem" ] || die "--stage: $problem. Stage one: $0 upgrade <Wine build tree or install> [<FEX install>]"
  # What this script starts again (the prefix update of a run) runs from the stage too
  export CRISPY_STAGE=1
  # The first line of a staged command, before any other note (Crispy stops a staged launch that doesn't start so:
  # a crispy.sh without --stage would run the live install)
  note "stage: $install with $fexInstall, as upgrade checked"
}

# A path with symbolic links resolved when it exists (else as given), to compare prefixes
physicalPath() { (cd "$1" 2>/dev/null && pwd -P) || echo "$1"; }

# Whether $1 and $2 are the same directory: by device and inode when both exist (APFS is case-insensitive and
# `pwd -P` keeps the case as typed, so ~/library/crispy/PREFIX is the live prefix under another name), else by name,
# ignoring case
sameDir() {
  if [ -e "$1" ] && [ -e "$2" ]; then
    [ "$(stat -L -f '%d:%i' "$1")" = "$(stat -L -f '%d:%i' "$2")" ]
  elif [ -e "$1" ] || [ -e "$2" ]; then
    return 1
  else
    [ "$(physicalPath "$1" | tr '[:upper:]' '[:lower:]')" = "$(physicalPath "$2" | tr '[:upper:]' '[:lower:]')" ]
  fi
}

# Makes a cloned prefix ($1) its own: Wine links the user's Documents, Desktop, Downloads, Music, Pictures and
# Videos to the Mac's folders, so a staged game would write its settings and saves into the live ones. Each such
# link becomes a folder of the clone's own, and the game folders in Documents (settings, saves) are copied into it.
# Drive Z: (the whole disk) stays. A Documents in iCloud with Optimize Mac Storage keeps files online only
# ("dataless"), and copying one waits for its download, indefinitely when iCloud doesn't deliver: each copy gets
# KK_STAGE_COPY_TIMEOUT (60) s, and a folder that doesn't copy in time is left out (the game starts with its defaults).
isolateStagePrefix() {
  local link target name secs="${KK_STAGE_COPY_TIMEOUT:-60}"
  for link in "$1"/drive_c/users/*/*; do
    [ -L "$link" ] || continue
    target="$(readlink "$link")"
    case "$target" in /*) ;; *) continue ;; esac
    rm "$link" && mkdir "$link" || return 1
    for name in "Rockstar Games" "My Games"; do
      [ -d "$target/$name" ] || continue
      runLimited "$secs" "$root/.prefix-stage-copy.log" cp -R "$target/$name" "$link/" && continue
      rm -rf "${link:?}/$name"
      note "stage: copying $target/$name failed or took over $secs s (iCloud files not downloaded? log:" \
        "$root/.prefix-stage-copy.log): the staged prefix starts without it, so those games use their default settings"
    done
  done
}

# Before a staged run uses its prefix: never a live one (however named), and the stage's own
# (prefix-stage) made at its first use as an APFS clone of the live prefix of the mode, taken with
# no Wine running there (its registry is saved when its wineserver exits), with its own user folders
# (isolateStagePrefix). Without a live prefix, the run makes a new one.
prepareStagePrefix() {
  [ "$stage" = 1 ] || return 0
  local live d i
  for d in "$(defaultPrefix 0)" "$(defaultPrefix 0)-noent"; do
    ! sameDir "$prefix" "$d" ||
      die "--stage never runs in a live prefix ($d): unset WINEPREFIX (the stage's is $(defaultPrefix))"
  done
  [ ! -e "$prefix" ] || return 0
  live="$(defaultPrefix 0)"
  [ "$prefix" = "$(defaultPrefix)" ] && [ -d "$live" ] || return 0
  # A wineserver lingers a few seconds after its last program
  for ((i = 0; i < 10; i++)); do prefixRunning "$live" || break; sleep 0.5; done
  ! prefixRunning "$live" ||
    die "Wine is running in the live prefix $live: quit it first, so the stage's prefix starts as a consistent copy of it"
  note "stage: $prefix is an APFS clone of $live, with its own user folders (the live prefix and ~/Documents aren't" \
    "changed by staged runs)"
  if ! cp -c -R "$live" "$prefix.clone.$$" 2>/dev/null; then
    rm -rf "$prefix.clone.$$"
    die "cloning $live to $prefix failed (cp -c needs APFS); make $prefix yourself (never the live prefix itself)"
  fi
  if ! isolateStagePrefix "$prefix.clone.$$"; then
    rm -rf "$prefix.clone.$$"
    die "giving $prefix its own user folders failed; nothing was changed"
  fi
  # Two first staged runs at once both clone: the second uses the first's (mv would put its clone inside it)
  if [ -e "$prefix" ]; then rm -rf "$prefix.clone.$$"; else mv "$prefix.clone.$$" "$prefix"; fi
}

# A new stage starts with a fresh clone of the live prefix: the stage's prefixes the previous stage used (set up for
# its Wine, changed by its games) are set aside as <name>.old-<date>, never deleted. upgrade has already refused while
# a wineserver of the stage runs.
setAsideStagePrefixes() {
  local d stamp; stamp="$(date +%Y%m%d-%H%M%S)"
  for d in "$(defaultPrefix 1)" "$(defaultPrefix 1)-noent"; do
    case "$d" in "$root"/prefix-stage|"$root"/prefix-stage-noent) ;; *) die "stage: $d isn't a stage prefix: not renamed" ;; esac
    [ -e "$d" ] || continue
    ! prefixRunning "$d" || die "Wine is running in $d: quit it first (wineserver -k), then stage again"
    mv "$d" "$d.old-$stamp" || die "renaming $d to $d.old-$stamp failed"
    note "stage: the previous stage's prefix is $d.old-$stamp now (rm -rf it when no longer needed); the next staged" \
      "run clones the live prefix again"
  done
}

# The DLL overrides that keep Wine from offering to download Mono and Gecko while it sets up or updates $prefix:
# mscoree off unless Wine Mono is installed there, mshtml off unless Wine Gecko is (empty when both are)
addonOverrides() {
  local off=
  [ -n "$(ls "$prefix/drive_c/windows/mono/mono-2.0/bin" 2>/dev/null)" ] || off=mscoree
  [ -n "$(ls -d "$prefix"/drive_c/windows/syswow64/gecko/*/wine_gecko "$prefix"/drive_c/windows/system32/gecko/*/wine_gecko 2>/dev/null)" ] ||
    off="${off:+$off,}mshtml"
  echo "${off:+$off=}"
}

cmdPrefix() {
  selectMode
  prepareStagePrefix
  wineEnv
  note "prefix $prefix"
  # No Mono/Gecko download prompts: mscoree and mshtml stay off while the prefix is updated, unless Wine Mono or Wine
  # Gecko is installed in it (Crispy's "Install dependencies"), when they register as usual (mscoree's registration
  # finishes the Mono install: its support package and the CLR's COM classes)
  local addonsOff menuOff; addonsOff="$(addonOverrides)"; menuOff="$(menuOverride)"
  addonsOff="${addonsOff}${addonsOff:+${menuOff:+;}}${menuOff}"
  # Last set up in noent mode: the whole setup again, now with its 32-bit part
  [ "$mode" = noent ] || [ "$(prefixRecord)" != noent ] || rm -f "$prefix/.update-timestamp"
  WINEDLLOVERRIDES="$addonsOff" "$install/bin/wineboot" -u >/dev/null 2>&1 || "$install/bin/wine" wineboot -u >/dev/null 2>&1 || die "wineboot failed"
  # x86 emulators: ntdll loads the one named here (default xtajit64.dll / xtajit.dll, Windows' own)
  wine reg add 'HKLM\Software\Microsoft\Wow64\amd64' /ve /t REG_SZ /d libarm64ecfex.dll /f >/dev/null
  if [ "$mode" = noent ]; then
    note "x86 emulation: FEX for amd64 (libarm64ecfex.dll); none for x86 (noent runs 64-bit programs only)"
  else
    wine reg add 'HKLM\Software\Microsoft\Wow64\x86' /ve /t REG_SZ /d libwow64fex.dll /f >/dev/null
    note "x86 emulation: FEX (amd64: libarm64ecfex.dll, x86: libwow64fex.dll)"
  fi
  # Services of x86 programs start slower under FEX than on a PC: a launcher's service that rewrites its own code
  # needs 25 to 35 s to connect, and services.exe gives up after 30 s by default (as Windows does). 120 s here.
  wine reg add 'HKLM\SYSTEM\CurrentControlSet\Control' /v ServicesPipeTimeout /t REG_DWORD /d 120000 /f >/dev/null
  # Wine's desktop integration off in the prefix too (programs started without this script): no winemenubuilder
  if [ -n "$(menuOverride)" ]; then
    wine reg add 'HKCU\Software\Wine\DllOverrides' /v winemenubuilder.exe /t REG_SZ /d '' /f >/dev/null
  fi
  # The prefix's Windows Desktop is a folder of its own: Wine links it to the Mac's Desktop, where shortcuts that
  # installers put there would land (Crispy adds them to its library instead). Wine only makes the link for a Desktop
  # that doesn't exist, so this lasts. KK_DESKTOP_LINK=1 keeps the link.
  if [ "${KK_DESKTOP_LINK:-0}" != 1 ]; then
    local desktop realPrefix; realPrefix="$(cd "$prefix" && pwd -P)"
    for desktop in "$prefix"/drive_c/users/*/Desktop; do
      [ -L "$desktop" ] || continue
      case "$(cd "$desktop" 2>/dev/null && pwd -P)" in "$realPrefix"/*) continue ;; esac
      rm -f "$desktop" && mkdir "$desktop" &&
        note "$(basename "$(dirname "$desktop")")'s Desktop: a folder in the prefix, not the Mac's Desktop"
    done
  fi
  # the first boot ran the 32-bit setup (syswow64) before FEX was registered; run the setup again with it (not in
  # noent mode, which runs 64-bit programs only)
  if [ "$mode" = noent ]; then
    note "32-bit support: none in noent mode (64-bit programs only); a full mode run sets it up"
  elif [ -z "$(ls "$prefix/drive_c/windows/syswow64" 2>/dev/null)" ]; then
    rm -f "$prefix/.update-timestamp"
    # bootstrap mode, as on the first boot: the 32-bit setup loads Wine's DLLs before syswow64 has them
    WINEBOOTSTRAPMODE=1 WINEDLLOVERRIDES="$addonsOff" "$install/bin/wineboot" -u >/dev/null 2>&1 || die "wineboot (32-bit setup) failed"
    [ -n "$(ls "$prefix/drive_c/windows/syswow64" 2>/dev/null)" ] || die "32-bit setup failed: syswow64 is empty"
    note "32-bit support: syswow64 set up"
  fi
  echo "$prefixKind" > "$prefix/.kk-prefix-mode"
  local exe ngxUnix="$prefix/drive_c/ProgramData/Crispier/ngx"
  for exe in $games; do
    wine reg add "HKCU\\Software\\Wine\\AppDefaults\\$exe\\DllOverrides" /v amd_fidelityfx_vk /t REG_SZ /d builtin /f >/dev/null
  done
  note "FSR 3.1 through MetalFX (crispier-ffx) for $games"
  if [ -f "$kkNgx" ]; then
    mkdir -p "$ngxUnix"
    ngxTrustCa
    ngxPlace "$kkNgx" "$ngxUnix/nvngx.dll"
    ngxSigned "$ngxUnix/nvngx.dll" ||
      note "warning: crispier-ngx placed unsigned (no signing keys in $ngxSigning or no osslsigncode): Streamline games won't offer DLSS"
    wine reg add 'HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore' /v FullPath /t REG_SZ /d "$ngxWinDir" /f >/dev/null
    wine reg add 'HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore' /v EnableSignatureOverride /t REG_DWORD /d 1 /f >/dev/null
    wine reg add 'HKLM\SOFTWARE\NVIDIA Corporation\Global' /v '{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}' /t REG_DWORD /d 1 /f >/dev/null
    wine reg add 'HKLM\SYSTEM\ControlSet001\Services\nvlddmkm' /v '{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}' /t REG_DWORD /d 1 /f >/dev/null
    for exe in $games; do
      wine reg add "HKCU\\Software\\Wine\\AppDefaults\\$exe\\DllOverrides" /v nvngx /t REG_SZ /d native /f >/dev/null
    done
    note "DLSS through MetalFX: crispier-ngx (ARM64EC) in $ngxWinDir"
  fi
}

# --- The prefix update a run does first ---

# Whether the prefix needs setting up or updating for this Wine before a program runs in it: no registry yet, or its
# .update-timestamp (what wineboot compares) isn't the install's wine.inf mtime and isn't "disable"
prefixOutdated() {
  local inf="$install/share/wine/wine.inf" stamp
  [ -f "$prefix/system.reg" ] || return 0
  [ "$prefixKind" != full ] || [ "$(prefixRecord)" != noent ] || return 0
  [ -f "$inf" ] || return 1
  stamp="$(head -c 64 "$prefix/.update-timestamp" 2>/dev/null)" || return 0
  case "$stamp" in disable*) return 1 ;; esac
  [ "${stamp%%[!0-9]*}" != "$(stat -f %m "$inf")" ]
}

# The Wine processes running in the prefix, as "pid command" (from their environment's WINEPREFIX), comma-separated
prefixProcesses() {
  local pid list="" cmd
  for pid in $(ps -axww -E -o pid=,command= 2>/dev/null | sed 's/$/ /' | grep -F "WINEPREFIX=$prefix " | awk '{ print $1 }'); do
    [ "$pid" != $$ ] || continue
    # Windows programs show as C:\...; Wine's own (loader, wineserver) by their file name
    cmd="$(ps -o command= -p "$pid" 2>/dev/null)" || continue
    case "$cmd" in /*) cmd="$(basename "${cmd%% *}")" ;; esac
    list+="${list:+, }$pid ${cmd:0:80}"
  done
  echo "$list"
}

# A program run in a prefix Wine still has to set up or update for this install (a new prefix, the first run after
# upgrade --swap or rollback-install, a staged prefix's first run) makes Wine update it first, the way wineboot does
# when nothing overrides it: mscoree's registration starts Wine Mono's installer (control.exe appwiz.cpl
# install_mono), which minutes of msiexec later installs Mono, or, with no Mono package for this Wine on disk, shows
# its download dialog and waits for a click. The program then waits 5 minutes for the update (ntdll's boot event),
# and the update stays stuck with .update-timestamp already written, so no later run redoes it (its Wow64Install, the
# 32-bit part, never runs). So `run` does the update first as `prefix` does (no Mono, no Gecko), under a time limit
# (KK_PREFIX_UPDATE_TIMEOUT, 600 s): one that doesn't finish is stopped, reported, and redone by the next run.
ensurePrefixCurrent() {
  prefixOutdated || return 0
  # A session running there was updated when it started (and a second one can't be started beside it)
  ! prefixRunning || return 0
  local secs="${KK_PREFIX_UPDATE_TIMEOUT:-600}" log="$root/.prefix-update.log" st=0 start=$SECONDS stuck
  self="$(cd "$(dirname "$0")" && pwd -P)/$(basename "$0")"
  note "prefix: $prefix isn't set up for this Wine yet: doing it first ($0 prefix, at most $secs s; log $log)"
  # (the shell's "Terminated" notice for a timed-out update is the log's business)
  runLimited "$secs" "$log" bash "$self" prefix 2>/dev/null || st=$?
  if [ "$st" = 124 ]; then
    stuck="$(prefixProcesses)"
    WINEPREFIX="$prefix" "$install/bin/wineserver" -k > /dev/null 2>&1 || true
    rm -f "$prefix/.update-timestamp"
    die "setting up $prefix for this Wine didn't finish in $secs s${stuck:+ (still running: $stuck)}. Its Wine" \
      "processes were stopped; the next run (or $0 prefix) does it again. Log: $log"
  elif [ "$st" != 0 ]; then
    die "setting up $prefix for this Wine failed (exit $st): $(grep -v '^==>' "$log" | tail -3) (log: $log)"
  fi
  # The update's Wine session (its services above all) was started without this run's environment and stays for a
  # while; the program must not join it (GTA V, started through its launcher's service, crashed there)
  WINEPREFIX="$prefix" "$install/bin/wineserver" -k > /dev/null 2>&1 || true
  WINEPREFIX="$prefix" runLimited 30 /dev/null "$install/bin/wineserver" -w || true
  note "prefix: set up for this Wine in $((SECONDS - start)) s"
}

# macOS Game Mode through Xcode's gamepolicyctl (no admin rights needed)
gamePolicy() {
  local tool
  tool="$(xcrun -f gamepolicyctl 2>/dev/null)" || { echo "Game Mode needs Xcode's gamepolicyctl" >&2; return 1; }
  "$tool" game-mode "$@" | sed 's/\x1b\[[0-9;]*m//g'
}

# The policy macOS has now: auto, on or off
currentGamePolicy() {
  local status
  status="$(gamePolicy status 2>/dev/null)" || return 1
  case "$status" in
    *"forced always on"*) echo on ;;
    *"forced always off"*) echo off ;;
    *) echo auto ;;
  esac
}

configValue() { [ -f "$config" ] && sed -n "s/^$1=//p" "$config" | tail -1; }

setConfigValue() {
  touch "$config"
  if grep -q "^$1=" "$config"; then sed -i '' "s/^$1=.*/$1=$2/" "$config"; else echo "$1=$2" >> "$config"; fi
}

# A run that changed Game Mode and died without restoring it (killed, crashed) left its record: restore it now.
# Nothing to do while that run is still alive.
recoverGameMode() {
  [ -f "$gameModeRestore" ] || return 0
  local policy pids pid
  read -r policy pids < "$gameModeRestore" || true
  for pid in ${pids:-}; do kill -0 "$pid" 2>/dev/null && return 0; done
  case "${policy:-}" in
    auto|on|off) gamePolicy set "$policy" >/dev/null && note "Game Mode restored to $policy (left changed by an earlier run)" ;;
  esac
  rm -f "$gameModeRestore"
}

cmdGameMode() {
  case "${1:-}" in
    recover) recoverGameMode ;;
    on|off|system)
      setConfigValue gamemode "$1"
      note "Game Mode while a program runs: $1 (applied at the next run)" ;;
    status)
      echo "preference: $(configValue gamemode || true)" | sed 's/: $/: system/'
      gamePolicy status ;;
    *) die "usage: $0 gamemode on|off|system|status|recover" ;;
  esac
}

# A run that wanted Game Mode changed ends: the policy found before is restored only once no other run that wants it
# changed is still going (several programs can run at once)
releaseGameMode() {
  [ -f "$gameModeRestore" ] || return 0
  local policy pids pid left=
  read -r policy pids < "$gameModeRestore" || true
  for pid in ${pids:-}; do
    [ "$pid" != "$$" ] && kill -0 "$pid" 2>/dev/null && left="$left $pid"
  done
  if [ -n "$left" ]; then
    echo "$policy$left" > "$gameModeRestore"
  else
    case "${policy:-}" in auto|on|off) gamePolicy set "$policy" >/dev/null ;; esac
    rm -f "$gameModeRestore"
  fi
}

# D3D12 and DXVK mode load their DLLs natively for the game's executables only: the program and the .exe files beside
# it (a launcher stub's game: RDR2's Launcher.exe starts RDR2.exe) and in an Unreal stub's */Binaries/Win64, through
# the prefix's HKCU\Software\Wine\AppDefaults\<exe>\DllOverrides. WINEDLLOVERRIDES would reach every process the
# game starts too: a launcher's WebView2 browser (native ARM64) can't load DXVK's ARM64EC DLLs and spins. What was set
# is recorded in the prefix (.kk-appdefaults: name, DLLs, folder), so a run of those executables in another mode
# (Plain, Vulkan) doesn't inherit it:
# - the program itself: its recorded overrides are removed. Wine keys AppDefaults by file name only, so when they were
#   recorded for an executable of that name in another folder, they are removed for this run only and put back when
#   it ends (or, for a run that was killed, by the next run in the prefix: appOverridesRestore)
# - the .exe files beside it and in */Binaries/Win64: their overrides recorded in this folder are removed, except in
#   a launcher run (KK_LAUNCHER=1), whose games keep theirs (GTA V's PlayGTAV.exe and GTA5_Enhanced.exe share a folder)
# The limit: what holds is what the registry has for that name while a process starts, so same-name executables of
# two folders running at the same time in different modes, or one started by another program (not `run`) while the
# other's overrides are set, get the other's.
appOverrides() {
  local program="$1" want="$2" record="$prefix/.kk-appdefaults" pending="$prefix/.kk-appdefaults-restore"
  local exes=() exe dll reg changed= recordChanged= line old oldDir dir= own ownKey key restore=()
  own="$(basename "${program//\\//}")"
  ownKey="$(printf %s "$own" | tr '[:upper:]' '[:lower:]')"
  if [ -f "$program" ]; then
    dir="$(cd "$(dirname "$program")" && pwd)"
    if [ -z "$want" ] && [ "${KK_LAUNCHER:-0}" = 1 ]; then
      exes=("$own")
    else
      while IFS= read -r exe; do exes+=("$(basename "$exe")"); done < <(
        { echo "$program"; find "$dir" -maxdepth 1 -iname '*.exe' -type f; find "$dir" -mindepth 3 -maxdepth 3 -ipath '*/Binaries/Win64/*.exe' -type f; } 2>/dev/null |
          awk '{ k = tolower($0); sub(/.*\//, "", k); if (!seen[k]++) print }')
    fi
  else
    exes=("$own")
  fi
  reg="$(mktemp -t kk-appdefaults)"
  printf 'REGEDIT4\n' > "$reg"
  local newRecord; newRecord="$(mktemp -t kk-appdefaults-record)"
  [ -f "$record" ] && cp "$record" "$newRecord"
  for exe in "${exes[@]}"; do
    key="$(printf %s "$exe" | tr '[:upper:]' '[:lower:]')"
    line="$(awk -v k="$key" -F'\t' '$1 == k' "$newRecord" 2>/dev/null | tail -1)"
    old="$(printf %s "$line" | cut -sf2)"
    oldDir="$(printf %s "$line" | cut -sf3)"
    if [ -z "$want" ] && [ -n "$old" ] && [ -n "$dir" ] && [ -n "$oldDir" ] && [ "$oldDir" != "$dir" ]; then
      # Another folder's executable of this name: the program itself only, and only for this run
      [ "$key" = "$ownKey" ] || continue
      restore+=("$exe")
      changed=1
      printf '\n[HKEY_CURRENT_USER\\Software\\Wine\\AppDefaults\\%s\\DllOverrides]\n' "$exe" >> "$reg"
      for dll in $old; do printf '"%s"=-\n' "$dll" >> "$reg"; done
      continue
    fi
    if [ "$old" = "$want" ]; then
      # Unless a running program of this name has them off for its run (see above), they are set: the record only
      # learns the folder they are for now
      if [ -z "$want" ] || ! awk -v k="$key" -F'\t' 'tolower($2) == k { f = 1 } END { exit !f }' "$pending" 2>/dev/null; then
        if [ -n "$want" ] && [ "$oldDir" != "$dir" ]; then
          awk -v k="$key" -F'\t' '$1 != k' "$newRecord" > "$newRecord.t" 2>/dev/null; mv "$newRecord.t" "$newRecord"
          printf '%s\t%s\t%s\n' "$key" "$want" "$dir" >> "$newRecord"
          recordChanged=1
        fi
        continue
      fi
    fi
    changed=1
    printf '\n[HKEY_CURRENT_USER\\Software\\Wine\\AppDefaults\\%s\\DllOverrides]\n' "$exe" >> "$reg"
    for dll in $want; do printf '"%s"="native"\n' "$dll" >> "$reg"; done
    for dll in $old; do case " $want " in *" $dll "*) ;; *) printf '"%s"=-\n' "$dll" >> "$reg" ;; esac; done
    awk -v k="$key" -F'\t' '$1 != k' "$newRecord" > "$newRecord.t" 2>/dev/null; mv "$newRecord.t" "$newRecord"
    [ -z "$want" ] || printf '%s\t%s\t%s\n' "$key" "$want" "$dir" >> "$newRecord"
  done
  if [ -n "$changed" ]; then
    if wine reg import "$reg" >/dev/null 2>&1; then
      mv -f "$newRecord" "$record"
      [ -n "$want" ] && note "native $want for ${exes[*]} (this game's executables only)"
      if [ ${#restore[@]} -gt 0 ]; then
        for exe in "${restore[@]}"; do printf '%s\t%s\n' "$$" "$exe" >> "$pending"; done
        note "the D3D overrides recorded for ${restore[*]} in another folder are off for this run"
      fi
    else
      echo "warning: couldn't set the per-game DLL overrides (${want:-none}) for ${exes[*]}" >&2
    fi
  elif [ -n "$recordChanged" ]; then
    mv -f "$newRecord" "$record"
  fi
  rm -f "$reg" "$newRecord"
}

# Puts back the recorded overrides appOverrides took off for one run (another folder's executable of that name): the
# run $1's (this run, when it ends), and those of runs that no longer exist (killed before they could). A name that
# another running run still has off stays off: that run puts it back.
appOverridesRestore() {
  local pending="$prefix/.kk-appdefaults-restore" record="$prefix/.kk-appdefaults" pid exe key want dll reg keep
  local live="" names=()
  [ -s "$pending" ] || return 0
  while IFS=$'\t' read -r pid exe; do
    [ -n "$exe" ] && [ "$pid" != "${1:-}" ] && kill -0 "$pid" 2>/dev/null &&
      live="$live $(printf %s "$exe" | tr '[:upper:]' '[:lower:]') "
  done < "$pending"
  reg="$(mktemp -t kk-appdefaults)"
  keep="$(mktemp -t kk-appdefaults-keep)"
  printf 'REGEDIT4\n' > "$reg"
  while IFS=$'\t' read -r pid exe; do
    [ -n "$exe" ] || continue
    if [ "$pid" != "${1:-}" ] && kill -0 "$pid" 2>/dev/null; then printf '%s\t%s\n' "$pid" "$exe" >> "$keep"; continue; fi
    key="$(printf %s "$exe" | tr '[:upper:]' '[:lower:]')"
    case "$live" in *" $key "*) continue ;; esac
    want="$(awk -v k="$key" -F'\t' '$1 == k { print $2 }' "$record" 2>/dev/null | tail -1 || true)"
    [ -n "$want" ] || continue
    names+=("$exe")
    printf '\n[HKEY_CURRENT_USER\\Software\\Wine\\AppDefaults\\%s\\DllOverrides]\n' "$exe" >> "$reg"
    for dll in $want; do printf '"%s"="native"\n' "$dll" >> "$reg"; done
  done < "$pending"
  if [ ${#names[@]} -eq 0 ] || wine reg import "$reg" >/dev/null 2>&1; then
    if [ -s "$keep" ]; then mv -f "$keep" "$pending"; else rm -f "$pending"; fi
  else
    echo "warning: couldn't put back the D3D overrides recorded for ${names[*]}" >&2
  fi
  rm -f "$reg" "$keep"
}

# The wineserver binary of the Wine session running in $prefix (its folder resolved), empty when none runs
sessionServer() {
  prefixRunning || return 0
  local pid exe
  for pid in $(lsof -t "$(serverDir)/lock" 2>/dev/null); do
    exe="$(ps -o comm= -p "$pid" 2>/dev/null)" || continue
    [ "$(basename "$exe")" = wineserver ] || continue
    echo "$(cd "$(dirname "$exe")" 2>/dev/null && pwd -P)/wineserver"
    return 0
  done
}

# D3D12 mode's environment for the game $1 (also what a launcher's games get, see KK_LAUNCHER): vkd3d-proton's cache,
# Crispier's identity and the driver switches D3D12 games need, DXGI's NVIDIA GPU, crispier-ffx for FSR 3.1. The DLLs
# themselves come from the game's per-executable overrides (appOverrides). Uses cmdRun's $fsr.
d3d12GameEnv() {
  # Caches and logs stay out of the game's folder: vkd3d-proton's pipeline cache under the prefix, one folder per
  # driver (named after the driver's folder, so a driver tried with KK_DRIVER keeps its own cache and leaves
  # the installed driver's alone), DXVK's log to stderr only
  if [ -z "${VKD3D_SHADER_CACHE_PATH:-}" ]; then
    local cacheName cacheRoot="$prefix/drive_c/ProgramData/Crispier/vkd3d"
    cacheName="$(basename "$kkDriver")"
    if [ ! -d "$cacheRoot/$cacheName" ]; then
      mkdir -p "$cacheRoot/$cacheName"
    fi
    export VKD3D_SHADER_CACHE_PATH="C:\\ProgramData\\Crispier\\vkd3d\\$cacheName"
  fi
  export DXVK_LOG_PATH="${DXVK_LOG_PATH:-none}"
  export KK_VENDOR_ID="${KK_VENDOR_ID:-apple}" KK_DRIVER_ID="${KK_DRIVER_ID:-kosmickrisp}"
  # Driver settings measured on D3D12 games (Forza Horizon 6, Red Dead Redemption 2): resource heaps within Metal's
  # budget, device-scope barriers at encoder ends, constant buffer reads without bounds checks (out-of-range CBV
  # reads no longer return 0; KK_NO_UBO_ROBUST=0 restores them). DXVK_HDR=1 offers the game's HDR option, shown as
  # EDR by Crispier's WSI. Each can be overridden for one run.
  export KK_HEAP_BUDGET="${KK_HEAP_BUDGET:-1}" KK_DEVICE_BARRIERS="${KK_DEVICE_BARRIERS:-1}"
  export KK_NO_UBO_ROBUST="${KK_NO_UBO_ROBUST:-1}" DXVK_HDR="${DXVK_HDR:-1}"
  # Wine registers the GPU (registry, WMI) as Vulkan presents it, so it agrees with what vkd3d-proton sees. Wine
  # reads it when the session's display devices are set up, so it applies to a session this run starts, not to one
  # another program already has running.
  export WINE_GPU_FROM_VULKAN="${WINE_GPU_FROM_VULKAN:-1}"
  # KK_D3D12_EXPERIMENTAL replaces the list (bisecting; empty for none)
  export MESA_KK_EXPERIMENTAL="${MESA_KK_EXPERIMENTAL:+$MESA_KK_EXPERIMENTAL,}${KK_D3D12_EXPERIMENTAL-$d3d12Experimental}"
  # DXGI reports an NVIDIA GPU (DXVK's dxgi; Vulkan keeps Crispier's identity), as Vulkan mode reports one to the
  # game: games pick render paths by GPU vendor, and Red Dead Redemption 2's D3D12 path for an unknown vendor (Apple)
  # draws green light on its rivers that its NVIDIA path doesn't. It also offers DLSS (crispier-ngx through vkd3d-proton's
  # interop). KK_D3D12_DLSS=0 reports Apple.
  if [ "${KK_D3D12_DLSS:-1}" = 1 ]; then
    export DXVK_CONFIG="dxgi.customVendorId=10de;dxgi.customDeviceId=2786;dxgi.customDeviceDesc=\"NVIDIA GeForce RTX 4070\"${DXVK_CONFIG:+;$DXVK_CONFIG}"
    note "D3D12 DLSS: DXGI reports an NVIDIA GeForce RTX 4070 (MetalFX through crispier-ngx)"
    # A D3D12 game with Streamline (Forza Horizon 6) finds that GPU through NVAPI too, or Streamline turns DLSS off:
    # the NVAPI stub presents it (NVAPI_STUB_GPU=0 turns it off). Games without Streamline (Red Dead Redemption 2)
    # keep the stub's plain answers.
    if streamlineGame "$1"; then
      ngxEnsureSigned
      nvapiEnsure
      export NVAPI_STUB_GPU="${NVAPI_STUB_GPU:-1}"
      note "Streamline: NVAPI presents the NVIDIA GPU (NVAPI_STUB_GPU=$NVAPI_STUB_GPU)"
    fi
  fi
  # FSR 3.1 in D3D12 games: crispier-ffx's builtin instead of the game's amd_fidelityfx_dx12.dll (upscaling and frame
  # generation through MetalFX). `fsr amd` keeps the game's own.
  if [ -f "$windowsDir/amd_fidelityfx_dx12.dll" ]; then
    if [ "$fsr" = 1 ] || [ "$fsr" = amd ]; then
      export WINEDLLOVERRIDES="amd_fidelityfx_dx12=n;${WINEDLLOVERRIDES}"
    else
      export WINEDLLOVERRIDES="amd_fidelityfx_dx12=b;${WINEDLLOVERRIDES}"
      note "D3D12 FSR 3.1 through MetalFX (crispier-ffx)"
    fi
  fi
}

# Overlays (Epic Online Services, Rockstar's, Steam's) hook DXGI's and D3D's COM methods by patching their first bytes
# with x64 jumps. DXVK and vkd3d-proton are ARM64EC, so the hook ran as ARM64 code: GTA V Enhanced died at once with
# EXCEPTION_ILLEGAL_INSTRUCTION at the entry of DXVK's DxgiFactory::CreateSwapChain. Our ntdll gives the methods of
# the graphics modules x64-patchable entry points; "native" extends that from Wine's builtins to these native DLLs.
# WINE_ARM64EC_PATCHABLE set by hand wins ("0" turns it off).
patchableEnv() {
  export WINE_ARM64EC_PATCHABLE="${WINE_ARM64EC_PATCHABLE:-default,native}"
}

# The games of this prefix set up for D3D12 (their executables' per-game overrides name d3d12), one per line, but
# the program $1 (a launcher run: its own overrides go, see appOverrides, and the HUD stays out of it)
launcherGames() {
  [ -f "$prefix/.kk-appdefaults" ] || return 0
  local self="${1:-}"; self="$(basename "${self//\\//}" | tr '[:upper:]' '[:lower:]')"
  awk -F'\t' -v self="$self" '$2 ~ /(^| )d3d12( |$)/ && $1 != self { print $1 }' "$prefix/.kk-appdefaults"
}

# FEX's code buffer mapped twice (FEX_JITDUALMAPPING, off in FEX by default): one view runs, another is written, so new
# code doesn't flip pages between writable and executable, two faults and two mprotects each time. Every mode needs it:
# a game whose protection keeps rewriting code stops for 50 ms about once a second without it (Forza Horizon 6: 57
# stutters in its one-minute benchmark, 0 with it), and in noent mode the Rockstar launcher's 28 s launch validation
# takes 16.5 s with it and 23 s to a timeout without. The running view is a mapped file, which macOS with SIP on may
# refuse, killing the program: so unless SIP is off (full mode) a small x86_64 program tries it first, once per loader,
# FEX and boot (the result is with the exec checks). A FEX_JITDUALMAPPING set for the run wins.
jitDualMapping() {
  [ -z "${FEX_JITDUALMAPPING:-}" ] || return 0
  if [ "$mode" = full ]; then export FEX_JITDUALMAPPING=1; return 0; fi
  local try="$root/tests/hello-x86_64.exe" hash boot status=""
  boot="$(bootId)"
  hash="$(cat "$runLoader" "$install/lib/wine/aarch64-windows/libarm64ecfex.dll" "$install/lib/wine/aarch64-unix/ntdll.so" \
    2>/dev/null | shasum | cut -c1-40)"
  [ -n "$boot" ] && [ -f "$execChecks" ] &&
    status="$(awk -v h="$hash" -v b="$boot" '$1 == "jitdual" && $2 == h && $3 == b { s = $4 } END { print s }' "$execChecks")"
  if [ -z "$status" ]; then
    # Not beside a running session (this one would have to end it), nor without the program to try
    if prefixRunning || [ ! -f "$try" ] || [ -z "$boot" ]; then return 0; fi
    status=1
    if runLimited 60 "$root/.kk-jitdual.log" env WINEPREFIX="$prefix" WINEDEBUG=-all FEX_JITDUALMAPPING=1 "$runLoader" "$try" &&
      grep -aq "hello from 64-bit" "$root/.kk-jitdual.log"; then status=0; fi
    WINEPREFIX="$prefix" "$install/bin/wineserver" -k > /dev/null 2>&1 || true
    WINEPREFIX="$prefix" runLimited 30 /dev/null "$install/bin/wineserver" -w || true
    { { grep -v "^jitdual " "$execChecks" 2>/dev/null || true; echo "jitdual $hash $boot $status"; } > "$execChecks.new" &&
      mv -f "$execChecks.new" "$execChecks"; } 2>/dev/null || rm -f "$execChecks.new"
    [ "$status" = 0 ] || note "emulator: this macOS refuses a code buffer mapped twice; using one mapping (slower to translate new code)"
  fi
  if [ "$status" = 0 ]; then export FEX_JITDUALMAPPING=1; fi
}

cmdRun() {
  [ $# -ge 1 ] || die "usage: $0 run <program> [args...]"
  selectMode
  # The first line of every run: the mode (and why), the loader its Wine processes run from, and the driver
  # (KK_DRIVER overrides the installed one)
  local driverSha loaderSha
  driverSha="$(shasum "$kkDriver/libvulkan_crispier.dylib" 2>/dev/null | cut -c1-12 || true)"
  loaderSha="$(shasum "$runLoader" 2>/dev/null | cut -c1-12 || true)"
  note "mode: $mode ($modeWhy); loader: $runLoader sha1:${loaderSha:-missing}; driver: $kkDriver sha1:${driverSha:-missing}"
  [ "$stage" = 0 ] || note "stage: $(head -1 "$install/.kk-upgrade-version" 2>/dev/null || echo "$install"), FEX" \
    "$(sed -n 's/^fex: \([^,]*\),.*/\1/p' "$install/.kk-upgrade-version" 2>/dev/null | head -1 || true) ($fexInstall); prefix $prefix"
  prepareStagePrefix
  refuse32Bit "$1"
  ensurePrefixCurrent
  jitDualMapping
  recoverGameMode
  local want="${KK_GAME_MODE:-$(configValue gamemode || true)}" original
  case "$want" in 1) want=on ;; 0) want=off ;; on|off) ;; *) want=system ;; esac
  if [ "$want" != system ]; then
    if [ -f "$gameModeRestore" ]; then
      # Another run changed it and restores what it found once the last run that wants it changed ends: this one
      # joins the record, so an earlier run ending first leaves it alone
      echo "$(cat "$gameModeRestore") $$" > "$gameModeRestore"
      trap releaseGameMode EXIT
      trap 'exit 143' TERM INT HUP
      gamePolicy set "$want" >/dev/null && note "Game Mode $want while it runs"
    elif original="$(currentGamePolicy)" && [ "$original" != "$want" ]; then
      # Recorded before changing it, so a run killed outright is undone later (recoverGameMode)
      echo "$original $$" > "$gameModeRestore"
      if gamePolicy set "$want" >/dev/null; then
        trap releaseGameMode EXIT
        trap 'exit 143' TERM INT HUP
        note "Game Mode $want while it runs (was $original)"
      else
        rm -f "$gameModeRestore"
      fi
    fi
  fi
  local fsr="${KK_AMD_FSR:-$(configValue fsr || true)}" appDlls=""
  if [ "$fsr" = 1 ] || [ "$fsr" = amd ]; then
    # The environment's overrides beat the prefix's per-game "builtin" (crispier-ffx), so the game's own copy loads
    export WINEDLLOVERRIDES="amd_fidelityfx_vk=n${WINEDLLOVERRIDES:+;$WINEDLLOVERRIDES}"
    export KK_QUEUE_COUNT="${KK_QUEUE_COUNT:-4}" KK_COMPUTE_QUEUES="${KK_COMPUTE_QUEUES:-4,2}"
    note "FSR 3.1: the game's own AMD FidelityFX instead of MetalFX"
  elif [ -f "$windowsDir/amd_fidelityfx_vk.dll" ]; then
    # crispier-ffx for every Vulkan FSR 3.1 game, not only those the prefix lists ($games): Wine would load a game's own
    # AMD DLL first (native, not Microsoft's), which runs AMD's compute FSR without the queues it wants
    export WINEDLLOVERRIDES="amd_fidelityfx_vk=b${WINEDLLOVERRIDES:+;$WINEDLLOVERRIDES}"
  fi
  # Vulkan games with Streamline (DLSS, DLSS-G, Reflex): the NVAPI stub presents the NVIDIA GPU Streamline asks it
  # about (without it Streamline turns DLSS-G down, and DOOM: The Dark Ages crashes when DLSS is turned on), and crispier-ngx
  # offers frame generation (DLSS-G through MetalFX). NVAPI_STUB_GPU=0 or KK_NGX_FG=0 turns either off. The game must
  # leave Streamline the queues DLSS-G asks for (a graphics and two compute queues of its own), or it turns every
  # Streamline feature off, DLSS included ("Could not satisfy Vulkan queue requirements"): as many as for AMD's FSR.
  if ! d3d12Wanted "$1" && streamlineGame "$1"; then
    ngxEnsureSigned
    nvapiEnsure
    export NVAPI_STUB_GPU="${NVAPI_STUB_GPU:-1}" KK_NGX_FG="${KK_NGX_FG:-1}"
    export KK_QUEUE_COUNT="${KK_QUEUE_COUNT:-4}" KK_COMPUTE_QUEUES="${KK_COMPUTE_QUEUES:-4,2}"
    # DOOM: The Dark Ages turns all of Streamline off, DLSS included, when the device lacks any extension a plugin it
    # loads asks for, and offers DLSS Frame Generation only with DLSS-G's plugin loaded. With frame generation on
    # (KK_NGX_FG=1) the device offers them: DLSS-G's VK_KHR_external_memory_win32 and VK_KHR_external_semaphore_win32
    # through Wine's fd mapping (WINE_VK_EXTERNAL_WIN32=1, winemac.drv), and Reflex's VK_NV_low_latency plus the
    # VK_KHR_external_memory_fd that mapping asks for, advertised by Crispier (KK_REPORT_EXTENSIONS; an application
    # enabling one gets it left out, Reflex's calls are NVAPI no-ops). KK_SL_ALL_PLUGINS=0 (or KK_NGX_FG=0) loads DLSS
    # alone instead, without the DLSS-G and Reflex plugins.
    if [ "$KK_NGX_FG" = 1 ] && [ "${KK_SL_ALL_PLUGINS:-1}" = 1 ]; then
      export WINE_VK_EXTERNAL_WIN32="${WINE_VK_EXTERNAL_WIN32:-1}"
      [ -n "${KK_REPORT_EXTENSIONS+set}" ] ||
        export KK_REPORT_EXTENSIONS="VK_NV_mesh_shader,VK_NV_low_latency,VK_KHR_external_memory_fd"
    elif [ "$(basename "${1//\\//}")" = DOOMTheDarkAges.exe ]; then
      set -- "$@" +r_streamlineLoadDLSS_FG 0 +r_streamlineLoadReflex 0
      note "DLSS without DLSS-G and Reflex (KK_SL_ALL_PLUGINS=0 or KK_NGX_FG=0)"
    fi
    note "Streamline: DLSS and DLSS-G through MetalFX (NVAPI_STUB_GPU=$NVAPI_STUB_GPU KK_NGX_FG=$KK_NGX_FG)"
  fi
  # Games set up for frame generation (DLSS-G through crispier-ngx; FSR FG through crispier-ffx runs in the same games) get the
  # display-clocked presenter while frames are generated, so generated and real frames get even display slots; with
  # frame generation off in the game, presents take the plain path (auto). KK_FG_PRESENTER=1 keeps it on all the time,
  # 0 turns it off. Other games keep the plain present path.
  if [ "${KK_NGX_FG:-0}" = 1 ]; then
    export KK_FG_PRESENTER="${KK_FG_PRESENTER:-auto}"
    note "frame generation pacing: display-clocked presenter while frames are generated (KK_FG_PRESENTER=$KK_FG_PRESENTER)"
  fi
  if d3d12Wanted "$1"; then
    local dll system32="$prefix/drive_c/windows/system32"
    for dll in d3d12.dll d3d12core.dll; do
      [ -f "$kkVkd3d/$dll" ] || die "vkd3d-proton isn't built: $kkVkd3d/$dll (./build.sh vkd3d)"
      cmp -s "$kkVkd3d/$dll" "$system32/$dll" || place "$kkVkd3d/$dll" "$system32/$dll"
    done
    # Only this game loads them (the overrides below); others keep Wine's builtins
    for dll in dxgi.dll d3d11.dll d3d10core.dll; do
      [ -f "$kkDxvk/$dll" ] || die "DXVK isn't built: $kkDxvk/$dll (./build.sh dxvk)"
      cmp -s "$kkDxvk/$dll" "$system32/$dll" || place "$kkDxvk/$dll" "$system32/$dll"
    done
    appDlls="d3d12 d3d12core dxgi d3d11 d3d10core"
    note "D3D12 through vkd3d-proton on Crispier"
    d3d12GameEnv "$1"
  elif [ "${KK_DXVK_MODE:-0}" = 1 ]; then
    # DXVK mode (Crispy's Auto picks it for D3D11/D3D10/D3D9 games): DXVK's dxgi, d3d11 and d3d10core (and d3d9 when
    # it's built) on Crispier instead of Wine's wined3d, with the identity D3D12 mode uses: Crispier's own for
    # Vulkan (DXVK's NVIDIA paths aren't for Metal) and an NVIDIA GPU through DXGI unless KK_D3D12_DLSS=0
    local dll overrides=dxgi,d3d11,d3d10core system32="$prefix/drive_c/windows/system32"
    for dll in dxgi.dll d3d11.dll d3d10core.dll d3d9.dll; do
      if [ ! -f "$kkDxvk/$dll" ]; then
        [ "$dll" = d3d9.dll ] && { note "DXVK has no d3d9 build here: D3D9 stays on Wine's d3d9"; continue; }
        die "DXVK isn't built: $kkDxvk/$dll (./build.sh dxvk)"
      fi
      cmp -s "$kkDxvk/$dll" "$system32/$dll" || place "$kkDxvk/$dll" "$system32/$dll"
      [ "$dll" = d3d9.dll ] && overrides="$overrides,d3d9"
    done
    appDlls="${overrides//,/ }"
    export DXVK_LOG_PATH="${DXVK_LOG_PATH:-none}" DXVK_HDR="${DXVK_HDR:-1}"
    export KK_VENDOR_ID="${KK_VENDOR_ID:-apple}" KK_DRIVER_ID="${KK_DRIVER_ID:-kosmickrisp}"
    export WINE_GPU_FROM_VULKAN="${WINE_GPU_FROM_VULKAN:-1}"
    note "D3D11/D3D10 through DXVK on Crispier"
    if [ "${KK_D3D12_DLSS:-1}" = 1 ]; then
      export DXVK_CONFIG="dxgi.customVendorId=10de;dxgi.customDeviceId=2786;dxgi.customDeviceDesc=\"NVIDIA GeForce RTX 4070\"${DXVK_CONFIG:+;$DXVK_CONFIG}"
      note "DXGI reports an NVIDIA GeForce RTX 4070 (DLSS through crispier-ngx)"
    fi
  elif [ "${KK_LAUNCHER:-0}" = 1 ] && [ -n "$(launcherGames "$1")" ]; then
    # A launcher (Crispy's Plain mode sets KK_LAUNCHER=1: Epic, Rockstar, Steam) starts the game itself, so the game
    # runs with this run's environment: its DLLs come from the prefix's per-game overrides (appOverrides, recorded
    # when it ran in D3D12 mode), D3D12 mode's environment only from here. Without it GTA V Enhanced, started by
    # Epic -> PlayGTAV -> Rockstar Games Launcher, found no DXGI adapter (Crispier under the NVIDIA identity) and
    # crashed. The launcher's own DLLs stay Wine's.
    d3d12GameEnv "$1"
    patchableEnv
    ngxEnsureSigned
    nvapiEnsure
    export NVAPI_STUB_GPU="${NVAPI_STUB_GPU:-1}"
    # Metal's HUD hangs the launcher's web view: in Chromium's GPU process (SocialClubHelper.exe) libMTLHud faults on
    # the main thread while wined3d's CS thread waits there for a Vulkan surface's layer, and the Rockstar Games
    # Launcher never shows its window. So the HUD, when it's wanted, goes to the games only: KK_HUD_EXE (winemac.drv)
    # names them, the prefix's D3D12 games unless it is set. KK_LAUNCHER_HUD=1 keeps the HUD everywhere.
    if [ "${KK_LAUNCHER_HUD:-0}" != 1 ]; then
      if [ "${MTL_HUD_ENABLED:-$(configValue hud || true)}" = 1 ] && [ -z "${KK_HUD_EXE:-}" ]; then
        KK_HUD_EXE="$(launcherGames "$1" | paste -sd, -)"; export KK_HUD_EXE
      fi
      export MTL_HUD_ENABLED=0
      if [ -n "${KK_HUD_EXE:-}" ]; then note "launcher: Metal HUD in ${KK_HUD_EXE//,/, } only"; fi
    fi
    note "launcher: the games it starts get D3D12 mode's environment ($(launcherGames "$1" | tr '\n' ' '))"
  fi
  # Start the program in its own folder, as Windows and CrossOver do: games open data files relative to the current
  # directory (Red Dead Redemption 2 exits with "exited unexpectedly" when started from elsewhere)
  if [ -f "$1" ]; then
    local dir; dir="$(cd "$(dirname "$1")" && pwd)"
    set -- "$dir/$(basename "$1")" "${@:2}"
    cd "$dir"
  fi
  # A shortcut's working folder (Crispy passes it): the program starts there instead
  if [ -n "${KK_WORKDIR:-}" ] && [ -d "$KK_WORKDIR" ]; then cd "$KK_WORKDIR"; fi
  # D3D12/DXVK mode's native DLLs for this game only (cleared again for a game run without them)
  appOverridesRestore
  appOverrides "$1" "$appDlls"
  # A Wine session is all msync or none: a process with the other mode exits 1 at once, and the ERR saying why is
  # hidden by WINEDEBUG=-all. wineEnv keeps the mode of a session it starts in the prefix; a run that doesn't match a
  # running session is refused with a message instead.
  local msync session start=$SECONDS status=0 i
  msync="$(msyncMode "${WINEMSYNC:-$(configValue msync || true)}")"
  session="$(sessionMsync)"
  if [ -n "$session" ] && [ "$session" != "$msync" ]; then
    # The wineserver lingers a few seconds after its last program exits: wait that out before refusing
    for i in 1 2 3 4 5 6 7 8 9 10; do prefixRunning || break; sleep 0.5; done
    if prefixRunning; then
      die "Wine is running in this prefix with msync $(onOff "$session"), and this run would use msync" \
        "$(onOff "$msync"): a Wine session is all msync or none. Quit the running Wine programs (Quit All Apps in" \
        "Crispy's Bottles) first, or run this with WINEMSYNC=$session"
    fi
  fi
  # Every program in a prefix runs on the same Wine: a session another install started (a bottle whose games use
  # another CRISPY_ROOT) can't take this one's programs (its wineserver speaks its own protocol)
  local running ours; ours="$(cd "$install/bin" && pwd -P)/wineserver"
  running="$(sessionServer)"
  if [ -n "$running" ] && [ "$running" != "$ours" ]; then
    for i in 1 2 3 4 5 6 7 8 9 10; do prefixRunning || break; sleep 0.5; done
    running="$(sessionServer)"
    if [ -n "$running" ] && [ "$running" != "$ours" ]; then
      die "Wine from $(dirname "$(dirname "$running")") is running in this prefix, and this run uses $install:" \
        "every program in a prefix must use the same Wine. Quit the running Wine programs (Quit All Apps in Crispy's" \
        "Bottles) first, or run this with CRISPY_ROOT=$(dirname "$(dirname "$(dirname "$running")")")"
    fi
  fi
  # Retina before the session starts (every process of a session must agree), then the game's display mode from the
  # session's mode list
  retinaEnsure
  nativeModeEnsure "$1"
  icbDefault "$1"
  # Only the full mode's ad-hoc entitled loader depends on SIP and the AMFI boot-arg
  local signing=""
  if [ "$mode" = full ] && ! fullPermitted; then signing="$permitWhy"; fi
  [ -z "$signing" ] || echo "warning: $signingNote ($signing); if Wine is killed (exit 137), that's why" >&2
  runWine "$@" || status=$?
  appOverridesRestore $$
  if [ "$status" = 1 ] && [ $((SECONDS - start)) -lt 5 ]; then
    echo "note: Wine exited with status 1 at once. If a Wine program started some other way is running in this" \
      "prefix with the other msync mode (this run: msync $(onOff "$msync")), that's why: a session is all msync or" \
      "none. Quit it, or match its WINEMSYNC." >&2
  fi
  if [ "$status" = 137 ]; then
    case "$mode" in
      full) echo "note: Wine was killed (exit 137). If macOS refused its signature: $signingNote${signing:+ ($signing)}" >&2 ;;
      profile) echo "note: Wine was killed (exit 137). If macOS refused the provisioned loader, check its profile and" \
        "signature: crispy.sh check" >&2 ;;
      *) echo "note: Wine was killed (exit 137) in $mode mode" >&2 ;;
    esac
  fi
  exit "$status"
}

# Retina: winemac.drv reads RetinaMode from the prefix's HKCU\Software\Wine\Mac Driver only (never per program), once
# per process, and every process of a session must agree on it (display modes, DPI). So `run` makes the key match
# KK_RETINA before the session starts: 1 (the default, Crispy's per-bottle "Retina (full resolution)") "y", programs get
# the panel's pixels (3456x2234 on a 16" MacBook Pro); 0 "n", they get points (1728x1117) and macOS scales them up.
# With a session already running in the prefix the key stays as it is (a note says so): it applies from the next one.
retinaEnsure() {
  local want reg="$prefix/user.reg" have
  case "${KK_RETINA:-1}" in 0|n|N|no|off|false) want=n ;; *) want=y ;; esac
  [ -f "$reg" ] || return 0
  have="$(awk 'index($0, "[Software\\\\Wine\\\\Mac Driver]") == 1 { s = 1; next } /^\[/ { s = 0 }
    s && /^"RetinaMode"=/ { v = $0; sub(/^"RetinaMode"="/, "", v); sub(/".*/, "", v); print tolower(substr(v, 1, 1)) }' "$reg" | tail -1)"
  [ "$have" = "$want" ] && return 0
  # Wine's default is off: no key is the same as "n"
  [ -z "$have" ] && [ "$want" = n ] && return 0
  if prefixRunning; then
    note "Retina: the running Wine session in this prefix keeps RetinaMode=${have:-n} (KK_RETINA wants $want from the next session)"
    return 0
  fi
  awk -v want="$want" -v now="$(date +%s)" '
    BEGIN { hdr = "[Software\\\\Wine\\\\Mac Driver]"; val = "\"RetinaMode\"=\"" want "\"" }
    index($0, hdr) == 1 { s = 1; found = 1; print; next }
    s && /^"RetinaMode"=/ { if (!done) print val; done = 1; next }
    s && ($0 == "" || /^\[/) { if (!done) print val; done = 1; s = 0 }
    { print }
    END { if (s && !done) print val; if (!found) { print ""; print hdr " " now; print val } }' "$reg" > "$reg.kk-retina" &&
    mv -f "$reg.kk-retina" "$reg" || { rm -f "$reg.kk-retina"; echo "warning: couldn't set RetinaMode in $reg" >&2; return 0; }
  note "Retina $( [ "$want" = y ] && echo on || echo off ) in this prefix (RetinaMode=$want, KK_RETINA=${KK_RETINA:-1})"
}

# tests/modeprobe.exe (built from tests/modeprobe.c with the toolchain the first time, again when the source changes),
# its path printed; fails without the source or the toolchain
modeProbe() {
  local src="${KK_MODEPROBE_SRC:-$root/tests/modeprobe.c}" exe cc
  exe="${src%.c}.exe"
  [ -f "$src" ] || return 1
  if [ ! -f "$exe" ] || [ "$src" -nt "$exe" ]; then
    cc="$(ls -d "$root"/toolchain/llvm-mingw-*/bin/aarch64-w64-mingw32-clang 2>/dev/null | tail -1)"
    [ -n "$cc" ] && [ -x "$cc" ] || return 1
    if ! "$cc" -O1 -o "$exe.new" "$src" -ldxguid >/dev/null 2>&1; then rm -f "$exe.new"; return 1; fi
    mv -f "$exe.new" "$exe"
  fi
  echo "$exe"
}

# GPU-built indirect-count draws for DOOM: The Dark Ages: 26 fps instead of 17 in the same scene (ray tracing on).
# Only with a driver whose barriers don't hang the GPU next to ray tracing work (it knows KK_BARRIER_VISIBILITY): an older
# one put back by hand keeps them off. KK_ICB_DRAWS in the environment always wins.
icbDefault() {
  [ "$(basename "${1//\\//}")" = DOOMTheDarkAges.exe ] && [ -z "${KK_ICB_DRAWS:-}" ] || return 0
  grep -qa KK_BARRIER_VISIBILITY "$kkDriver/libvulkan_crispier.dylib" 2>/dev/null || return 0
  export KK_ICB_DRAWS=1
  note "DOOM: The Dark Ages: GPU-built draws on (KK_ICB_DRAWS=0 turns them off)"
}

# DOOM: The Dark Ages keeps its display mode as r_mode, an index into DXGI's list of 32 bpp modes (width, height, then
# refresh rate ascending: Wine's and DXVK's dxgi alike), in DOOMTheDarkAgesConfig.local. The list changes with Retina
# (126 modes on, 132 off on a 16" MacBook Pro) and the desktop's mode, and an index past its end makes the game fall
# back to some other mode (1728x1117 at 60 Hz, 1920x1200). So `run` starts it at the largest mode at its highest refresh
# rate (3456x2234 at 120 Hz: r_mode 125 with Retina on, 131 off), from the session's own list (tests/modeprobe.exe
# --r-mode: EnumDisplaySettingsW, no D3D). KK_NATIVE_MODE=0 keeps the game's own r_mode (a resolution picked in its menu).
# No config yet (first start), or the probe failing: the game decides, as before.
nativeModeEnsure() {
  [ "$(basename "${1//\\//}")" = DOOMTheDarkAges.exe ] && [ "${KK_NATIVE_MODE:-1}" = 1 ] || return 0
  local cfg="$prefix/drive_c/users/$(id -un)/Saved Games/id Software/DOOMTheDarkAges/base/DOOMTheDarkAgesConfig.local"
  local probe line idx mode have
  [ -f "$cfg" ] || return 0
  if ! probe="$(modeProbe)"; then
    note "DOOM: The Dark Ages: r_mode left as it is (no tests/modeprobe.exe and no toolchain to build it)"
    return 0
  fi
  line="$(wine "$probe" --r-mode 2>/dev/null | tr -d '\r' | grep '^r_mode ' | tail -1 || true)"
  if ! [[ "$line" =~ ^r_mode\ ([0-9]+)\ ([0-9]+x[0-9]+@[0-9]+)\ of\ ([0-9]+)$ ]]; then
    note "DOOM: The Dark Ages: r_mode left as it is (the mode probe gave no answer)"
    return 0
  fi
  idx="${BASH_REMATCH[1]}" mode="${BASH_REMATCH[2]} Hz, mode list of ${BASH_REMATCH[3]}"
  have="$(tr -d '\r' < "$cfg" | sed -n 's/^r_mode "\{0,1\}\([^" ]*\)"\{0,1\}.*/\1/p' | tail -1)"
  if [ "$have" = "$idx" ]; then note "DOOM: The Dark Ages: r_mode $idx ($mode)"; return 0; fi
  # The config is CRLF: the line's \r stays
  cp -p "$cfg" "$cfg.kk-before-r_mode"
  if grep -q '^r_mode ' "$cfg"; then
    sed -i '' "s/^r_mode [^$(printf '\r')]*/r_mode \"$idx\"/" "$cfg"
  else
    printf 'r_mode "%s"\r\n' "$idx" >> "$cfg"
  fi
  note "DOOM: The Dark Ages: r_mode $idx ($mode; was ${have:-unset}, KK_NATIVE_MODE=0 keeps the game's)"
}

signingNote="native arm64 Wine needs SIP off + amfi boot-arg until it is signed by a paid team (docs/modes.md)"

# 1 if Wine would turn msync on for this WINEMSYNC value (a number other than 0, as Wine's atoi), else 0
msyncMode() { if [[ "${1:-}" =~ ^[0-9]+ ]] && [ "$((10#${BASH_REMATCH[0]}))" != 0 ]; then echo 1; else echo 0; fi; }
onOff() { [ "$1" = 1 ] && echo on || echo off; }

# The wineserver directory of a prefix ($1, $prefix by default): named after the prefix's device and inode, as Wine's
# init_server_dir does
serverDir() { echo "/tmp/.wine-$(id -u)/server-$(printf '%x-%x' $(stat -L -f '%d %i' "${1:-$prefix}"))"; }

# Whether a wineserver is running for a prefix ($1, $prefix by default): it holds the lock in its directory and
# removes the socket when it exits
prefixRunning() {
  local p="${1:-$prefix}" dir
  [ -d "$p" ] || return 1
  dir="$(serverDir "$p")"
  [ -S "$dir/socket" ] && [ -n "$(lsof -t "$dir/lock" 2>/dev/null)" ]
}

# The msync mode (1 or 0) of the Wine session running in $prefix, empty when none runs or it isn't known: the record
# counts only if written just before this wineserver started (its socket's time). A session started without wineEnv
# (wine run directly) leaves an earlier session's record, which says nothing about it.
sessionMsync() {
  prefixRunning || return 0
  local recorded started
  recorded="$(stat -f %m "$sessionFile" 2>/dev/null)" || return 0
  started="$(stat -f %m "$(serverDir)/socket" 2>/dev/null)" || return 0
  [ "$started" -ge "$recorded" ] && [ "$started" -le $((recorded + 30)) ] || return 0
  cat "$sessionFile" 2>/dev/null || true
}

# A game that ships Streamline: sl.interposer.dll next to it or a few folders down (DOOM: The Dark Ages keeps it in
# streamline/production)
streamlineGame() {
  local dir; dir="$(dirname "${1//\\//}")"
  [ -d "$dir" ] || return 1
  [ -f "$dir/sl.interposer.dll" ] || [ -n "$(find "$dir" -maxdepth 3 -iname sl.interposer.dll -print -quit 2>/dev/null)" ]
}

# Whether `run` gives this program D3D12 through vkd3d-proton: KK_D3D12 for one run, else the saved list
d3d12Wanted() {
  case "${KK_D3D12:-}" in 1) return 0 ;; 0) return 1 ;; esac
  local list exe
  list="$(configValue d3d12 || true)"
  exe="$(basename "${1//\\//}")"
  case " $list " in *" all "*|*" $exe "*) return 0 ;; esac
  return 1
}

cmdD3d12() {
  local list exe="${2:-all}" new="" e
  list="$(configValue d3d12 || true)"
  case "${1:-}" in
    on)
      case " $list " in *" $exe "*) ;; *) list="${list:+$list }$exe" ;; esac
      setConfigValue d3d12 "$list"
      note "D3D12 through vkd3d-proton: on for $exe (from the next run)" ;;
    off)
      for e in $list; do [ "$e" = "$exe" ] || new="${new:+$new }$e"; done
      setConfigValue d3d12 "$new"
      note "D3D12 through vkd3d-proton: off for $exe" ;;
    status) note "D3D12 through vkd3d-proton: ${list:-off}" ;;
    *) die "usage: $0 d3d12 on|off|status [game.exe]" ;;
  esac
}

cmdMsync() {
  case "${1:-}" in
    on) setConfigValue msync 1; note "msync on (from the next Wine session; quit running Wine programs first)" ;;
    off) setConfigValue msync 0; note "msync off (from the next Wine session)" ;;
    *) die "usage: $0 msync on|off" ;;
  esac
}

cmdFsr() {
  case "${1:-}" in
    metalfx|amd)
      setConfigValue fsr "$1"
      note "FSR 3.1: $1 (from the next run)" ;;
    *) die "usage: $0 fsr metalfx|amd" ;;
  esac
}

# What macOS grants this install: tiny probes linked and signed like the loader
cmdCheck() {
  # The modes first: SIP and the AMFI boot-arg, each loader copy, and the mode a run would use, with why
  echo "== modes"
  modeReport
  echo "== what macOS grants a program ad-hoc signed with the entitlement (as the full loader)"
  local dir; dir="$(mktemp -d)"
  cat > "$dir/probe.c" <<'EOF'
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach_traps.h>
#include <os/arch/arm64.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
int main(int argc, char **argv)
{
   if (argc > 1 && !strcmp(argv[1], "--page-size")) {
      printf("page size with 4K pages requested (as Wine's loader starts): %ld\n", sysconf(_SC_PAGESIZE));
      return 0;
   }
   uint64_t out;
   __asm__ volatile("mov x18, %1\n mov x9, #0x7fffffff\n 1: subs x9, x9, #1\n b.ne 1b\n mov %0, x18\n"
                    : "=r"(out) : "r"(0x5eed1234ull) : "x9", "x18", "cc");
   printf("x18 across preemption: %s\n", out == 0x5eed1234ull ? "kept" : "CLEARED");
   printf("hardware TSO: %s\n", thread_set_x86_64_compat(1) == KERN_SUCCESS ? "granted" : "refused");
   if (__builtin_available(macOS 26.6, *))
      printf("kernel cross-architecture support (os_cross_arch_is_supported x86_64): %s\n",
             os_cross_arch_is_supported(OS_CROSS_ARCH_X86_64) ? "supported=true" : "supported=false");
   printf("page size: %ld\n", sysconf(_SC_PAGESIZE));
   /* This program again, asking for 4K pages: what the kernel grants the loader (which goes on with 16K if not) */
   char self[4096];
   uint32_t size = sizeof(self);
   if (__builtin_available(macOS 26.0, *)) {
      posix_spawnattr_t attr;
      pid_t pid;
      int status = 0;
      posix_spawnattr_init(&attr);
      int set = posix_spawnattr_set_4k_page_size_np(&attr);
      char *args[] = {self, "--page-size", NULL};
      fflush(stdout);
      int rc = _NSGetExecutablePath(self, &size) ? ENAMETOOLONG : posix_spawn(&pid, self, NULL, &attr, args, environ);
      if (!rc) waitpid(pid, &status, 0);
      printf("4K-page spawn: set_4k_page_size %d, posix_spawn %d (%s)%s\n", set, rc, rc ? strerror(rc) : "ok",
             !rc && WIFSIGNALED(status) ? ", child killed" : "");
      posix_spawnattr_destroy(&attr);
   }
   void *p = mmap((void *)0x7ffe0000, 0x10000, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANON | MAP_PRIVATE, -1, 0);
   printf("low 4GB (0x7ffe0000): %s\n", p == MAP_FAILED ? strerror(errno) : "mappable");
   void *x = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE, -1, 0);
   printf("writable+executable memory: %s\n", x == MAP_FAILED ? strerror(errno) : "allowed");
   /* Write code, make it executable, run it (as FEX's JIT and Wine's loader do); in a child, since a refusal kills */
   fflush(stdout);
   pid_t child = fork();
   if (!child) {
      uint32_t *code = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
      if (code == MAP_FAILED) _exit(2);
      code[0] = 0xd65f03c0; /* ret */
      if (mprotect(code, 16384, PROT_READ | PROT_EXEC)) _exit(3);
      sys_icache_invalidate(code, 4);
      ((void (*)(void))code)();
      _exit(0);
   }
   int wx = 0;
   waitpid(child, &wx, 0);
   printf("write, then execute (mprotect RW -> RX): %s\n", WIFEXITED(wx) && !WEXITSTATUS(wx) ? "works"
          : WIFSIGNALED(wx) ? strsignal(WTERMSIG(wx)) : WEXITSTATUS(wx) == 3 ? "mprotect refused" : "failed");
   return 0;
}
EOF
  xcrun clang -arch arm64 -O2 -Wno-inline-asm "$dir/probe.c" -o "$dir/probe" \
    -Wl,-x86_64_layout_emulation,-platform_version,macos,11.0,11.0 2>/dev/null
  codesign -f -s - --entitlements "$root/wine.entitlements" "$dir/probe" 2>/dev/null || true
  "$dir/probe" || echo "probe killed (status $?): the entitlement isn't accepted (SIP/AMFI on?)"
  # How each loader copy is signed, with which entitlements, and what would provision the entitlement
  # What is installed: upgrade's record of it (Wine version, source commit, FEX version), and the FEX version built
  # into the DLLs this install runs
  echo "== install: $install"
  [ ! -f "$install/.kk-upgrade-version" ] || sed 's/^/  /' "$install/.kk-upgrade-version"
  echo "  FEX in it: $(fexVersionOf "$windowsDir/libarm64ecfex.dll") (libarm64ecfex.dll), $(fexVersionOf "$windowsDir/libwow64fex.dll") (libwow64fex.dll)"
  echo "== loader copies"
  local name copy fullUnix="$fullInstall/lib/wine/aarch64-unix"
  for name in full noent profile; do
    case "$name" in
      full) copy="$fullUnix/wine" ;;
      noent) copy="$noentLoader" ;;
      profile) copy="$fullUnix/$bundleName" ;;
    esac
    if [ ! -e "$copy" ]; then echo "$name: none ($copy)"; continue; fi
    echo "$name: $copy"
    codesign -dvv "$copy" 2>&1 | sed -E -n 's/^(Authority|TeamIdentifier|Signature)=/  \1: /p' |
      sed 's/^  Signature: adhoc$/  signature: ad-hoc (no Authority)/'
    echo "  entitlements: $(entitlementsOf "$copy" | grep -o '<key>[^<]*</key>' | sed 's/<[^>]*>//g' | tr '\n' ' ')"
  done
  local udid profile="$fullUnix/$bundleName/Contents/embedded.provisionprofile" plist="$dir/profile.plist"
  udid="$(system_profiler SPHardwareDataType 2>/dev/null | sed -n 's/.*Provisioning UDID: //p')"
  echo "this Mac's provisioning UDID: ${udid:-unknown}"
  if [ -f "$profile" ] && security cms -D -i "$profile" > "$plist" 2>/dev/null; then
    local expires; expires="$(plutil -extract ExpirationDate raw -o - "$plist" 2>/dev/null || echo unknown)"
    echo "provisioning profile: $(plutil -extract Name raw -o - "$plist" 2>/dev/null), expires $expires$(
      [[ "$expires" < "$(date -u +%Y-%m-%dT%H:%M:%SZ)" ]] && echo " (EXPIRED)")"
    echo "  this Mac in ProvisionedDevices: $(plutil -extract ProvisionedDevices json -o - "$plist" 2>/dev/null |
      grep -q "\"$udid\"" && echo yes || echo no)"
    echo "  cross-architecture-support entitlement: $(plutil -extract Entitlements json -o - "$plist" 2>/dev/null |
      grep -q 'com.apple.developer.cross-architecture-support' && echo yes || echo no)"
  else
    echo "provisioning profile: none ($profile)"
  fi
  rm -rf "$dir"
}

cmdHud() {
  case "${1:-}" in
    on) value=1 ;;
    off) value=0 ;;
    *) die "usage: $0 hud on|off" ;;
  esac
  touch "$config"
  if grep -q '^hud=' "$config"; then sed -i '' "s/^hud=.*/hud=$value/" "$config"; else echo "hud=$value" >> "$config"; fi
  note "Metal HUD $1"
}

[ "$stage" = 0 ] || stageSetup "$@"
case "${1:-}" in
  install) cmdInstall ;;
  upgrade) shift; cmdUpgrade "$@" ;;
  rollback-install) cmdRollbackInstall ;;
  identity) shift; cmdIdentity "$@" ;;
  mode) shift; cmdMode "$@" ;;
  hud) shift; cmdHud "$@" ;;
  gamemode) shift; cmdGameMode "$@" ;;
  fsr) shift; cmdFsr "$@" ;;
  d3d12) shift; cmdD3d12 "$@" ;;
  msync) shift; cmdMsync "$@" ;;
  prefix) cmdPrefix ;;
  run) shift; cmdRun "$@" ;;
  check) cmdCheck ;;
  *) awk 'NR > 1 { if ($0 == "#" && ++n == 2) exit; print }' "$0"; exit 1 ;;
esac
