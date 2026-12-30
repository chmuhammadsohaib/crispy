#!/bin/bash
# run-tests.sh: builds the DLSS and FSR 3.1 test programs and runs them on the installed Crispy, each as a game would.
#   ./run-tests.sh [test...]
# A test passes when it exits 0. Logs: build/tests/libs/<test>.log. Close games first: the tests use the GPU.
set -uo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="${CRISPY_ROOT:-$HOME/Library/Crispy}"
work="${CRISPY_BUILD:-$here/../build}"; mkdir -p "$work/tests/libs"; work="$(cd "$work" && pwd)"
logs="$work/tests/libs" bin="$work/out/libs/tests"
[ -x "$root/crispy.sh" ] || { echo "error: Crispy isn't installed in $root (build.sh)" >&2; exit 1; }
make -s -C "$here" tests OUT="$work/out/libs" SRC="$work/src" LLVM_MINGW="$(echo "$root"/toolchain/llvm-mingw-*)" ||
  exit 1

windows() { echo "Z:${1//\//\\}"; }
scene="$(windows "$(cd "$here/../tests/driver" && pwd)/mfxUpscaleScene.spv")"
ngx="$(windows "$root/lib/crispier-ngx/nvngx.dll")"
[ $# -gt 0 ] || set -- ngxUpscaleTest ngxD3D12Test ffxTest ffxTestD3D12 ffxFgTestD3D12
pass=0 failed=""
for t in "$@"; do
  case "$t" in
    ngxUpscaleTest) d3d12=0; args=("$ngx" "$scene") ;;
    ngxD3D12Test)   d3d12=1; args=("$ngx") ;;
    ffxTest)        d3d12=0; args=("$(windows "$bin/kkffx_test.dll")" "$scene") ;;
    ffxTestD3D12|ffxFgTestD3D12) d3d12=1; args=("$(windows "$bin/kkffx_dx12_test.dll")") ;;
    *) echo "error: no test named $t" >&2; exit 1 ;;
  esac
  KK_D3D12=$d3d12 KK_NGX_FG=1 KK_GAME_MODE=system perl -e 'alarm shift; exec @ARGV' "${TIMEOUT:-240}" \
    "$root/crispy.sh" run "$bin/$t.exe" "${args[@]}" > "$logs/$t.log" 2>&1
  status=$?
  if [ $status = 0 ]; then pass=$((pass + 1)); echo "pass  $t"
  else failed="$failed $t"; echo "FAIL  $t (exit $status, $logs/$t.log)"; fi
done
echo "$pass passed${failed:+, failed:$failed}"
[ -z "$failed" ]
