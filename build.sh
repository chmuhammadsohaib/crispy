#!/bin/bash
# build.sh: builds Crispy and everything it runs with, and installs it into one folder.
#
#   ./build.sh                all of the steps below, in this order
#   ./build.sh <step>...      only those steps
#
#   deps        check the Homebrew packages and Xcode
#   toolchain   download llvm-mingw (the Windows compiler)
#   sources     download the pinned upstream sources (upstream/sources.txt) and apply our changes to them
#   driver      Crispier, the Vulkan driver (Mesa)
#   wine        Wine for arm64 (runs arm64, x86_64 and 32-bit Windows programs)
#   fex         FEX, the x86 emulator Wine loads
#   vkd3d       vkd3d-proton (Direct3D 12)
#   dxvk        DXVK (Direct3D 10 and 11)
#   libs        crispier-ngx (DLSS), crispier-ffx (FSR 3.1) and the NVAPI stub
#   install     put all of it into the runtime folder, sign it and set up the default bottle
#   app         build Crispy.app and install it into ~/Applications
#   clean       delete the build folder (the runtime folder stays)
#
#   CRISPY_ROOT    the runtime folder (default ~/Library/Crispy)
#   CRISPY_BUILD   sources and build trees (default ./build; about 12 GB)
#   JOBS           parallel compile jobs (default: every core)
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="${CRISPY_ROOT:-$HOME/Library/Crispy}"
work="${CRISPY_BUILD:-$here/build}"
src="$work/src" out="$work/out" logs="$work/logs"
jobs="${JOBS:-$(sysctl -n hw.ncpu)}"
brewPrefix="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
glslang="$(dirname "$(command -v glslangValidator || echo "$brewPrefix/bin/glslangValidator")")"

mingwVersion=20261104
mingwName="llvm-mingw-$mingwVersion-ucrt-macos-universal"
mingwUrl="https://github.com/mstorsjo/llvm-mingw/releases/download/$mingwVersion/$mingwName.tar.xz"
mingwSha=66cbd5178c4a71b0d473e68ede172f8eb7d15d023e67f39201d0a69e21f6bf3c
mingw="$root/toolchain/$mingwName"
venv="$work/venv"

packages="bison cmake freetype glslang gnutls libclc llvm ninja osslsigncode pkgconf python spirv-llvm-translator spirv-tools vulkan-loader"

die() { echo "error: $*" >&2; exit 1; }
note() { echo "==> $*"; }

# quiet <log name> <command...>: the output goes to the log; on failure, its last errors are shown
quiet() {
  local log="$logs/$1.log"; shift
  mkdir -p "$logs"
  "$@" > "$log" 2>&1 || { grep -m5 -A6 -iE "error[: ]|failed" "$log" >&2 || tail -20 "$log" >&2; die "failed: $1 (log: $log)"; }
}

stepDeps() {
  [ "$(uname -m)" = arm64 ] || die "Crispy needs an Apple Silicon Mac"
  [ "$(sw_vers -productVersion | cut -d. -f1)" -ge 26 ] || die "Crispy needs macOS 26 or later (Metal 4)"
  xcrun --find swiftc >/dev/null 2>&1 || die "Xcode is missing"
  command -v brew >/dev/null || die "Homebrew is missing: https://brew.sh"
  local p missing=""
  for p in $packages; do [ -d "$brewPrefix/opt/$p" ] || missing="$missing $p"; done
  # The Vulkan SDK's glslang does as well
  if command -v glslangValidator >/dev/null; then missing="${missing/ glslang/}"; fi
  [ -z "$missing" ] || die "missing Homebrew packages; install them with: brew install$missing"
  note "dependencies found"
}

stepToolchain() {
  [ -x "$mingw/bin/arm64ec-w64-mingw32-clang" ] && { note "toolchain: $mingwName"; return; }
  mkdir -p "$root/toolchain" "$work"
  local tar="$work/$mingwName.tar.xz"
  note "downloading $mingwName (120 MB)"
  curl -fsSL --connect-timeout 30 --retry 5 --retry-all-errors -C - -o "$tar" "$mingwUrl"
  [ "$(shasum -a 256 "$tar" | cut -d' ' -f1)" = "$mingwSha" ] || die "$tar doesn't have the expected SHA-256"
  tar -xf "$tar" -C "$root/toolchain" && rm "$tar"
  note "toolchain: $mingwName"
}

# The submodules each source needs (the others are tests and tools)
submodules() {
  case "$1" in
    fex) echo "External/fmt External/range-v3 External/rpmalloc External/tracy External/unordered_dense External/vixl External/Vulkan-Headers External/xxhash External/zydis Source/Common/cpp-optparse" ;;
    vkd3d-proton) echo "khronos/SPIRV-Headers khronos/Vulkan-Headers subprojects/dxil-spirv" ;;
    dxvk) echo "include/native/directx include/spirv include/vulkan subprojects/libdisplay-info" ;;
  esac
}

# The folders the libraries need of a source that is much bigger (the NVIDIA and AMD kits); the rest isn't downloaded
folders() {
  case "$1" in
    dlss-sdk) echo include ;;
    fidelityfx) echo Kits/FidelityFX/api Kits/FidelityFX/framegeneration/include Kits/FidelityFX/upscalers/include ;;
  esac
}

# git with a fixed author and date, so that the same changes give the same commit on every Mac
asCrispy() {
  GIT_AUTHOR_NAME=Crispy GIT_AUTHOR_EMAIL=crispy@localhost GIT_AUTHOR_DATE="2000-01-01T00:00:00Z" \
    GIT_COMMITTER_NAME=Crispy GIT_COMMITTER_EMAIL=crispy@localhost GIT_COMMITTER_DATE="2000-01-01T00:00:00Z" \
    git -c commit.gpgsign=false -c tag.gpgsign=false -c core.hooksPath=/dev/null "$@"
}

commitChanges() {
  asCrispy -C "$1" add -A
  asCrispy -C "$1" commit -q --allow-empty -m "Crispy's changes"
}

# One source at its pinned commit with our changes: <name>/changes.patch (changed files) and <name>/files (new files).
# The result is committed in the local clone, on top of a tag with the upstream version, so that each part names the
# exact source it was built from (v2.7.1-1-g<hash>): caches of compiled shaders and x86 code are kept by that name.
# Done again only when the pin or the changes differ from what the tree has.
fetch() {
  local name="$1" url="$2" commit="$3" tag="$4" dir="$src/$1" ours="$here/upstream/$1" stamp sub
  stamp="$commit $( [ -d "$ours" ] && cd "$ours" && find . -type f | sort | xargs shasum | shasum | cut -d' ' -f1 || true)"
  if [ "$(cat "$dir/.git/crispy-stamp" 2>/dev/null)" = "$stamp" ]; then note "source: $name is current"; return; fi
  mkdir -p "$dir"
  if [ ! -d "$dir/.git" ]; then
    git -C "$dir" init -q
    git -C "$dir" remote add origin "$url"
    # shellcheck disable=SC2046 # one word per folder
    [ -z "$(folders "$name")" ] || git -C "$dir" sparse-checkout set $(folders "$name")
  fi
  git -C "$dir" remote set-url origin "$url"
  git -C "$dir" cat-file -e "$commit^{commit}" 2>/dev/null ||
    quiet "fetch-$name" git -C "$dir" fetch --depth 1 --filter=blob:none origin "$commit"
  quiet "checkout-$name" git -C "$dir" checkout -f "$commit"
  git -C "$dir" clean -q -fd
  if [ -f "$ours/changes.patch" ]; then git -C "$dir" apply --whitespace=nowarn "$ours/changes.patch"; fi
  if [ -d "$ours/files" ]; then cp -R "$ours/files/." "$dir/"; fi
  for sub in $(submodules "$name"); do
    quiet "fetch-$name-$(basename "$sub")" git -C "$dir" submodule update --init --recursive --force --depth 1 "$sub"
  done
  if [ "$name" = vkd3d-proton ]; then
    git -C "$dir/subprojects/dxil-spirv" apply "$ours/dxil-spirv.patch"
    commitChanges "$dir/subprojects/dxil-spirv"
  fi
  if [ -d "$ours" ]; then
    asCrispy -C "$dir" tag -a -f -m "$tag" "$tag" "$commit" >/dev/null
    commitChanges "$dir"
  fi
  echo "$stamp" > "$dir/.git/crispy-stamp"
  note "source: $name $commit"
}

stepSources() {
  local name url commit version
  while read -r name url commit version; do
    case "$name" in ""|"#"*) continue ;; esac
    case "$name" in
      wine) version="wine-$version" ;;
      fex) version="FEX-$version" ;;
      *) version="v$version" ;;
    esac
    fetch "$name" "$url" "$commit" "$version"
  done < "$here/upstream/sources.txt"
}

# meson and the Python modules Mesa's build needs, in a virtual environment of their own
needVenv() {
  [ -x "$venv/bin/meson" ] && return
  python3 -m venv "$venv"
  quiet venv "$venv/bin/pip" install meson==1.12.1 Mako PyYAML packaging
}

stepDriver() {
  needVenv
  local dir="$work/driver"
  (
    export PATH="$venv/bin:$brewPrefix/opt/llvm/bin:$brewPrefix/opt/bison/bin:$brewPrefix/bin:$glslang:/usr/bin:/bin:/usr/sbin:/sbin"
    [ -f "$dir/build.ninja" ] || quiet driver-setup meson setup "$dir" "$src/mesa" --buildtype release -Db_ndebug=true \
      -Db_lto=false -Dsplit-debug=disabled -Dplatforms=macos -Dgallium-drivers= -Dvulkan-drivers=kosmickrisp \
      -Dopengl=false -Dbuild-tests=false -Dhtml-docs=disabled -Dtools= -Dzstd=disabled -Dzlib=enabled -Dperfetto=false \
      -Dmesa-clc=enabled -Dprecomp-compiler=enabled -Dgallium-rusticl=false -Dspirv-to-dxil=false -Dvulkan-beta=false
    quiet driver ninja -C "$dir" -j "$jobs"
  )
  rm -rf "$out/driver"; mkdir -p "$out/driver/icd.d"
  cp "$dir/src/kosmickrisp/vulkan/libvulkan_crispier.dylib" "$out/driver/"
  cat > "$out/driver/icd.d/crispier_icd.json" <<'EOF'
{
    "ICD": {
        "api_version": "1.4",
        "library_path": "../libvulkan_crispier.dylib"
    },
    "file_format_version": "1.0.1"
}
EOF
  note "driver: $out/driver"
}

stepWine() {
  local dir="$work/wine"
  mkdir -p "$dir"
  (
    export PATH="$mingw/bin:$brewPrefix/opt/bison/bin:$brewPrefix/bin:/usr/bin:/bin:/usr/sbin:/sbin"
    cd "$dir"
    # No debug information: with it, Wine is 2.3 GB and every bottle 1.8 GB. Exported, since make runs configure again
    # when it changed
    export CFLAGS=-O2 CROSSCFLAGS=-O2
    [ -f Makefile ] || quiet wine-configure "$src/wine/configure" --enable-archs=arm64ec,aarch64,i386 --disable-tests \
      --without-x --with-vulkan --prefix="$root/install"
    quiet wine make -j "$jobs"
  )
  note "wine: $dir"
}

stepFex() {
  local dir="$work/fex" target
  rm -rf "$out/fex"
  (
    export PATH="$mingw/bin:$brewPrefix/bin:/usr/bin:/bin:/usr/sbin:/sbin"
    # TUNE_CPU=none: FEX's own detection reads /proc/cpuinfo, which macOS doesn't have
    for target in arm64ec aarch64; do
      quiet "fex-$target-setup" cmake -G Ninja -S "$src/fex" -B "$dir/$target" -DMINGW_TRIPLE=$target-w64-mingw32 \
        -DCMAKE_TOOLCHAIN_FILE="$src/fex/Data/CMake/toolchain_mingw.cmake" -DCMAKE_BUILD_TYPE=Release \
        -DENABLE_LTO=False -DENABLE_ASSERTIONS=False -DBUILD_TESTING=False -DENABLE_JEMALLOC_GLIBC_ALLOC=False \
        -DTUNE_CPU=none -DTUNE_ARCH=generic -DCMAKE_INSTALL_PREFIX="$out/fex" \
        -DCMAKE_INSTALL_LIBDIR=lib/wine/aarch64-windows
      quiet "fex-$target" ninja -C "$dir/$target" -j "$jobs" install
    done
    # The macOS side (memory and thread calls), with Apple's compiler
    export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$brewPrefix/bin"
    quiet fex-unixlib-setup cmake -G Ninja -S "$src/fex/Source/Windows/UnixLib" -B "$dir/unixlib" \
      -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$out/fex" -DCMAKE_INSTALL_LIBDIR=lib/wine/aarch64-unix
    quiet fex-unixlib ninja -C "$dir/unixlib" install
  )
  note "fex: $out/fex"
}

# mesonWindows <name> <source> <cross file> [options...]: a Windows library, its DLLs in out/<name>
mesonWindows() {
  local name="$1" source="$2" cross="$3"; shift 3
  needVenv
  (
    export PATH="$mingw/bin:$venv/bin:$brewPrefix/bin:$glslang:/usr/bin:/bin:/usr/sbin:/sbin"
    [ -f "$work/$name/build.ninja" ] || quiet "$name-setup" meson setup "$work/$name" "$source" --cross-file "$cross" \
      --buildtype release --prefix "$out/$name" --bindir . --libdir . "$@"
    quiet "$name" ninja -C "$work/$name" -j "$jobs" install
  )
  note "$name: $(cd "$out/$name" && echo *.dll)"
}

stepVkd3d() { mesonWindows vkd3d-proton "$src/vkd3d-proton" "$src/vkd3d-proton/build-arm64x.txt" -Denable_tests=false -Denable_extras=false; }
stepDxvk() { mesonWindows dxvk "$src/dxvk" "$here/upstream/dxvk/arm64ec.txt" --strip -Denable_d3d8=false -Denable_d3d9=false; }

stepLibs() {
  quiet libs make -C "$here/libs" OUT="$out/libs" SRC="$src" LLVM_MINGW="$mingw"
  note "libs: $(cd "$out/libs" && echo *.dll)"
}

# replace <from> <to folder>: files are renamed into place, never overwritten (a running program may have them open)
replace() {
  mkdir -p "$2"
  local f; for f in "$1"; do cp "$f" "$2/.new.$$" && mv -f "$2/.new.$$" "$2/$(basename "$f")"; done
}

# A local certificate for crispier-ngx. Streamline games load only an NGX runtime with a valid signature; the
# certificate is made on this Mac, stays on it, and is trusted inside the bottles only.
ngxCertificate() {
  local d="$root/signing/ngx"
  [ -f "$d/leaf.pem" ] && return
  mkdir -p "$d" && chmod 700 "$d"
  (
    cd "$d"; umask 077
    printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=codeSigning\n' > leaf.cnf
    openssl req -x509 -newkey rsa:3072 -nodes -sha256 -days 7300 -keyout ca.key -out ca.pem -subj "/CN=Crispy local signing CA"
    openssl req -newkey rsa:3072 -nodes -sha256 -keyout leaf.key -out leaf.csr -subj "/CN=crispier-ngx"
    openssl x509 -req -sha256 -days 7300 -in leaf.csr -CA ca.pem -CAkey ca.key -CAcreateserial -extfile leaf.cnf -out leaf.pem
    rm -f leaf.csr leaf.cnf ca.key ca.srl
  ) >/dev/null 2>&1 || die "making the local certificate failed ($d)"
  note "signing: a local certificate for crispier-ngx in $d"
}

stepInstall() {
  local f t a
  mkdir -p "$root"
  replace "$here/crispy.sh" "$root"
  for f in "$here"/tests/programs/*.c; do replace "$f" "$root/tests"; done
  for t in hello vkprobe; do for a in aarch64 x86_64 i686; do
    "$mingw/bin/$a-w64-mingw32-clang" -O2 "$root/tests/$t.c" -o "$root/tests/$t-$a.exe" 2>/dev/null || die "$t-$a.exe doesn't build"
  done; done
  # The app's self-test installs this one
  "$mingw/bin/x86_64-w64-mingw32-clang" -municode -O2 "$here/app/Tests/test-installer.c" -o \
    "$root/tests/crispy-test-installer.exe" -lole32 -luuid || die "the test installer doesn't build"
  codesign -f -s - "$out/driver/libvulkan_crispier.dylib" 2>/dev/null
  replace "$out/driver/libvulkan_crispier.dylib" "$root/driver"
  replace "$out/driver/icd.d/crispier_icd.json" "$root/driver/icd.d"
  for f in d3d12 d3d12core; do replace "$out/vkd3d-proton/$f.dll" "$root/lib/vkd3d-proton"; done
  for f in dxgi d3d11 d3d10core; do replace "$out/dxvk/$f.dll" "$root/lib/dxvk"; done
  replace "$out/libs/nvngx.dll" "$root/lib/crispier-ngx"
  replace "$out/libs/amd_fidelityfx_vk.dll" "$root/lib/crispier-ffx"
  replace "$out/libs/amd_fidelityfx_dx12.dll" "$root/lib/crispier-ffx"
  replace "$out/libs/nvapi64.dll" "$root/lib/nvapi"
  ngxCertificate
  # Wine and FEX: staged next to the installed pair and checked there; only a pair that passes replaces it
  note "installing Wine and FEX, and testing them"
  CRISPY_ROOT="$root" quiet install-stage "$root/crispy.sh" upgrade --stage-only "$work/wine" "$out/fex"
  CRISPY_ROOT="$root" quiet install-swap "$root/crispy.sh" upgrade --swap
  if [ ! -f "$root/prefix/system.reg" ]; then
    note "setting up the Default bottle"
    CRISPY_ROOT="$root" quiet install-prefix "$root/crispy.sh" prefix
  fi
  note "installed: $root (try: $root/crispy.sh run $root/tests/hello-x86_64.exe)"
}

stepApp() { "$here/app/build.sh"; }
stepClean() { rm -rf "$work"; note "deleted $work"; }

[ $# -gt 0 ] || set -- deps toolchain sources driver wine fex vkd3d dxvk libs install app
for step in "$@"; do
  case "$step" in
    deps) stepDeps ;; toolchain) stepToolchain ;; sources) stepSources ;; driver) stepDriver ;; wine) stepWine ;;
    fex) stepFex ;; vkd3d) stepVkd3d ;; dxvk) stepDxvk ;; libs) stepLibs ;; install) stepInstall ;; app) stepApp ;;
    clean) stepClean ;;
    -h|--help|help) sed -n '2,/^set -/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0 ;;
    *) die "unknown step: $step (./build.sh help)" ;;
  esac
done
