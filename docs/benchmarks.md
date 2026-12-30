# Benchmarks

One Mac for every row: 16-inch MacBook Pro, M3 Max, 36 GB, macOS 27.2, on AC power.

How to read the numbers:

- **FPS** is the driver's own count of presented frames, averaged over the measured stretch (`KK_RT_STATS=1`), except where
  a row says the game's own benchmark gave it. **Lows and highs** are the slowest and fastest single second.
- With **frame generation**, "shown" counts generated frames. Half of them are rendered.
- A game has up to two comparable modes, each with ray tracing off and on: **DLSS** (Performance, about 1728x1117 upscaled
  to the display's 3456x2234) and **direct** (about 1728x1080, no upscaler, scaled up by macOS).
- DLSS here is the game's own DLSS setting, answered by MetalFX.
- Rows without a SIP note were measured with SIP off, some on driver builds shortly before this one.

## DOOM Eternal

Vulkan, HDR. The start of Hell on Earth, the same movement and fight for a minute in every row.

| Mode | Ray tracing | FPS | Low to high |
|---|---|---|---|
| DLSS Performance, 1728x1117 to 3456x2234 | off | 69.4 | 58 to 76 |
| DLSS Performance, 1728x1117 to 3456x2234 | on | 48.5 | 41 to 54 |
| Direct, 1728x1080 | off | 118.2 (the display's limit is 120) | 103 to 128 |
| Direct, 1728x1080 | on | 68.5 | 56 to 83 |

![DOOM Eternal, ray tracing on, DLSS Performance, 49 fps](images/doom-eternal-rt.jpg)

## GTA V Enhanced

Direct3D 12, High settings. The long pass of the game's built-in benchmark.

| Mode | Ray tracing | SIP | FPS |
|---|---|---|---|
| DLSS Performance, 1728x1117 to 3456x2234 | off | off | 43.4 |
| DLSS Performance, 1728x1117 to 3456x2234 | off | on | 45.3, 44.2 and 45.3 (three runs) |
| DLSS Performance, 1728x1117 to 3456x2234 | on | off | 36.0 |
| Direct, 1728x1080 | off | off | 77.6 |
| Direct, 1728x1080 | on | off | 52.2 |
| Native, 3456x2234 | off | off | 36.3 |

DLSS Quality with 2x frame generation showed 76 fps (38 rendered) standing still in Story Mode.

| Ray tracing on, SIP off | Ray tracing off, SIP on |
|---|---|
| ![GTA V Enhanced with ray tracing, DLSS Performance](images/gta-v-rt.jpg) | ![GTA V Enhanced with System Integrity Protection on](images/gta-v-sip-on.jpg) |

## Marvel's Spider-Man Remastered

Direct3D 12, Very High settings, VSync off. 85 seconds of the same walk and camera turns in the Fisk Tower lobby.

| Mode | Ray tracing | SIP | FPS | Low to high |
|---|---|---|---|---|
| DLSS Performance, 1728x1120 to 3456x2234 | off | off | 43.0 | 30 to 61 |
| DLSS Performance, 1728x1120 to 3456x2234 | on | off | 32.8 | 18 to 53 |
| Direct, 1728x1080 | off | off | 55.6 | 33 to 90 |
| Direct, 1728x1080 | on | off | 41.6 | 21 to 68 |
| DLSS Performance, 1728x1120 to 3456x2234 | off | on | 49.7 and 49.3 (two runs, from another starting point: not comparable with the first row) | 24 to 73 |

![Marvel's Spider-Man Remastered, ray tracing on, 1728x1080, 36 fps](images/spider-man-rt.jpg)

## Red Dead Redemption 2

The game's built-in benchmark at 1728x1080, TAA Medium, no upscaler.

| API | FPS |
|---|---|
| Vulkan | 72.9 |
| Direct3D 12 | 70.7 |

With DLSS and an output of 1728x1080, Vulkan gave 69.5. The game has no ray tracing.

![Red Dead Redemption 2, the last pass of its benchmark in Vulkan](images/rdr2-benchmark.jpg)

## Forza Horizon 6

Direct3D 12, Medium settings, HDR. The game's built-in benchmark and its result page. SIP off, measured with a Wine and
driver build before this one.

| Mode | Ray tracing | FPS |
|---|---|---|
| Direct, 1920x1080 | off | 43 |
| Direct, 1920x1080 | Medium | 16 |
| DLSS Auto to 3456x2234 | off | 36 |
| DLSS Auto to 3456x2234, 2x frame generation | off | 53 to 55 shown |

![Forza Horizon 6, the race of its benchmark, 1920x1080](images/forza-horizon-6.jpg)

## DOOM: The Dark Ages

Vulkan, HDR. The game always uses ray tracing.

| Mode | Frame generation | FPS |
|---|---|---|
| DLSS Ultra Performance, 1152x745 to 3456x2234 | 2x | 40.7 shown (36 to 47), about 21 rendered |

320 seconds in the Village of Khalim. Counted draws are built on the GPU for this game (`KK_ICB_DRAWS`, on by default);
without them, and without frame generation, it rendered 18.1 frames per second.

![DOOM: The Dark Ages, DLSS Ultra Performance with frame generation](images/dark-ages-rt-fg.jpg)

## DOOM (2016)

| Mode | FPS |
|---|---|
| Vulkan, native 3456x2234, VSync off | 130.3 (110 to 140) |

The first level, 92 seconds of the same movement and firing.

![DOOM (2016) at native resolution](images/doom-2016.jpg)

## SIP on and off

With SIP on, Crispy runs without Apple's 4 KB page and memory-ordering support, which it replaces in software
([modes](modes.md)). In games, where the GPU is the limit, the rows above show no loss. In a synthetic test made only of
ordered memory accesses, x86_64 code ran 18% slower; ordinary integer and pointer code ran as fast.

## Measure your own

```sh
KK_RT_STATS=1 MTL_HUD_ENABLED=1 ~/Library/Crispy/crispy.sh run "/path/to/Game.exe"
```

The log then has a line with the frame count every second. Let a game finish its first run before you measure: it
compiles shaders. On battery, the numbers can halve.
