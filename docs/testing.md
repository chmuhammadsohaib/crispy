# Testing

Every set needs a build installed by `build.sh`. The driver and library tests use the GPU, so close games first.

| Set | Run | What it checks |
|---|---|---|
| Driver | `tests/driver/run.sh` | Crispier through Vulkan, natively: ray tracing, sparse resources, MetalFX, queues, indirect draws, shader math, robustness, swapchains. A small window opens in some |
| Emulation | `tests/emulation/run.sh` | FEX and Wine through x86_64 programs: self-modifying code, exceptions, memory ordering, 4 KB protections, thread suspension, SSE flags, msync |
| Libraries | `libs/run-tests.sh` | DLSS and FSR 3.1 as a game uses them, in Vulkan and Direct3D 12: the picture and generated frames MetalFX returns |
| App | `Crispy.app/Contents/MacOS/Crispy --selftest` | Library, bottles, installs, settings, profiles, backups ([below](#the-app)) |

Name tests to run only those: `tests/driver/run.sh rtTest sparseTest`. `DRIVER=<icd.json>` tests another driver build.

## A single program

`tests/programs` has small Windows programs. `build.sh install` puts `hello` and `vkprobe` (it lists the GPU) into the
runtime folder, for arm64, x86_64 and 32-bit x86:

```sh
~/Library/Crispy/crispy.sh run ~/Library/Crispy/tests/vkprobe-x86_64.exe
```

## Direct3D 12

vkd3d-proton's own tests show whether a driver change broke Direct3D 12. Build them (`meson configure
-Denable_tests=true` in `build/vkd3d-proton`) and run `d3d12.exe` in D3D12 mode; `VKD3D_TEST_MATCH=<name>` picks one:

```sh
KK_D3D12=1 VKD3D_TEST_MATCH=test_sample_instructions crispy.sh run d3d12.exe
```

Some fail on any Metal driver because of limits of the hardware or of Metal. Compare with a run before your change.

## The app

The self-test works on a runtime folder of its own and refuses `~/Library/Crispy`:

```sh
CRISPY_ROOT=/path/to/test-root ./build.sh install      # with the parts already built
app/build.sh --no-install
CRISPY_ROOT=/path/to/test-root CRISPY_LIBRARY=/tmp/crispy-test/library.json \
  app/build/Crispy.app/Contents/MacOS/Crispy --selftest
```

| Variable | Use |
|---|---|
| `CRISPY_SELFTEST_ONLY` | Run only these sections, with commas |
| `CRISPY_SELFTEST_DEPS=all` | Really install every dependency |
| `CRISPY_SELFTEST_GAMEMODE=0` | Leave the Mac's Game Mode alone |
| `CRISPY_SELFTEST_LIVE=1` | Allow `~/Library/Crispy` |

## In games

The tests can't show everything. Before a driver change goes in, play a level of at least one Vulkan game and one
Direct3D 12 game, one of them with ray tracing, for 15 minutes with `KK_RT_STATS=1`. The log must have no GPU error, and the
frame rate should match the [benchmarks](benchmarks.md) for your Mac's class.
