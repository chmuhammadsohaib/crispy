# Games

Tested on a MacBook Pro with M3 Max and 36 GB. Frame rates are on the [benchmarks](benchmarks.md) page.

| Game | API | Works | SIP on | Settings |
|---|---|---|---|---|
| DOOM Eternal | Vulkan | Ray tracing, HDR, DLSS | Tested | None needed |
| GTA V Enhanced | D3D12 | Ray tracing, DLSS, DLSS and FSR 3.1 frame generation | Tested | None needed; start it from its launcher |
| Marvel's Spider-Man Remastered | D3D12 | Ray tracing, DLSS | Tested | None needed |
| Red Dead Redemption 2 | Vulkan, D3D12 | Both; DLSS | Not tested | Profile included |
| DOOM: The Dark Ages | Vulkan | Ray tracing, HDR, DLSS and FSR 3.1 with frame generation | Not tested | None needed |
| DOOM (2016) | Vulkan | Everything it has | Not tested | Choose Vulkan in the game |
| Forza Horizon 6 | D3D12 | Ray tracing, HDR, DLSS with frame generation | **No** | Profile included; needs full mode |

"Tested" with SIP on means with ray tracing and frame generation off.

## For every game

- **The first run is slow.** Shaders are compiled as they appear, for some games with a long wait at the start. Compiled
  shaders are kept, so the next run is smooth. A new driver version compiles them again.
- **DLSS or FSR to the display's full resolution** looks best on a Retina display. DLSS Performance renders a quarter of
  the pixels; it doesn't make a game four times as fast, because upscaling and the rest of the frame cost the same.
- **Frame generation** adds frames you see, not frames the game computes: the controls feel like the rendered rate. It
  works best from 30 rendered frames per second up.
- **Memory:** Mac and GPU share it. With ray tracing at 3456x2234 the games here use 12 to 20 GB. Close other large
  programs.
- **Power:** play on AC. On battery, frame rates can halve.
- **HDR** is the game's own option. Crispy offers it by default.

## Per game

### DOOM: The Dark Ages

- Counted draws are built on the GPU by default here (`KK_ICB_DRAWS`): 27 instead of 18 frames per second in the same
  scene, without frame generation.
- `crispy.sh` sets the game's video mode to the display's full resolution at each start. `KK_NATIVE_MODE=0` keeps the one
  chosen in the game.
- Known problem: water and some reflective floors can be too dark.
- Switching upscalers or frame generation in the menu can take a few seconds.

### DOOM Eternal, DOOM (2016)

- The frame rate is held at the display's refresh rate with VSync on.
- DOOM (2016): the pause menu's background is black.

### GTA V Enhanced

- Runs from the Epic Games Launcher or the Rockstar Games Launcher in the same bottle. The Rockstar launcher takes about
  half a minute to start its service.
- With frame generation, choose DLSS or FSR 3.1; both run on MetalFX.

### Red Dead Redemption 2

- Vulkan is a little faster than Direct3D 12. Choose it in the game's settings (Graphics, API).
- The profile lowers Direct3D 12's cost per frame and reserves a 12 GB heap.

### Marvel's Spider-Man Remastered

- Ray-traced reflections cost about a quarter of the frame rate.

### Forza Horizon 6

- Needs [full mode](modes.md#full-mode-sip-off): it protects its code in 4 KB pieces, which macOS doesn't offer
  otherwise. The numbers here come from a build before this one.
- The first start prepares shaders for about ten minutes.

## Something doesn't work

1. Look at the log: the app shows it, and `~/Library/Logs/Crispy` keeps it.
2. Run it once more with **Verbose log** on (`WINEDEBUG=err+all,warn+module`).
3. Try **Identical output** (`KK_EXACT=1`). If a picture problem goes away, an optimization causes it; say so in the
   report.
4. In an issue, give the game and its version, the Mac and macOS version, the mode (`crispy.sh check`), the settings you
   changed and the log. **Logs of store launchers can hold login tokens: remove them first.**

Games whose anti-cheat needs a Windows kernel driver don't run. Crispy doesn't work around copy protection or anti-cheat.
