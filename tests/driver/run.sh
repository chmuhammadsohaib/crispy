#!/bin/bash
# run.sh: builds the native driver tests and runs them on a Vulkan driver.
#
#   ./run.sh [test...]             every test, or only those named
#   DRIVER=<icd.json> ./run.sh     the driver to test (default: the one build.sh installed)
#
# A test passes when it exits 0 within TIMEOUT seconds (180). Close other games first: the tests use the GPU, and
# some of them stress it. Logs: build/tests/driver/<test>.log.
set -uo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
driver="${DRIVER:-${CRISPY_ROOT:-$HOME/Library/Crispy}/driver/icd.d/crispier_icd.json}"
out="${OUT:-$here/../../build/tests/driver}"
brew="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
[ -f "$driver" ] || { echo "error: no driver at $driver (DRIVER=<icd.json>)" >&2; exit 1; }
mkdir -p "$out"; out="$(cd "$out" && pwd)"

# Driver switches a test needs
switches() {
  case "$1" in
    atomic64Test) echo KK_ATOMIC64_EMULATION=1 ;;
    extTest) echo KK_REPORT_EXTENSIONS=VK_NV_mesh_shader ;;
    multiQueueTest) echo KK_QUEUE_COUNT=4 ;;
    rtRaceTest) echo KK_RACE_DECLARED_MB=256 ;;
    rtRefitTest|rtStatsTest) echo KK_RT_STATS=1 ;;
    syncDebugTest) echo KK_SYNC_DEBUG=1 ;;
    icb*) echo KK_ICB_DRAWS=1 ;;
    mergePassTest) echo KK_MERGE_PASSES=1 ;;
    gsTest) echo MESA_KK_EXPERIMENTAL=geometry ;;
    indexRobustTest) echo KK_INDEX_ROBUSTNESS=end ;;
  esac
}

# Arguments a test needs
arguments() { case "$1" in mfxFgGhostTest) echo synth ;; esac; }

[ $# -gt 0 ] || set -- $(cd "$here" && ls ./*.c ./*.m | sed 's|^\./||; s|\.[cm]$||' | sort)
pass=0 failed=""
for t in "$@"; do
  src="$here/$t.c"; [ -f "$src" ] || src="$here/$t.m"
  [ -f "$src" ] || { echo "error: no test named $t" >&2; exit 1; }
  if [ ! -x "$out/$t" ] || [ "$src" -nt "$out/$t" ]; then
    flags="-lobjc -framework Foundation"
    case "$src" in *.m) flags="-fobjc-arc $flags -framework AppKit -framework QuartzCore -framework Metal" ;; esac
    # shellcheck disable=SC2086 # flags are separate words
    clang -O2 -w -I"$brew/include" -I"$here/../../upstream/mesa/files/src/kosmickrisp/vulkan" "$src" -o "$out/$t" -L"$brew/lib" -lvulkan $flags || { failed="$failed $t"; continue; }
  fi
  start=$SECONDS
  # shellcheck disable=SC2046 # separate words
  (cd "$here" && exec env $(switches "$t") VK_DRIVER_FILES="$driver" perl -e 'alarm shift; exec @ARGV' "${TIMEOUT:-180}" "$out/$t" $(arguments "$t")) \
    > "$out/$t.log" 2>&1
  status=$?
  if [ $status = 0 ]; then pass=$((pass + 1)); echo "pass  $t ($((SECONDS - start)) s)"
  else failed="$failed $t"; echo "FAIL  $t (exit $status, $out/$t.log)"; fi
done
echo "$pass passed${failed:+, failed:$failed}"
[ -z "$failed" ]
