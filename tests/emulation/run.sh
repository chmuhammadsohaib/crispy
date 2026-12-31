#!/bin/bash
# run.sh: builds the x86_64 Windows tests and runs them on the installed Wine and FEX, in a throwaway bottle.
#
#   ./run.sh [test...]        every test, or only those named
#
# They check what an x86 emulator must get right: code that changes itself, traps, memory ordering, 4 KB protections,
# suspended threads, SSE flags, Wine's msync, and that a sleep lasts the time asked at every thread priority.
# A test passes when it exits 0. Logs: build/tests/emulation/<test>.log.
set -uo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="${CRISPY_ROOT:-$HOME/Library/Crispy}"
out="${OUT:-$here/../../build/tests/emulation}"
cc="$(ls "$root"/toolchain/llvm-mingw-*/bin/x86_64-w64-mingw32-clang 2>/dev/null | tail -1)"
[ -x "$cc" ] && [ -x "$root/crispy.sh" ] || { echo "error: Crispy isn't installed in $root (build.sh)" >&2; exit 1; }
mkdir -p "$out"; out="$(cd "$out" && pwd)"
export WINEPREFIX="$out/bottle" KK_GAME_MODE=system WINEMSYNC=0

# How long the stress tests run: seconds, threads
arguments() {
  case "$1" in
    smcStorm) echo 2 3 ;;
    trapStorm) echo 50000 4 ;;
    integrityCycle) echo 5 ;;
    suspendLatency) echo 100 ;;
  esac
}

[ -f "$WINEPREFIX/system.reg" ] || { echo "making a bottle..."; "$root/crispy.sh" prefix > "$out/bottle.log" 2>&1; }
[ $# -gt 0 ] || set -- $(cd "$here" && ls ./*.c | sed 's|^\./||; s|\.c$||' | sort)
pass=0 failed=""
for t in "$@"; do
  [ -f "$here/$t.c" ] || { echo "error: no test named $t" >&2; exit 1; }
  if [ ! -f "$out/$t.exe" ] || [ "$here/$t.c" -nt "$out/$t.exe" ]; then
    flags=""; [ "$t" = cpuidTruth ] && flags=-mf16c
    # shellcheck disable=SC2086
    "$cc" -O2 -w $flags "$here/$t.c" -o "$out/$t.exe" -lntdll || { failed="$failed $t"; continue; }
  fi
  case "$t" in msync*) export WINEMSYNC=1 ;; *) export WINEMSYNC=0 ;; esac
  "$root/install/bin/wineserver" -k 2>/dev/null; "$root/install/bin/wineserver" -w 2>/dev/null
  start=$SECONDS
  # shellcheck disable=SC2046 # separate words
  perl -e 'alarm shift; exec @ARGV' "${TIMEOUT:-300}" "$root/crispy.sh" run "$out/$t.exe" $(arguments "$t") > "$out/$t.log" 2>&1
  status=$?
  if [ $status = 0 ]; then pass=$((pass + 1)); echo "pass  $t ($((SECONDS - start)) s)"
  else failed="$failed $t"; echo "FAIL  $t (exit $status, $out/$t.log)"; fi
done
"$root/install/bin/wineserver" -k 2>/dev/null
echo "$pass passed${failed:+, failed:$failed}"
[ -z "$failed" ]
