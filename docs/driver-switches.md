# Crispier's switches

Every environment variable the driver reads beyond Mesa's common ones. None is needed for normal use: `crispy.sh` and
the app set what a game needs. The driver reads them once, when the physical device (for presentation, the swapchain) is
created. Boolean switches take `1`/`true`/`yes`/`on` and `0`/`false`/`no`/`off`.

They keep the `KK_` and `MESA_KK_` prefixes of KosmicKrisp, the Mesa driver Crispier is built on.

Each entry gives its **default** (what the driver does when the variable isn't set), its **category** and who **sets it**:
the launcher (`crispy.sh`, for every run or in one of its modes), the app (from a game's settings), a game profile, or
nobody. Variables that change how shaders compile are part of the pipeline cache key, so switching them never reuses
shaders built the other way (except `KK_SAFE_MATH`).

## Device identity and capabilities

### `KK_VENDOR_ID`

GPU identity the application sees. `apple` is the real one; `nvidia`
and `amd` are presets with a matching device name and a driver version
in that vendor's format; or raw hex `vendor[:device[:driverVersion]]`.
Capabilities do not change.

- Default: `apple`. Category: correctness-compatibility.
- Set by: launcher, `nvidia` in Vulkan mode, `apple` in D3D12 and DXVK
  modes.
- Use: games that pick render paths or refuse to start by vendor.

### `KK_DRIVER_ID`

Driver identity (`driverID`, name, info, version): `nvidia`, `amd`,
`radv` or `kosmickrisp`. Applied after `KK_VENDOR_ID`, so a preset's
driver version wins.

- Default: Crispier's own. Category: correctness-compatibility.
- Set by: launcher, `nvidia` in Vulkan mode, `kosmickrisp` in D3D12 and
  DXVK modes.

### `KK_REPORT_EXTENSIONS`

Comma list of device extensions to list as supported without
implementing them. `vkCreateDevice` leaves them out with a warning.

- Default: none. Category: correctness-compatibility.
- Set by: launcher, `VK_NV_mesh_shader` for every run.
- Use: games that refuse to start without an extension they do not use.

### `KK_REPORT_FEATURES`

Comma list of core `VkPhysicalDeviceFeatures` names, or `all`, to
report as supported. `vkCreateDevice` drops enabled features the GPU
lacks.

- Default: none. Category: correctness-compatibility. Set by: nobody.
- Use: games that refuse to start without a feature they do not use.

### `KK_STRICT_FEATURES`

`1`: `vkCreateDevice` fails with `VK_ERROR_FEATURE_NOT_PRESENT`
when the application enables an unsupported feature, as the spec
requires. By default such features are turned off with a warning.

- Default: off. Category: correctness-compatibility. Set by: nobody.
- Use: conformance testing.

### `KK_HEAP_SIZE_MB`

Reports a smaller memory heap, like the dedicated memory of the GPU the
identity presents. Games size their caches to the heap, and on unified
memory all of it is system RAM.

- Default: Metal's recommended working set. Category: performance.
- Set by: game profile, 12288 for Red Dead Redemption 2.

### `KK_HEAP_BUDGET`

`1`: the reported memory budget is a constant 90 % of the heap instead
of what is free right now.

- Default: off. Category: performance.
- Set by: launcher, D3D12 mode (Forza Horizon 6 picks its texture
  streaming pool from this number).
- Kept as a switch: for Vulkan games a budget that ignores free memory
  has not been tested and may let them overcommit.

### `KK_ATOMIC64_EMULATION`

`1`: offer `shaderBufferInt64Atomics`. The atomics run through the
lock table either way; this only changes what the device reports.

- Default: off. Category: correctness-compatibility.
- Set by: launcher and app, `0` unless turned on per game.
- Use: games that need the feature. DOOM: The Dark Ages has timed the GPU out
  with it.

### `KK_QUEUE_COUNT`

Queues in the main queue family, 1 to 4.

- Default: 2. Category: correctness-compatibility.
- Set by: launcher, 4 for Vulkan games using AMD's own FSR 3.1 or
  Streamline (DLSS-G needs extra queues); 2 otherwise.

### `KK_COMPUTE_QUEUES`

`n[,m]`: compute and transfer queue families after the main one, with
n (and m) queues each (0 to 4).

- Default: `2,1`. Category: correctness-compatibility.
- Set by: launcher, `4,2` with `KK_QUEUE_COUNT=4`; `2,1` otherwise.

### `MESA_KK_EXPERIMENTAL`

Comma list (or `all`) of features that are off by default because
they change what Vulkan games see or how their shaders compile:

- `custom_border`: `VK_EXT_custom_border_color`,
  `VK_EXT_border_color_swizzle`.
- `image_view_min_lod`: `VK_EXT_image_view_min_lod`.
- `m5_optimize_e5b9g9r9`: GPU-optimized contents for that format on M5.
- `unused_attachments`: `VK_EXT_dynamic_rendering_unused_attachments`.
- `generic_as`: GENERIC acceleration structures addressed by buffer
  address (vkd3d-proton's D3D12 structures).
- `rt_maintenance1`: `VK_KHR_ray_tracing_maintenance1`.
- `rt_hits`: ray tracing hit handling as Vulkan and D3D12 count it.
- `sparse_64k`: 64 KiB sparse pages with standard block shapes (D3D12
  tiled resources tier 2).
- `geometry`: geometry shaders (emulated).
- `ssbo_align4`: `minStorageBufferOffsetAlignment` 4.
- `valve_host_mapping`: `VK_VALVE_descriptor_set_host_mapping`.

- Default: none. Category: correctness-compatibility.
- Set by: launcher, D3D12 mode: `custom_border,image_view_min_lod,
  unused_attachments,generic_as,rt_maintenance1,rt_hits,sparse_64k,
  geometry` (the launcher's `KK_D3D12_EXPERIMENTAL` replaces that
  list). game profile, Red Dead Redemption 2: the same without
  `custom_border`.

## Rendering correctness

### `KK_EXACT`

`1`: no optimization that can change output, such as Metal's own order
for subgroup float sums; also selects `KK_INDEX_ROBUSTNESS=end`.

- Default: off. Category: correctness-compatibility.
- Set by: app, `0` unless turned on per game.
- Use: rendering differences that may come from float ordering.

### `KK_INDEX_ROBUSTNESS`

How 16-bit indexed draws with robustness are checked
(`KK_WORKAROUND_13`). By default a direct draw whose range ends 2 mod 4
is unrolled only if it reads past the range, and indirect draws there are
left to Metal, which then reads the one index after the range as its
real value instead of 0. `end` unrolls those indirect draws too;
`unroll` handles every range not 4-byte aligned at both ends.

- Default: fast (as described). Category: correctness-compatibility.
- Set by: nobody.
- Use: geometry spikes from out-of-range indices.

### `KK_NO_UBO_ROBUST`, `KK_NO_SSBO_ROBUST`

`1`: uniform (or storage) buffers are compiled without bounds checks,
whatever robustness the pipeline asks for; null or empty descriptors of
that class point at a zero buffer. Out-of-range reads no longer return 0.

- Default: off. Category: performance.
- Set by: launcher, `KK_NO_UBO_ROBUST=1` in D3D12 mode.
- Kept as a switch: Vulkan applications may rely on robust buffer access.

### `KK_FAST_FLOAT_CONTROLS`

`1`: shaders that declare `SignedZeroInfNanPreserve` (every DXBC
shader from vkd3d-proton) are compiled as if they did not: no per-op
relaxed blocks, no NaN*0 select, no `precise::` transcendentals or
signed-zero min/max expansion. `NoContraction` is kept.

- Default: off. Category: performance.
- Set by: game profile, Red Dead Redemption 2.
- Use: per game, after checking the game renders correctly.

### `KK_FAST_TRANSCENDENTALS`

`1`: like `KK_FAST_FLOAT_CONTROLS`, but only fp32 transcendentals and
similar functions use Metal's fast-math versions.

- Default: off. Category: performance. Set by: nobody.
- Use: per game, as a narrower step than `KK_FAST_FLOAT_CONTROLS`.

### `KK_MUTABLE_ZERO_OFFSET`

`1`: buffer descriptors read from `VK_DESCRIPTOR_TYPE_MUTABLE_EXT`
bindings (vkd3d-proton's descriptor heap) get a constant 0 offset, so
loads do not add it at run time.

- Default: off. Category: performance.
- Set by: game profile, Red Dead Redemption 2.

### `KK_SQRT_CLAMP`

The square root of a negative value is 0 (undefined in GLSL.std.450,
NaN in Metal): `sqrt(x)` is compiled as `sqrt(max(x, 0))`, or as
`x < 0 ? 0 : sqrt(x)` where the shader keeps NaN, Inf and signed zero
(`SignedZeroInfNanPreserve`, set by vkd3d-proton on every D3D12
shader). Unit vectors rebuilt from 16-bit quantized components otherwise
give NaNs that end up as black pixels (DOOM: The Dark Ages' water and
floors).

- Default: on (`0` turns it off). Category: correctness-compatibility.
  Set by: nobody.

### `KK_SAFE_MATH`

Compile shaders in Metal's safe math mode instead of fast: `1` or
`all`, or a comma list of stages (`vertex`, `fragment`,
`compute`) and/or shader hash prefixes written `h<hex>` (see
`KK_SAFE_MATH_LOG`). Not part of the pipeline cache key: clear the
cache when changing it.

- Default: off. Category: correctness-compatibility. Set by: nobody.
- Use: per game, to fix artifacts from fast math in specific shaders.

### `KK_SPARSE_SYNC`

`1`: the CPU waits for the barrier after each sparse bind (at most
2 s), for applications that read a mapping right after updating it.
Stalls the binding thread on every bind.

- Default: off. Category: correctness-compatibility. Set by: nobody.
- Use: stale tiles after sparse remaps.

### `KK_TLAS_UPDATE_REBUILD`

`1`: top-level acceleration structure updates are full builds instead
of refits.

- Default: off. Category: correctness-compatibility. Set by: nobody.
- Use: ray traced lighting that lags behind moving objects, or GPU
  timeouts in ray tracing (tests whether refit is the cause).

### `KK_AS_NULL_INSTANCE_FIX`

`1`: inactive instances reference a small valid structure with mask 0
instead of resource ID 0.

- Default: off. Category: correctness-compatibility. Set by: nobody.
- Use: ray tracing GPU faults with inactive instances.

### `KK_AS_LAZY_POOL`

`0`: a `GENERIC` acceleration structure that Metal can't place in its
buffer's memory gets pool memory of its declared size when it is created.
By default that memory is allocated at the structure's first build or
copy, at the size Metal reports for it, and replaced by a larger one when
a later build at the same address needs more. vkd3d-proton declares
every structure as the rest of its buffer, so the declared size can be
megabytes for a structure of a few kilobytes.

- Default: on. Category: performance. Set by: nobody.
- Use: `0` to test whether a ray tracing fault comes from this path.
  `KK_RT_STATS` prints the first pooled structures with the reason
  they were not placed, and each of the first growths.

### `KK_RT_LINK_DUPLICATES`

`1`: a ray tracing pipeline's Metal pipeline is linked with one entry
per stage. By default each function object is linked once:
Metal answers handle lookups with other functions' handles when an object
is listed more than once.

- Default: off. Category: diagnostic. Set by: nobody.
- Use: reproducing wrong hit group handles.

### `KK_RT_GROUP_HANDLES`

`probed`: hit records hold the handle each intersection function has in
a pipeline of its own, in pipelines as in libraries. By default a
pipeline's records hold the handles its own Metal pipeline reports.

- Default: unset. Category: diagnostic. Set by: nobody.
- Use: telling a wrong handle lookup from a wrong function.

### `KK_RT_HANDLE_DUMP`

`1`: for the first three pipelines where an intersection function's
handle differs from the one probed alone, print every such function with
both handles (`[kk] rt-handles:`).

- Default: off. Category: diagnostic. Set by: nobody.
- Use: ray tracing with wrong materials or a rejected D3D12 state object.

### `KK_RT_DROP_TRACE`

`1`: `vkCmdTraceRaysKHR` and its indirect forms encode nothing; the
app reads back whatever its buffers held.

- Default: off. Category: diagnostic. Set by: nobody.
- Use: telling whether a GPU timeout needs the ray dispatch at all.

### `KK_CMD_ALLOCATOR_SHARE`

`1`: the command buffers of a pool share its current Metal command
allocator, also while earlier ones are still executing. macOS then now
and then miscounts the allocator's
storage and aborts the process when the allocator is released
(`_allocatedSize == 0` in `IOGPUMetalDeviceShmemPool`). By default
an allocator serves one command buffer at a time and is used again once
that one's commit has completed.

- Default: off. Category: diagnostic. Set by: nobody.
- Use: A/B runs of the allocator handling .

### `KK_RT_EMPTY_TLAS`

`1`: every top-level acceleration structure is built with no instances,
so every ray and ray query misses at once and no bottom-level structure
is traversed. Ray traced lighting is gone from the picture.

- Default: off. Category: diagnostic. Set by: nobody.
- Use: telling whether a GPU timeout needs traversal of the app's scene.

### `KK_RT_DROP_BLAS_UPDATES`

`1`: bottom-level updates in place are left out; animated meshes keep
the geometry they were built with.

- Default: off. Category: diagnostic. Set by: nobody.
- Use: telling whether a GPU timeout needs the per-frame refits.

### `KK_MFX_SANITIZE`

How NaN and Inf are taken out of MetalFX upscale inputs (float color and
motion vectors) before the upscale; MetalFX spreads them through its
history as black blotches. By default color is clamped to 0..65504, so
+Inf (HDR highlights that overflow half float) becomes the brightest
value and -Inf 0, and a pixel with a NaN in R, G or B becomes the mean of
its valid 3x3 neighbours (0 if none is). Motion vectors are clamped to
+-32768 and one with a NaN or Inf in x or y is replaced the same way.
`zero`: every NaN and Inf becomes 0 (which turns the brightest highlights
black). `0`: no sanitizing.

- Default: on (neighbours). Category: correctness-compatibility.
- Set by: nobody.
- Use: A/B of black or white specks in upscaled (DLSS/FSR) highlights.

### `KK_MFX_DIRECT_OUTPUT`

`1`: an upscale that is not sharpened is written by MetalFX straight
into the application's image instead of the scaler's own texture and a
copy, when that image is the whole output (level 0 of a plain 2D image
of the output size) and has the usage MetalFX asks of its output. The
first unsharpened upscale logs `mfx: direct output on` or `not
possible` with both usages. Sharpened upscales are unchanged (the
sharpening pass reads the scaler's texture and writes the image).

- Default: off. Category: performance. Set by: nobody.
- Use: measuring the copy of an unsharpened DLSS/FSR output.

### `MESA_KK_DISABLE_WORKAROUNDS`

`all` or a comma list of `KK_WORKAROUND_#` numbers to turn off (see
Mesa's `docs/drivers/kosmickrisp/workarounds.rst`).

- Default: none (workarounds fixed in the running macOS are off anyway).
- Category: debugging. Set by: nobody.

## Performance

### `KK_RGB9E5_ATTACHMENT`

`0`: `E5B9G9R9_UFLOAT` can only be sampled, as on NVIDIA and AMD, so
games render to the R11G11B10/RGBA16F target they pick instead. Rendered
or stored, a NaN becomes 0 (black) in E5B9G9R9, where those targets keep
it for later passes to filter out.

- Default: on (attachment and storage allowed). Category:
  correctness-compatibility. Set by: nobody.

### `KK_ICB_DRAWS`

`1`: indirect-count draws are built on the GPU into Metal indirect
command buffers in one pass, instead of one Metal draw per possible
draw. DOOM: The Dark Ages with ray tracing: 27 instead of 18 fps in the
same scene.

- Default: off. Category: performance.
- Set by: app, a per-game setting; the launcher turns it on for DOOM: The Dark Ages.

### `KK_ICB_DRAWS_MAX`

With `KK_ICB_DRAWS`: only calls of at most this many possible draws
are GPU-built.

- Default: unlimited. Category: performance. Set by: nobody.

### `KK_ICB_CHUNK_SLOTS`

With `KK_ICB_DRAWS`: slots per pooled indirect command buffer.

- Default: 8192. Category: performance. Set by: nobody.

### `KK_ICB_PREPASS`

With `KK_ICB_DRAWS`: the GPU-built draws are encoded in a compute pass
before the render pass instead of a vertex pass inside it.

- Default: off. Category: performance. Set by: nobody.
- Use: testing whether in-pass encoding causes ICB GPU timeouts.

### `KK_ICB_NO_REUSE`

With `KK_ICB_DRAWS`: indirect command buffer slots are not reused
within a command buffer.

- Default: off. Category: debugging. Set by: nobody.

### `KK_ICB_DRAW_LIMIT`

With `KK_ICB_DRAWS`: the encode drops GPU-built draws of `2^n` or
more vertex invocations (vertex or index count times instance count),
and draws whose first vertex or first instance plus its count wraps past
`2^32`, so a garbage argument record can't keep the GPU busy past
Metal's watchdog. `0` turns the checks off; `KK_EXACT=1` does too.

- Default: 32. Category: robustness. Set by: nobody.

### `KK_ICB_POOL_MB`

With `KK_ICB_DRAWS`: the memory all indirect command buffers may take
(about 700 bytes per slot; they stay resident and pooled, and every
pending command buffer holds its own). A call that would need a new one
past it takes the regular path; `KK_ICB_LOG=1` reports the peak at
exit, `KK_GPU_TIMELINE`/`KK_RT_STATS` count calls, and calls over the
pass and memory budgets, per second.

- Default: 1024. Category: robustness. Set by: nobody.

### `KK_ICB_ROBUST_CLAMP`

With `KK_ICB_DRAWS` on a `robustBufferAccess2` device: indexed calls
become GPU-built draws too, dropping out-of-range indices instead of
reading them as 0 (not conformant).

- Default: off. Category: performance. Set by: nobody.

### `KK_PRE_GFX`

`1`: the compute work draws inside a render pass need first
(predicates, unrolls) runs in a compute pass before that render encoder,
instead of ending and restarting the render encoder around it.

- Default: off. Category: performance.
- Set by: game profile, Red Dead Redemption 2.

### `KK_PRE_GFX_TESS`

`1` (needs `KK_PRE_GFX`): tessellated draws without a geometry shader
also put their tessellation compute work into that pass.

- Default: off. Category: performance.
- Set by: game profile, Red Dead Redemption 2.

### `KK_PRE_GFX_TESS_MAX`

With `KK_PRE_GFX_TESS`: most tessellated draws moved between geometry
heap resets (at least 1).

- Default: 64. Category: performance. Set by: nobody.

### `KK_PRE_GFX_TESS_HEAP_MB`

With `KK_PRE_GFX_TESS`: how much of the 128 MB geometry heap the moved
draws may take, counted at the tessellator's worst case (0 to 127; 0:
only the `KK_PRE_GFX_TESS_MAX` count).

- Default: 96. Category: performance. Set by: nobody.

### `KK_INPASS_PREDICATE`

`1`: indirect-count and conditionally rendered draws get their
arguments patched by a vertex pass in the open render pass instead of a
compute dispatch that splits it. An alternative to `KK_PRE_GFX`.

- Default: off. Category: performance. Set by: nobody.

### `KK_SPLIT_BARRIERS`

`1`: a render pass the driver ends and restarts for its own work ends
with barriers for what the restart needs instead of a full barrier.

- Default: off. Category: performance. Set by: nobody.

### `KK_MERGE_PASSES`

`1`: a rendering that ends with its render encoder open, stores every
attachment, resolves nothing and covers the whole framebuffer stays open;
a rendering that begins next with the same attachments, area and layers
and loads them all goes on in the same Metal render encoder (no store
and reload, no second render pass: about 37 us each, natively). Other
work, another rendering, a barrier that would restart the encoder within
a rendering, a timestamp or the command buffer's end close it first.
D3D12 through vkd3d-proton ends and re-begins a rendering at resource
barriers, clears and copies with the render targets unchanged.
`KK_RT_STATS` counts `merged` renderings and ends kept open that were
closed. Not for multisampled, multiview or secondary command buffer
renderings.

- Default: off. Category: performance. Set by: nobody.
- Use: games with many render passes a frame (GTA V Enhanced: 135).

### `KK_DEVICE_BARRIERS`

`1`: the full barrier that ends an encoder asks for device visibility
even after a sparse bind mapped a page at two addresses (see
`KK_BARRIER_VISIBILITY`), except render encoders that ran an occlusion
query. Without aliased memory every barrier does so anyway.

- Default: off. Category: performance.
- Set by: launcher, D3D12 mode.

### `KK_BATCH_POST_WRITES`

`1`: the writes a render encoder defers (query availability, markers)
run as one compute dispatch when it ends instead of one each.

- Default: off. Category: performance. Set by: nobody.

### `KK_BRANCHLESS_ROBUST`

`1`: robust storage and uniform buffer loads select their address
(the buffer or a zero buffer) instead of branching.

- Default: off. Category: performance. Set by: nobody.

### `KK_ROBUST_VECTOR`

`1` (implies `KK_BRANCHLESS_ROBUST`): robust loads of consecutive
components become one vector load, with a per-component fallback at the
end of the range.

- Default: off. Category: performance. Set by: nobody.

### `KK_RT_REBUILD_FRESH`

`0`: an update in place of a bottom-level structure that is done as a
build writes over the structure. By default the build goes into other
memory, so rays still going through the old structure keep a whole tree
(page faults in Marvel's Spider-Man Remastered).

- Default: on. Category: correctness-compatibility. Set by: nobody.

### `KK_RT_REFIT_LIMIT`

Refits of a bottom-level structure before an update is done as a full
build instead (0: no limit).

- Default: 8. Category: performance. Set by: nobody.

### `KK_RT_COMPACT_UPDATABLE`

`1`: updatable bottom-level structures are compacted too; by default only structures that are never updated are.

- Default: off. Category: correctness-compatibility. Set by: nobody.

### `KK_RT_REFIT_MIN_PRIMS`

Updatable bottom-level structures with fewer primitives are rebuilt
instead of refit.

- Default: 2000. Category: performance. Set by: nobody.

## Presentation

### `KK_WSI_A2R10_FIRST`

`1`: surfaces list `A2R10G10B10_UNORM` before `A2B10G10R10_UNORM`.
`A2B10G10R10` is first by default: Windows drivers offer it for
HDR10 and Streamline knows no other 10-bit swapchain format (DOOM: The
Dark Ages with HDR and DLSS-G: black menus).

- Default: off. Category: compatibility. Set by: nobody.

### `KK_FG_PRESENTER`

The display-clocked presenter for frame generation: a thread of its own
takes drawables, copies the app's frames into them and presents them
spaced evenly on display refreshes. `1`: always. `auto`: only while
the device submits frame interpolations (see
`KK_FG_PRESENTER_IDLE_MS`); frames go straight to drawables otherwise.

- Default: off. Category: quality.
- Set by: launcher, `auto` when `KK_NGX_FG=1` (DLSS-G through
  crispier-ngx; the Forza Horizon 6 profile sets `KK_NGX_FG=1`).

### `KK_FG_PRESENTER_PACE`

On: frames go out as they come, except the second frame of a pair
(frame generation presents the generated frame and the real one back to
back), which waits until the first has been on screen for half the pair
period, in whole refreshes. The presenter never shows frames slower
than the app makes them. `hold`: every frame
held for the mean gap between frames in whole refreshes, which keeps the
app at the rate the holds allow. `0`: no hold and no wait in acquire, for apps that
pace frame generation themselves.

- Default: on. Category: quality. Set by: nobody.

### `KK_FG_PRESENTER_VRR`

`1`: the second frame of a pair waits for half the pair period itself
instead of whole refreshes, for variable refresh (ProMotion) displays.

- Default: off. Category: quality. Set by: nobody.

### `KK_FG_PRESENTER_CTL`

A file with lines `pace=<1|0|hold>` and `vrr=<0|1>`, read once a
second while frames are presented: changes the pacing of a running
game, to compare. Without the file, the environment's values.

- Default: unset. Category: debugging. Set by: nobody.

### `KK_FG_PRESENTER_ORDERED`

Each copy's drawable is presented once the copy is done, in commit
order, instead of by the copy's command buffer.

- Default: on with `auto`, off with `1`. Category: quality.
- Set by: nobody.

### `KK_FG_PRESENTER_SIGNAL_DRAWABLE`

The presenter signals each drawable on a Metal 4 queue of its own
(`signalDrawable:`) right before presenting it. Once a layer has had a
drawable signalled through a Metal 4 queue (every direct present), the
Metal Performance HUD draws only into drawables signalled that way; `0`
puts the presenter's Metal 3 presents back, and the HUD vanishes while
frames are generated.

- Default: on. Category: compatibility. Set by: nobody.

### `KK_FG_PRESENTER_MTL4`

With `KK_FG_PRESENTER_SIGNAL_DRAWABLE`: the presenter's copy into each
drawable also runs on its Metal 4 queue (wait for the drawable, copy,
signal, present right away), the way the app's direct presents go out.
`0` keeps the copy in a Metal 3 completion handler with a side Metal 4
signal, which made the Metal HUD and the layer's presentation flip
between Composited and Direct with frame generation on.

- Default: on (`0` turns it off). Category: compatibility. Set by:
  driver.

### `KK_FG_PRESENTER_EARLY_PRESENT`

`1`: present waits complete when a frame is queued instead of when it
is shown, for apps that pace on them (Streamline's DLSS-G).

- Default: off. Category: quality. Set by: nobody.

### `KK_FG_PRESENTER_ACQUIRE_WAIT`

`0`: acquire hands out an image before its last copy ran.

- Default: on. Category: correctness-compatibility. Set by: nobody.
- Use: apps that present through a queue waiting on their own next
  present (Streamline's DLSS-G stalls otherwise).

### `KK_FG_PRESENTER_SAFE_REUSE`

`1`: the copy into a drawable waits until a later frame has reached
the screen (at most 100 ms), against tearing when Metal hands a drawable
back early. Lowers the frame rate considerably.

- Default: off. Category: quality. Set by: nobody.

### `KK_FG_PRESENTER_QUEUE`

Frames waiting for the presenter before acquire waits (1 to slots - 2).

- Default: 2. Category: quality. Set by: nobody.

### `KK_FG_PRESENTER_SLOTS`

Presenter textures (4 to 16).

- Default: 6. Category: quality. Set by: nobody.

### `KK_FG_PRESENTER_IMAGES`

With the presenter: at least this many swapchain images (1 to 16).

- Default: 0 (as many as the app asks for). Category: quality.
- Set by: nobody. Streamline's DLSS-G crashed with more images than it
  asked for.

### `KK_FG_PRESENTER_MIN_MS`

The refresh interval the presenter holds frames to, in milliseconds.

- Default: the main display's refresh. Category: quality.
- Set by: nobody.

### `KK_FG_PRESENTER_IDLE_MS`

With `auto`: the presenter disengages once no interpolation came for
this long.

- Default: 500. Category: quality. Set by: nobody.

### `KK_FG_PRESENTER_FREE_MS`

With `auto`: the presenter's textures are freed this long after it
disengaged.

- Default: 5000. Category: performance. Set by: nobody.

### `KK_PACE_PRESENTS`

`1`: presents are spaced evenly at the running average gap (without the
frame generation presenter).

- Default: off. Category: quality.
- Set by: app, `0` or `1` (a per-game setting, experimental).

### `KK_WSI_LAYER_COMMIT`

Where the layer's color space, EDR and pixel format changes are
committed. `main`: on the main thread, falling back to this thread
after 500 ms; a swapchain whose state equals what the main thread last
applied skips the round trip. `always`: main without that skip.
`flush`: `[CATransaction flush]` on the calling thread (enough
natively, not under Wine). `off`: on the calling thread only.

- Default: `main`. Category: correctness-compatibility.
- Set by: nobody.
- Use: HDR that shows as SDR, or stalls when the swapchain changes.

### `KK_WSI_BLIT_FIRST_QUEUE`

`1`: swapchain present blits run on the device's first queue instead of
the presenting queue, so a present from any other queue waits for all of
the first queue's work (Streamline's DLSS-G froze the picture that way).

- Default: off. Category: correctness-compatibility. Set by: nobody.
- Use: A/B of present stalls with several queues
  .

### `KK_HDR_METADATA`

HDR metadata given to macOS. `none`: no metadata, PQ shown as is up to
the display's headroom. `app`: the application's metadata (sanitized),
which makes macOS tone map its mastering range. `legacy`: the
application's values unchanged, on every call, never cleared.

- Default: `none`. Category: quality. Set by: nobody.
- Use: HDR too bright or too dark.

## Frame generation

### `KK_MFX_FG_DISOCC`

Disocclusion fix-up after MetalFX's frame interpolator. Where a surface
in the generated frame was hidden in the previous frame behind something
nearer that moves differently (road coming out from under a car the camera
follows), the interpolator's previous-frame fetch lands on the hider and
shows it twice; such pixels take the current frame along their own motion
instead. MetalFX's wrong fill comes in blocks larger than the
disocclusion, so the patch also covers pixels within a few 8x8 tiles of
busy ones that move like them, faded out at the edge. `debug` also tints
what it changed magenta. Everything runs at the depth/motion size (about
0.5 ms a generated frame at 3456x2234 on an M3 Max); the last pass writes
only the patched pixels into the app's image after the generated frame is
copied there (the whole frame through a copy when the image can't be
written by shaders). The UI and every other pixel keep MetalFX's result.

- Default: on (`0` turns it off). Category: quality. Set by: nobody.
- Use: Forza Horizon 6 DLSS-G at speed, DOOM: The Dark Ages FG
  .

### `KK_MFX_FG_DISOCC_PARAMS`

`depth,abs,rel,tiles,min`: the disocclusion test. The hider must be
nearer by more than `depth` (relative, in the depth buffer's nearness)
and move apart by more than max(`abs` depth/motion pixels, `rel` x the
longer motion). The patch spreads up to `tiles` 8x8 tiles from tiles with
at least `min` disoccluded pixels (`tiles` 0: within those tiles only;
`min` 65: disoccluded pixels only).

- Default: `0.02,4,0.25,2,12`. Category: quality. Set by: nobody.

### `KK_MFX_FG_DILATE`

`1`: the interpolator gets each pixel's motion from the nearest surface
in its 3x3 neighbourhood.

- Default: off. Category: quality. Set by: nobody.

### `KK_MFX_UI_PQ_REAL`

With the UI composited in PQ before interpolation (HDR frame generation):
the real frame with the UI is composited into a driver texture and copied
to DLSS-G's real-frame output (writing that output straight from the pass
went with GPU timeouts in DOOM: The Dark Ages). `0`: the color is copied
without the UI.

- Default: on (`0` turns it off). Category: compatibility. Set by:
  driver.

## Debugging

All of these are off unless set, and nobody in our stack sets them.

### `MESA_KK_DEBUG`

Comma list: `nir` (print NIR), `msl` (print the generated MSL),
`force_robustness` (robustness on for every shader).

### `MESA_KK_GPU_CAPTURE`, `MESA_KK_GPU_CAPTURE_DIRECTORY`

`1`: Metal capture from device creation to destruction, saved to the
directory (default: Xcode).

### `KK_ONE_METAL_QUEUE`

`1`: every Vulkan queue submits to one Metal queue, a submit at a time,
so Metal runs all queues' work in the order of the submits and no queue
waits for another on the GPU. A submit that waits for a value no submit
has signalled yet lets the others go first.

- Default: off. Category: debugging (A/B of the stall). Set by: nobody.

### `KK_SYNC_DEBUG`

`1`: on a GPU timeout or stall, the semaphore waits and signals and
what each failed command buffer recorded. `2`: also numbered commits,
pending command buffers and what each stalled queue waits on, and a
`sync-verify` line for any command buffer that completed while an event
its queue waited on before it was still below the value.

### `KK_ABORT_BACKTRACE`

`1`: the native stack of a thread that aborts, on stderr (Metal and
IOGPU end the process with an assert on some failures).

### `KK_DISPATCH_DEBUG`

Traces dispatches on the GPU and prints those started but not finished,
with their MSL, when a command buffer fails.

### `KK_ICB_DEBUG`

With `KK_ICB_DRAWS`: records which GPU-built calls finished their
vertex work (`2`: also per pass), reported on failure.

### `KK_ICB_LOG`

With `KK_ICB_DRAWS`: each kind of call that becomes GPU-built draws,
once, and calls over the limits.

### `KK_ICB_SHADOW`

With `KK_ICB_DRAWS`: calls are encoded but not executed; the regular
path draws them (separates encode-side from execution-side problems).

### `KK_BARRIER_VISIBILITY`

What barriers make visible: `0` resource alias, `1` device, `2` both. Unset: device, and resource alias from
the first time a page of memory is mapped at two addresses. Resource
alias near ray tracing work hangs the GPU .

### `KK_STAGE_ALL_BITS`

`1`: barriers between encoders pass only the stages Metal names
instead of `MTLStageAll` (bisecting GPU-built draw hangs).

### `KK_RT_STATS`

Once a second, `rt-draw` (passes, encoders, splits, unrolls, draws),
`rt-mem` (allocations, command pools, allocators) and ray tracing
counters. `KK_RT_STATS_GPU=0` leaves out the GPU timestamps. The
`rt-draw` line ends with what merging passes or discarding stores
could save, as far as the recording shows: `mergeable passes` (a pass
that loads every attachment right after a pass with the same attachments
stored them all: `adjacent` in one command buffer, `next command
buffer` of the same submit, `next submit`), `dead stores` (stored,
then cleared or left undefined by the next encoder) and the depth and
stencil part of the stores.

### `KK_GPU_TIMELINE`

Once a second, how busy the GPU and each queue was and how long
committed work waited before it started.

### `KK_SPLIT_LOG`

Each distinct call site of a render pass split, once, with its reason
(with `KK_RT_STATS`, counts per line).

### `KK_PASS_LOG`

Each kind of render pass that loads and stores every attachment because
its render area is not the whole framebuffer, once.

### `KK_UNROLL_LOG`

Each kind of unrolled draw, once, with the reason.

### `KK_RT_LOG`

First occurrence of each kind of acceleration structure build, instance
conversion counters and event commands.

### `KK_RT_WATCHDOG`

`n` (`1` means 22): every loop in ray tracing stages (with
`KK_WATCHDOG_ALL=1`, in every stage) and every 64-bit atomic lock wait
is left after 2^n rounds, and an intersection function ends a ray after
2^(n-6) candidates; each is counted. Ray dispatches also count raygen,
Metal intersect and hit/miss calls started and returned. `rt-watchdog`
lines (each second with `KK_RT_STATS`, on a GPU error, at device
destruction) show the counts, the first broken loop's shader (its SPIR-V
hash, also in the MSL) and loop index. Leaving a loop or an atomic changes
results: for diagnosis (a hang becomes a count instead of a GPU timeout).

- Default: off. Category: diagnostic. Set by: nobody.

### `KK_RT_RAY_SANITIZE`

`1`: a traced ray with a NaN or infinite origin or direction component, a
zero direction, a NaN tmin/tmax or tmin > tmax (undefined in Vulkan) runs
the miss shader without Metal's traversal; counted under
`KK_RT_WATCHDOG`.

- Default: off. Category: correctness-compatibility. Set by: nobody.

### `KK_SPARSE_DEBUG`

The Metal mapping updates sparse binds turn into.

### `KK_LOG_QUERIES`

What the application queries about the device, the identity it gets,
and what it enables at device creation.

### `KK_MFX_SIGNS`

`jx,jy,mx,my`: factors applied to the jitter and motion vector scales
given to MetalFX (default `1,1,1,1`). `tests/driver/mfxUpscaleTest` uses it
for its sweep and, with `1,1,0,0`, as its "motion vectors ignored"
control.

### `KK_MSL_ERROR_SOURCE`

`1`: on an MSL compile error, the failing source with line numbers.

### `KK_SAFE_MATH_LOG`

`1`: stage, hash and math mode of every compiled shader (the hashes
`KK_SAFE_MATH` takes).

### `KK_DUMP_MSL`

A directory: each shader's MSL is saved there as
`<stage>-<hash>.metal`.

### `KK_PACE_LOG`

When each drawable reached the screen, with its present id, and frames
the presenter dropped.

### `KK_WSI_DRAWABLE_LOG`

Once a second, how many acquired drawables were still on screen or
queued, and how many writes into them finished before the old contents
left the screen.

### `KK_FORMAT_LOG`

`1` (or any `KK_NAN_TRAP` value but 0): one line per usage an
application creates a renderable or storage `E5B9G9R9_UFLOAT` image
with (it can't hold NaN: they become 0).

### `KK_HUD_PROBE`

A directory: every `KK_HUD_PROBE_MS` (250) a presented drawable is read
back while on screen and its top-right corner, where the Metal
Performance HUD sits, is written there as `hud-NNNNN.bmp`, at most
`KK_HUD_PROBE_MAX` (4000) files. The HUD's Direct/Composited line can
then be read without a screenshot.

### `KK_FG_PRESENTER_LOG`

`1`: once a second, what the frame generation presenter did and how
long frames stayed on screen (for pairs: the first and the second frame
apart). `2`: each frame too.

### `KK_WSI_LOG`

`1`: every swapchain made and destroyed, and each acquire or present
that doesn't return `VK_SUCCESS` (a swapchain's first 16, then one a
second).

### `KK_WSI_UNSEEN_FPS`

`<n>`: a swapchain whose drawables stop reaching the screen (30 in a
row over a second came back with `presentedTime` 0: the window is
ordered out, minimized or fully covered, whatever process owns it)
presents at most n frames a second until one is shown again; a launcher's
hidden web view otherwise renders at full rate behind the game.
`KK_WSI_LOG=1` logs when the hold starts and ends. Not with the frame
generation presenter. A covered game window is held as well, so captures
and measurements of windows behind others see n frames a second.

- Default: off (0). Category: performance. Set by: nobody.
- Use: launcher runs, where a helper's hidden window presents behind the
  game.

### `KK_MFX_CTL`, `KK_WSI_UNSEEN_CTL`

Measuring aids: a file the running game re-reads, so that arms can be
compared within one session. `KK_MFX_CTL=<file>` holds
`sanitize=0|1 direct=0|1 merge=0|1` (`KK_MFX_SANITIZE` off or
neighbours, `KK_MFX_DIRECT_OUTPUT`, `KK_MERGE_PASSES`), read every 64
upscales;
`KK_WSI_UNSEEN_CTL=<file>` holds the `KK_WSI_UNSEEN_FPS` number, read
every 32 presents.
