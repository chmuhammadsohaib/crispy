# Crispier

Crispier is a Vulkan 1.4 driver for Apple Silicon on Metal 4. It is built on KosmicKrisp, the Vulkan driver in Mesa, and
adds what Windows games ask for. Its source is `upstream/mesa`: Mesa at a pinned version, a patch and new files, nearly
all under `src/kosmickrisp`.

It keeps KosmicKrisp's names inside: its variables start with `KK_` and `MESA_KK_`, and its driver ID is KosmicKrisp's.
It is a separate driver, not a release of the Mesa project, and hasn't been through Khronos conformance testing.

Crispier also has a repository of its own, for using it without Crispy: the same `upstream/mesa`, a build script that
makes only the driver, its tests, and pages on its design and on how it relates to Mesa's next versions. The two
repositories carry the same driver; a change goes into both.

## What it adds

| Area | Contents |
|---|---|
| Ray tracing | Acceleration structures, ray queries, ray tracing pipelines with any-hit, intersection and callable shaders, on Metal's hardware ray tracing |
| Sparse resources | Sparse buffers and images on Metal's placement heaps, for Direct3D 12's reserved resources |
| Upscaling and frame generation | MetalFX temporal scaling and frame interpolation for [crispier-ngx and crispier-ffx](libraries.md), recorded into the game's own command buffers |
| Presentation | HDR10 and scRGB output, presentation timed to the display while frames are generated, swapchains on any queue |
| Draw calls | Indirect-count draws built on the GPU, geometry shaders, tessellation, 16-bit index bounds |
| Queues | Several graphics and compute queues, with timeline semaphores between them |
| Shaders | 64-bit floats, emulated 64-bit atomics, NaN rules games rely on under Metal's fast math |
| Direct3D 12 | The features vkd3d-proton needs, up to shader model 6.6 |

## Use it outside Crispy

It is an ordinary Vulkan driver, for native arm64 programs too:

```sh
VK_DRIVER_FILES=~/Library/Crispy/driver/icd.d/crispier_icd.json vulkaninfo --summary
```

## How the main parts work

**Command buffers.** Metal 4 records into command buffers whose memory comes from allocators. Crispier gives each command
buffer an allocator of its own from a pool for the whole device, and takes it back when the GPU has finished.

**Barriers.** Vulkan barriers become Metal 4 stage barriers with a visibility scope. Near ray tracing they always reach
device scope: weaker ones hung the GPU in several games.

**Render passes.** Metal can't run compute work inside a render pass. Work a draw needs first, such as a predicate or the
expansion of an indirect draw, is moved ahead of the pass where that is safe, and otherwise splits it.

**Ray tracing pipelines.** Each hit group becomes functions linked into one Metal compute pipeline. The shader binding
table holds handles that a generated dispatcher looks up. Every ray dispatch has an encoder of its own.

**MetalFX.** A private use of `VK_NVX_binary_import` carries requests from the DLSS and FSR libraries in the Windows
process to the driver (`kk_mfx_channel.h` describes it). MetalFX then works directly on the game's images.

**Counted draws on the GPU.** With `KK_ICB_DRAWS=1`, a compute pass encodes the draws an indirect-count call really makes
into a Metal indirect command buffer, instead of one Metal draw per possible draw.

## Finding a problem

The [switches page](driver-switches.md) lists every variable. The first ones to know:

| Variable | Use |
|---|---|
| `KK_RT_STATS=1` | One line per second: frames, passes, splits, ray dispatches, compile time |
| `MTL_HUD_ENABLED=1` | Metal's on-screen frame rate and memory |
| `KK_EXACT=1` | All optimizations that can change output off |
| `KK_SYNC_DEBUG=1`, `2` | Names the command buffer behind a GPU error, then logs submissions too |
| `KK_RT_WATCHDOG=1` | Reports a ray dispatch that doesn't end |
| `KK_SAFE_MATH` | Metal's precise math for all or for named shaders |
| `MTL_DEBUG_LAYER=1` | Metal's validation |

Lines the driver logs start with `[kk]`; errors go to standard error, which the launcher's log includes.

A GPU error ends the game's device (`VK_ERROR_DEVICE_LOST`). After several GPU errors macOS can stay slow until a restart:
restart before you trust a measurement.
