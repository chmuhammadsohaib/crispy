/*
 * SPDX-License-Identifier: MIT
 */

/* MetalFX temporal upscaling for the private NVX channel (kk_mfx_channel.h).
 *
 * An upscale ends the open Metal encoder, encodes an MTL4FXTemporalScaler into
 * the command buffer and then writes its output into the app's image: a copy,
 * or a contrast-adaptive sharpening pass when the app asks for sharpening.
 * MetalFX only writes private textures and KosmicKrisp images live in shared
 * memory, so every scaler owns a private output texture, which is added to
 * the device residency set. Scalers are cached per render size, output size
 * and formats; when the render size changes (dynamic resolution) the scaler
 * switched to starts without history. Scalers and sharpening pipelines are
 * kept until the device is destroyed.
 *
 * A reactive mask (version 3 blocks) gets scalers of its own, made with
 * reactiveMaskTextureEnabled; without one nothing changes. The reactive
 * function generates such a mask from the frame before and after
 * transparent content, as FidelityFX's GenerateReactiveMask does. A mask
 * MetalFX can't take, or one whose generation failed, is left out and the
 * frame upscales without it.
 */

#include "kk_mfx.h"

#include "util/os_time.h"

#include "kk_cmd_buffer.h"
#include "kk_device.h"
#include "kk_image.h"
#include "kk_image_view.h"
#include "kk_mfx_channel.h"

#include "kosmickrisp/bridge/mtl_bridge.h"
#include "kosmickrisp/bridge/mtl_compiler.h"
#include "kosmickrisp/bridge/mtl_encoder.h"
#include "kosmickrisp/bridge/mtl_fx.h"

#include "util/u_debug.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* Sharpening strength steps; a pipeline is compiled per step */
#define KK_MFX_SHARPEN_STEPS 20

struct kk_mfx_scaler {
   struct list_head link;
   struct mtl_fx_temporal_scaler_desc desc;
   mtl_fx_temporal_scaler *handle;
   mtl_texture *output;
   /* The inputs without NaN/Inf, made on first use */
   mtl_texture *clean_color, *clean_motion;
   /* Once retired: the upscale count after which nothing in flight uses it,
    * and when it was retired (kk_mfx_releasable) */
   uint64_t release_after;
   int64_t retired_ns;
   /* The upscale count when it was last used */
   uint64_t last_used;
};

/* Every render size gets a scaler, about 300 MB at a 4K output, so a game that
 * changes its render size often would grow without bound. Keep the current
 * and previous ones; a retired scaler is released once this many more upscales
 * have been recorded, after any frame that used it (games keep at most a few
 * frames in flight), and the previous one also goes once it has been idle for
 * KK_MFX_IDLE_UPSCALES. Continuous dynamic resolution makes a new scaler per
 * size whatever the cache size, so a bigger cache only held more memory. */
#define KK_MFX_MAX_SCALERS 2
#define KK_MFX_RELEASE_DELAY 16
#define KK_MFX_IDLE_UPSCALES 900
/* A scaler for another output (resolution or format) goes once it has been
 * idle this long: an output change frees the old one within a few frames,
 * while a game that upscales to two outputs every frame keeps both */
#define KK_MFX_OTHER_OUTPUT_IDLE_UPSCALES 8
/* A count alone isn't enough: a game can upscale or interpolate several times a
 * frame (two contexts, split views), so a retired object also waits this long,
 * far more than any frame in flight takes */
#define KK_MFX_RELEASE_NS (500 * 1000 * 1000)

static bool
kk_mfx_releasable(uint64_t release_after, int64_t retired_ns, uint64_t count)
{
   return release_after <= count &&
          os_time_get_nano() - retired_ns >= KK_MFX_RELEASE_NS;
}

static void
kk_mfx_release_scaler(struct kk_device *dev, struct kk_mfx_scaler *scaler)
{
   kk_device_remove_heap_from_residency_set(dev, scaler->output);
   mtl_release(scaler->output);
   mtl_texture *const clean[] = {scaler->clean_color, scaler->clean_motion};
   for (unsigned i = 0; i < ARRAY_SIZE(clean); i++) {
      if (clean[i]) {
         kk_device_remove_heap_from_residency_set(dev, clean[i]);
         mtl_release(clean[i]);
      }
   }
   mtl_release(scaler->handle);
   free(scaler);
}

/* DLSS -> MetalFX factors for jitter and motion vectors. Both use render
 * pixels with +y down, and MetalFX takes both as DLSS defines them: motion
 * vectors are previous minus current position, jitter is the offset applied
 * to the projection. Measured with mfxUpscaleTest's sweep and confirmed
 * in DOOM Eternal. KK_MFX_SIGNS=jx,jy,mx,my overrides them (debugging:
 * mfxUpscaleTest's sweep, and 1,1,0,0 as its "motion vectors ignored"
 * control). */
struct kk_mfx_signs {
   float jitter_x, jitter_y, motion_x, motion_y;
};
static const struct kk_mfx_signs kk_mfx_default_signs = {1.0f, 1.0f, 1.0f, 1.0f};
static struct kk_mfx_signs kk_mfx_signs;

/* Contrast-adaptive sharpening, after AMD's CAS idea: a 5-tap cross whose
 * negative lobes shrink where the neighbourhood already has high contrast or
 * is near clipping. The amount is computed on x / (1 + x) so HDR highlights
 * don't sharpen to ringing. SHARPNESS (0..1) is baked in per pipeline. */
static const char kk_mfx_sharpen_source[] =
   "#include <metal_stdlib>\n"
   "using namespace metal;\n"
   "static float3 kk_texel(texture2d<float, access::read> t, int2 p, int2 hi)\n"
   "{\n"
   "   return t.read(uint2(clamp(p, int2(0), hi))).rgb;\n"
   "}\n"
   "kernel void kk_mfx_sharpen(texture2d<float, access::read> src [[texture(0)]],\n"
   "                           texture2d<float, access::write> dst [[texture(1)]],\n"
   "                           uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   const int2 hi = int2(src.get_width(), src.get_height()) - 1;\n"
   "   if (gid.x > uint(hi.x) || gid.y > uint(hi.y))\n"
   "      return;\n"
   "   const int2 p = int2(gid);\n"
   "   const float3 n = kk_texel(src, p + int2(0, -1), hi);\n"
   "   const float3 w = kk_texel(src, p + int2(-1, 0), hi);\n"
   "   const float4 c4 = src.read(gid);\n"
   "   const float3 c = c4.rgb;\n"
   "   const float3 e = kk_texel(src, p + int2(1, 0), hi);\n"
   "   const float3 s = kk_texel(src, p + int2(0, 1), hi);\n"
   "   const float3 tn = n / (1.0 + n), tw = w / (1.0 + w), tc = c / (1.0 + c);\n"
   "   const float3 te = e / (1.0 + e), ts = s / (1.0 + s);\n"
   "   const float3 lo = min(min(min(tn, tw), min(te, ts)), tc);\n"
   "   const float3 up = max(max(max(tn, tw), max(te, ts)), tc);\n"
   "   const float3 amount = sqrt(saturate(min(lo, 1.0 - up) / max(up, 1e-5)));\n"
   "   const float3 lobe = amount * (-1.0 / mix(8.0, 5.0, SHARPNESS));\n"
   "   const float3 result = (lobe * (n + w + e + s) + c) / (1.0 + 4.0 * lobe);\n"
   "   dst.write(float4(max(result, 0.0), c4.a), uint2(OUTPUT_X, OUTPUT_Y) + gid);\n"
   "}\n";

/* Reactive mask generation, FidelityFX's formula: the per-pixel change that
 * transparent content made, optionally tonemapped first and thresholded.
 * Flags are enum kk_mfx_reactive_flags. */
struct kk_mfx_reactive_constants {
   uint32_t width, height;
   float scale, threshold, binary_value;
   uint32_t flags;
};

static const char kk_mfx_reactive_source[] =
   "#include <metal_stdlib>\n"
   "using namespace metal;\n"
   "struct constants {\n"
   "   uint2 size;\n"
   "   float scale, threshold, binary_value;\n"
   "   uint flags;\n"
   "};\n"
   "static float3 kk_tonemap(float3 c)\n"
   "{\n"
   "   return c / (max(max(0.0, c.r), max(c.g, c.b)) + 1.0);\n"
   "}\n"
   "static float3 kk_inverse_tonemap(float3 c)\n"
   "{\n"
   "   return c / max(1e-3, 1.0 - max(c.r, max(c.g, c.b)));\n"
   "}\n"
   "kernel void kk_mfx_reactive(texture2d<float, access::read> opaque [[texture(0)]],\n"
   "                            texture2d<float, access::read> color [[texture(1)]],\n"
   "                            texture2d<float, access::write> mask [[texture(2)]],\n"
   "                            constant constants &c [[buffer(0)]],\n"
   "                            uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   if (any(gid >= c.size))\n"
   "      return;\n"
   "   float3 before = opaque.read(gid).rgb, after = color.read(gid).rgb;\n"
   "   if (c.flags & 1u) {\n"
   "      before = kk_tonemap(before);\n"
   "      after = kk_tonemap(after);\n"
   "   }\n"
   "   if (c.flags & 2u) {\n"
   "      before = kk_inverse_tonemap(before);\n"
   "      after = kk_inverse_tonemap(after);\n"
   "   }\n"
   "   const float3 delta = abs(after - before);\n"
   "   float value = (c.flags & 8u) ? max(delta.x, max(delta.y, delta.z))\n"
   "                                : length(delta);\n"
   "   value *= c.scale;\n"
   "   if (c.flags & 4u)\n"
   "      value = value < c.threshold ? 0.0 : c.binary_value;\n"
   "   mask.write(float4(value), gid);\n"
   "}\n";

/* Upscale input sanitizing: a copy of a float input without NaN or Inf,
 * which MetalFX gets instead. MetalFX's temporal scaler carries a NaN in
 * motion (or color) into its history, where it spreads as black blotches the
 * larger the upscale: DOOM: The Dark Ages' wet surfaces with DLSS or FSR,
 * worst at Ultra Performance. The game's own TAA and NVIDIA's DLSS tolerate
 * them.
 *
 * Values are clamped (color to 0..65504, motion to +-32768), so a color Inf
 * becomes the brightest value: in HDR input the brightest highlights (a
 * reflection of the sky on water) overflow half float to +Inf, and as 0 they
 * were black specks right where the image is whitest, which MetalFX then
 * accumulated and sharpened. A pixel with a NaN in a channel MetalFX uses
 * (RGB, or the vector) has no value at all, so it becomes the mean of the
 * valid pixels around it, all channels together (no colour fringes); 0 when
 * none is valid. A motion vector with an Inf points nowhere, so it is
 * replaced the same way: motion is smooth across a surface, and a vector at
 * the clamp would throw away (or, clamped to the edge, misplace) that
 * pixel's history. KK_MFX_SANITIZE=zero turns NaN and Inf into 0 as before,
 * 0 turns the pass off. */
/* kk_mfx_sanitize_constants::flags */
enum {
   KK_MFX_SANITIZE_FLAG_NEIGHBOURS = 1u << 0,
   KK_MFX_SANITIZE_FLAG_INF_INVALID = 1u << 1,
};

struct kk_mfx_sanitize_constants {
   uint32_t width, height;
   uint32_t x, y;
   float lo, hi;
   /* Channels whose NaN (or Inf) invalidates the pixel */
   uint32_t channels;
   uint32_t flags;
};

/* KK_MFX_INTERPOLATE_UI_PQ: the game's premultiplied, sRGB-encoded UI layer
 * brought to PQ (HDR10) at c.nits, for MetalFX to put over the generated
 * frame (still premultiplied: rgb = PQ(ui) * alpha), and, with c.real, the
 * real frame: the HUD-less color with that UI over it */
struct kk_mfx_ui_pq_constants {
   uint32_t width, height;
   uint32_t color_x, color_y;
   uint32_t real_x, real_y;
   float scale; /* nits / 10000 */
   uint32_t real;
};

static const char kk_mfx_ui_pq_source[] =
   "#include <metal_stdlib>\n"
   "using namespace metal;\n"
   "struct constants {\n"
   "   uint2 size;\n"
   "   uint2 color_origin;\n"
   "   uint2 real_origin;\n"
   "   float scale;\n"
   "   uint real;\n"
   "};\n"
   "static float3 srgb_to_linear(float3 v)\n"
   "{\n"
   "   return select(pow((v + 0.055) / 1.055, 2.4), v / 12.92, v <= 0.04045);\n"
   "}\n"
   "static float3 pq(float3 l)\n"
   "{\n"
   "   const float m1 = 0.1593017578125, m2 = 78.84375;\n"
   "   const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;\n"
   "   const float3 p = pow(clamp(l, 0.0, 1.0), m1);\n"
   "   return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);\n"
   "}\n"
   "kernel void kk_mfx_ui_pq(texture2d<float, access::read> ui [[texture(0)]],\n"
   "                         texture2d<float, access::read> color [[texture(1)]],\n"
   "                         texture2d<float, access::write> ui_pq [[texture(2)]],\n"
   "                         texture2d<float, access::write> real [[texture(3)]],\n"
   "                         constant constants &c [[buffer(0)]],\n"
   "                         uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   if (any(gid >= c.size))\n"
   "      return;\n"
   "   const float4 u = clamp(ui.read(gid), 0.0, 1.0);\n"
   "   const float3 straight = u.a > 0.0 ? min(u.rgb / u.a, 1.0) : float3(0.0);\n"
   "   const float3 p = pq(srgb_to_linear(straight) * c.scale) * u.a;\n"
   "   ui_pq.write(float4(p, u.a), gid);\n"
   "   if (c.real) {\n"
   "      const float4 s = color.read(c.color_origin + gid);\n"
   "      real.write(float4(s.rgb * (1.0 - u.a) + p, 1.0), c.real_origin + gid);\n"
   "   }\n"
   "}\n";

static const char kk_mfx_sanitize_source[] =
   "#include <metal_stdlib>\n"
   "using namespace metal;\n"
   "struct constants {\n"
   "   uint2 size;\n"
   "   uint2 origin;\n"
   "   float lo, hi;\n"
   "   uint channels;\n"
   "   uint flags;\n"
   "};\n"
   "static bool invalid(float4 v, constant constants &c)\n"
   "{\n"
   "   const bool4 bad = (c.flags & 2u) ? !isfinite(v) : isnan(v);\n"
   "   return any(bad && uint4(0, 1, 2, 3) < c.channels);\n"
   "}\n"
   "kernel void kk_mfx_sanitize(texture2d<float, access::read> src [[texture(0)]],\n"
   "                            texture2d<float, access::write> dst [[texture(1)]],\n"
   "                            constant constants &c [[buffer(0)]],\n"
   "                            uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   if (any(gid >= c.size))\n"
   "      return;\n"
   "   float4 v = src.read(c.origin + gid);\n"
   "   if (!(c.flags & 1u)) {\n"
   "      v = select(v, float4(0.0), isnan(v) || isinf(v));\n"
   "   } else if (invalid(v, c)) {\n"
   "      float4 sum = float4(0.0);\n"
   "      float count = 0.0;\n"
   "      for (int dy = -1; dy <= 1; dy++) {\n"
   "         for (int dx = -1; dx <= 1; dx++) {\n"
   "            const int2 p = int2(gid) + int2(dx, dy);\n"
   "            if ((dx == 0 && dy == 0) || any(p < 0) || any(p >= int2(c.size)))\n"
   "               continue;\n"
   "            const float4 n = src.read(c.origin + uint2(p));\n"
   "            if (!invalid(n, c)) {\n"
   "               sum += clamp(select(n, float4(0.0), isnan(n)), c.lo, c.hi);\n"
   "               count += 1.0;\n"
   "            }\n"
   "         }\n"
   "      }\n"
   "      v = count > 0.0 ? sum / count : float4(0.0);\n"
   "   } else {\n"
   "      v = select(v, float4(0.0), isnan(v));\n"
   "   }\n"
   "   dst.write(clamp(v, c.lo, c.hi), gid);\n"
   "}\n";

/* Frame generation fix-ups around MetalFX's interpolator:
 *
 * KK_MFX_FG_DISOCC (on by default; =0 off, "debug" tints what it changed
 * magenta) fixes
 * disocclusions. The interpolator fetches each generated pixel from both
 * frames along that pixel's motion; where its surface was hidden in the
 * previous frame (road coming out from under a car the camera follows), the
 * previous-frame fetch lands on the hider and the generated frame shows it
 * twice (Forza Horizon 6 at speed: the car's bumper doubled onto the road).
 * Depth alone can't tell such neighbours apart (a car is a few percent nearer
 * than the road under it), so the pass also uses motion: the current frame is
 * splatted, nearest first, to where each pixel was halfway (what the generated
 * frame shows); the current pixel whose motion brings it to a generated
 * pixel's surface is found by following the motion back, and what covered
 * that surface in the previous frame likewise. A generated pixel whose surface
 * was covered in the previous frame by something nearer that moves
 * differently takes the current frame's color along its own motion. The
 * interpolator's wrong fill comes in blocks larger than the disocclusion, so
 * 8x8 depth/motion pixel tiles count the disocclusions and the patch also
 * covers pixels within a few tiles of busy ones that move like them (the road
 * around the band), faded out at the edge. Everything else, and the UI, keeps
 * the interpolator's result. All of it runs at the depth/motion size, in the
 * compute encoder that copies the generated frame to the app; the last pass
 * writes only the patched pixels into the app's image after that copy (or,
 * when the image can't be written by shaders, the whole frame into a copy).
 * KK_MFX_FG_DISOCC_PARAMS=depth,abs,rel,tiles,min tunes the test: nearer by
 * more than depth (relative nearness, default 0.02) and motion apart by more
 * than max(abs input pixels, rel x the longer motion) (defaults 4, 0.25); the
 * patch spreads up to tiles tiles (default 2) from tiles with at least min of
 * their 64 pixels disoccluded (default 12).
 *
 * KK_MFX_FG_DILATE=1 hands the interpolator each pixel's motion from the
 * nearest surface in its 3x3 neighbourhood (foreground motion over edges). */
struct kk_mfx_fg_constants {
   uint32_t in_width, in_height;
   uint32_t out_width, out_height;
   uint32_t color_x, color_y;
   float mv_scale_x, mv_scale_y;
   float out_per_in_x, out_per_in_y;
   float t;
   uint32_t flags; /* KK_MFX_FG_* */
   float depth_eps;
   float motion_abs, motion_rel;
   float ui_threshold;
   uint32_t tile_count_x, tile_count_y;
   uint32_t dilate;
   float active_min;
   uint64_t keys; /* GPU address */
   uint32_t out_x, out_y;
};

/* Depth/motion pixels per side of a fix-up tile (FG_TILE in the source) */
#define KK_MFX_FG_TILE 8

#define KK_MFX_FG_REVERSED (1u << 0)
#define KK_MFX_FG_UI_COMPOSITED (1u << 1)
#define KK_MFX_FG_UI_SEPARATE (1u << 2)
#define KK_MFX_FG_DEBUG (1u << 3)
#define KK_MFX_FG_COPY (1u << 4)

enum kk_mfx_fg_pass {
   KK_MFX_FG_CLEAR,
   KK_MFX_FG_SPLAT,
   KK_MFX_FG_CLASSIFY,
   KK_MFX_FG_TILES,
   KK_MFX_FG_FIX,
   KK_MFX_FG_DILATE,
};
static const char *const kk_mfx_fg_functions[KK_MFX_FG_PASSES] = {
   "kk_fg_clear", "kk_fg_splat", "kk_fg_classify",
   "kk_fg_tiles", "kk_fg_fix",   "kk_fg_dilate",
};
/* Textures the largest pass binds */
#define KK_MFX_FG_TEXTURES 6

static struct {
   bool disocc, debug, dilate;
   float depth_eps, motion_abs, motion_rel;
   unsigned dilate_tiles, active_min;
} kk_mfx_fg_config;

static const char kk_mfx_fg_source[] =
   "#include <metal_stdlib>\n"
   "using namespace metal;\n"
   "struct constants {\n"
   "   uint2 in_size;\n"
   "   uint2 out_size;\n"
   "   uint2 color_origin;\n"
   "   float2 mv_scale;\n"
   "   float2 out_per_in;\n"
   "   float t;\n"
   "   uint flags;\n"
   "   float depth_eps;\n"
   "   float motion_abs;\n"
   "   float motion_rel;\n"
   "   float ui_threshold;\n"
   "   uint2 tile_count;\n"
   "   uint dilate;\n"
   "   float active_min;\n"
   "   /* The halfway splat's nearness keys, in_size */\n"
   "   device atomic_uint *keys;\n"
   "   /* Where the fixed pixels go in out */\n"
   "   uint2 out_origin;\n"
   "};\n"
   "#define FG_TILE 8u\n"
   "#define FG_REVERSED 1u\n"
   "#define FG_UI_COMPOSITED 2u\n"
   "#define FG_UI_SEPARATE 4u\n"
   "#define FG_DEBUG 8u\n"
   "#define FG_COPY 16u\n"
   "#if KK_DEPTH_COLOR\n"
   "typedef texture2d<float, access::read> depth_tex;\n"
   "static float depth_at(depth_tex d, uint2 p) { return d.read(p).x; }\n"
   "#else\n"
   "typedef depth2d<float, access::read> depth_tex;\n"
   "static float depth_at(depth_tex d, uint2 p) { return d.read(p); }\n"
   "#endif\n"
   "/* Nearness: larger is nearer whatever the depth convention; 0 is empty */\n"
   "static uint depth_key(float d, uint flags)\n"
   "{\n"
   "   float n = clamp((flags & FG_REVERSED) ? d : 1.0 - d, 0.0, 1.0);\n"
   "   n = isnan(n) ? 0.0 : n;\n"
   "   return max(as_type<uint>(n), 1u);\n"
   "}\n"
   "/* Input pixels from the current to the previous position */\n"
   "static float2 motion_at(texture2d<float, access::read> m, uint2 p, float2 scale)\n"
   "{\n"
   "   float2 v = m.read(p).xy * scale;\n"
   "   v = select(v, float2(0.0), isnan(v) || isinf(v));\n"
   "   return clamp(v, -16384.0, 16384.0);\n"
   "}\n"
   "static uint pack_motion(float2 m) { return as_type<uint>(half2(m)); }\n"
   "static float2 unpack_motion(uint v) { return float2(as_type<half2>(v)); }\n"
   "static bool inside(int2 p, int2 size) { return all(p >= 0) && all(p < size); }\n"
   "\n"
   "static uint key_index(uint2 p, uint2 size) { return p.y * size.x + p.x; }\n"
   "/* Plain loads and stores outside the splat (passes apart, cached) */\n"
   "static uint read_key(constant constants &c, uint2 p)\n"
   "{\n"
   "   return ((device const uint *)c.keys)[key_index(p, c.in_size)];\n"
   "}\n"
   "static void clear_keys(constant constants &c, uint2 p)\n"
   "{\n"
   "   ((device uint *)c.keys)[key_index(p, c.in_size)] = 0u;\n"
   "}\n"
   "\n"
   "kernel void kk_fg_clear(constant constants &c [[buffer(0)]],\n"
   "                        uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   if (all(gid < c.in_size))\n"
   "      clear_keys(c, gid);\n"
   "}\n"
   "\n"
   "/* Every current pixel lands where it was halfway to the previous frame; the\n"
   " * nearest one wins each pixel. The key holds its nearness (14 bits: the\n"
   " * exponent and 7 mantissa bits, to pick the nearest) over where it came\n"
   " * from (9 bits a side, -255..255 pixels; a farther move doesn't splat); dm\n"
   " * keeps every pixel's full nearness and motion. */\n"
   "kernel void kk_fg_splat(depth_tex depth [[texture(0)]],\n"
   "                        texture2d<float, access::read> motion [[texture(1)]],\n"
   "                        texture2d<uint, access::write> dm [[texture(2)]],\n"
   "                        constant constants &c [[buffer(0)]],\n"
   "                        uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   if (any(gid >= c.in_size))\n"
   "      return;\n"
   "   const uint key = depth_key(depth_at(depth, gid), c.flags);\n"
   "   const float2 m = motion_at(motion, gid, c.mv_scale);\n"
   "   dm.write(uint4(key, pack_motion(m), 0u, 0u), gid);\n"
   "   const int2 mid = int2(floor(float2(gid) + 0.5 + c.t * m));\n"
   "   const int2 d = mid - int2(gid);\n"
   "   if (inside(mid, int2(c.in_size)) && all(abs(d) <= 255)) {\n"
   "      const uint v = (min(key >> 16, 0x3fffu) << 18) | (uint(d.x + 256) << 9) |\n"
   "                     uint(d.y + 256);\n"
   "      atomic_fetch_max_explicit(&c.keys[key_index(uint2(mid), c.in_size)], v,\n"
   "                                memory_order_relaxed);\n"
   "   }\n"
   "}\n"
   "\n"
   "/* What covers p halfway: p's own winner, else (a gap the splat left) the\n"
   " * nearest around it, as its full nearness and motion */\n"
   "static bool splat_at(constant constants &c, texture2d<uint, access::read> dm,\n"
   "                     int2 p, int2 size, thread uint &key, thread float2 &m)\n"
   "{\n"
   "   int2 best = clamp(p, int2(0), size - 1);\n"
   "   uint v = read_key(c, uint2(best));\n"
   "   if (v == 0u) {\n"
   "      for (int dy = -1; dy <= 1; dy++) {\n"
   "         for (int dx = -1; dx <= 1; dx++) {\n"
   "            const int2 q = clamp(p + int2(dx, dy), int2(0), size - 1);\n"
   "            const uint k = read_key(c, uint2(q));\n"
   "            if (k > v) {\n"
   "               v = k;\n"
   "               best = q;\n"
   "            }\n"
   "         }\n"
   "      }\n"
   "   }\n"
   "   if (v == 0u)\n"
   "      return false;\n"
   "   const int2 from = best - int2(int((v >> 9) & 511u) - 256, int(v & 511u) - 256);\n"
   "   const uint2 w = dm.read(uint2(clamp(from, int2(0), size - 1))).xy;\n"
   "   key = w.x;\n"
   "   m = unpack_motion(w.y);\n"
   "   return true;\n"
   "}\n"
   "\n"
   "#define CLS_DISOCC 1u\n"
   "#define CLS_CURRENT 2u\n"
   "#define CLS_OWN 4u\n"
   "/* Per depth/motion pixel of the generated frame: the surface it shows (the\n"
   " * halfway splat's winner, its motion in xy), whether that surface was\n"
   " * hidden in the previous frame behind something nearer that moves\n"
   " * differently (CLS_DISOCC), and whether the current frame has the same\n"
   " * surface along that motion (CLS_CURRENT; CLS_OWN: gone off the screen by\n"
   " * the current frame, so its own pixel stands in). Each 8x8 tile also sums\n"
   " * the patchable disocclusions and their motion into tiles,\n"
   " * which the tiles pass spreads to their neighbours. */\n"
   "kernel void kk_fg_classify(texture2d<uint, access::read> dm [[texture(0)]],\n"
   "                           texture2d<float, access::write> cls [[texture(1)]],\n"
   "                           texture2d<float, access::write> tiles [[texture(2)]],\n"
   "                           constant constants &c [[buffer(0)]],\n"
   "                           uint2 gid [[thread_position_in_grid]],\n"
   "                           uint2 group [[threadgroup_position_in_grid]],\n"
   "                           uint2 tid [[thread_position_in_threadgroup]])\n"
   "{\n"
   "   float3 sum = float3(0.0);\n"
   "   if (all(gid < c.in_size)) {\n"
   "      const int2 size = int2(c.in_size);\n"
   "      const float2 r = float2(gid) + 0.5;\n"
   "      uint ks, kp;\n"
   "      float2 ms, mp;\n"
   "      /* Nothing in the current frame lands here halfway (the surface left\n"
   "       * the screen or went behind something by then, or the splat spread\n"
   "       * thin where the surface grows): its own motion is the first guess */\n"
   "      const bool hole =\n"
   "         !splat_at(c, dm, int2(gid), size, ks, ms);\n"
   "      if (hole) {\n"
   "         const uint2 own = dm.read(gid).xy;\n"
   "         ks = own.x;\n"
   "         ms = unpack_motion(own.y);\n"
   "      }\n"
   "      /* Where the surface is in the current frame: the splat's winner, or\n"
   "       * for a hole the current pixel whose own motion brings it here\n"
   "       * halfway, found by following the motion back and kept if that\n"
   "       * settled */\n"
   "      float2 m = ms;\n"
   "      for (int i = 0; i < (hole ? 2 : 0); i++) {\n"
   "         const float2 p = r - c.t * m;\n"
   "         m = unpack_motion(\n"
   "            dm.read(uint2(clamp(int2(floor(p)), int2(0), size - 1))).y);\n"
   "      }\n"
   "      const float2 src = r - c.t * m;\n"
   "      const uint2 at = uint2(clamp(int2(floor(src)), int2(0), size - 1));\n"
   "      const uint2 va = dm.read(at).xy;\n"
   "      const float na = as_type<float>(va.x);\n"
   "      const float2 ma = unpack_motion(va.y);\n"
   "      const bool settled = !hole ||\n"
   "                           (all(src >= 0.0) && all(src < float2(size)) &&\n"
   "                            c.t * distance(ma, m) <= 1.0 + 0.05 * length(m));\n"
   "      float ns = as_type<float>(ks);\n"
   "      if (hole && settled) {\n"
   "         ms = m;\n"
   "         ns = na;\n"
   "      }\n"
   "      uint flags = 0u;\n"
   "      /* What covered the surface in the previous frame: the nearer of the\n"
   "       * current pixel there (a hider that stays put, like the car the\n"
   "       * camera follows) and the current pixel whose motion brings it there\n"
   "       * (found as above) */\n"
   "      const float2 p0 = r + (1.0 - c.t) * ms;\n"
   "      if (all(p0 >= 0.0) && all(p0 < float2(size))) {\n"
   "         const uint2 d0 = uint2(p0);\n"
   "         const uint2 v0 = dm.read(d0).xy;\n"
   "         kp = v0.x;\n"
   "         mp = unpack_motion(v0.y);\n"
   "         float2 hm = mp;\n"
   "         for (int i = 0; i < 2; i++) {\n"
   "            const float2 h = p0 - hm;\n"
   "            hm = unpack_motion(\n"
   "               dm.read(uint2(clamp(int2(floor(h)), int2(0), size - 1))).y);\n"
   "         }\n"
   "         const uint2 hq = uint2(clamp(int2(floor(p0 - hm)), int2(0), size - 1));\n"
   "         const uint2 vh = dm.read(hq).xy;\n"
   "         const float2 mh = unpack_motion(vh.y);\n"
   "         if (distance(mh, hm) <= 1.0 + 0.05 * length(hm)) {\n"
   "            const uint kh = vh.x;\n"
   "            if (kh > kp) {\n"
   "               kp = kh;\n"
   "               mp = mh;\n"
   "            }\n"
   "         }\n"
   "         const float np = as_type<float>(kp);\n"
   "         const float limit =\n"
   "            max(c.motion_abs, c.motion_rel * max(length(ms), length(mp)));\n"
   "         if (np > ns * (1.0 + c.depth_eps) && distance(mp, ms) > limit)\n"
   "            flags |= CLS_DISOCC;\n"
   "      }\n"
   "      /* The current frame has it: the search settled, on the halfway\n"
   "       * winner's surface (thin or noisy geometry such as foliage can leave\n"
   "       * it on something else). A hole whose search didn't settle (gone off\n"
   "       * the screen by the current frame) takes the current frame's own\n"
   "       * pixel here rather than an edge smeared across. */\n"
   "      const float limit =\n"
   "         max(c.motion_abs, c.motion_rel * max(length(ms), length(ma)));\n"
   "      if (hole && !settled)\n"
   "         flags |= CLS_CURRENT | CLS_OWN;\n"
   "      else if (settled && (hole || (abs(na - ns) <= ns * c.depth_eps &&\n"
   "                                    distance(ma, ms) <= limit)))\n"
   "         flags |= CLS_CURRENT;\n"
   "      cls.write(float4(ms, float(flags), 0.0), gid);\n"
   "      if (flags == (CLS_DISOCC | CLS_CURRENT) ||\n"
   "          flags == (CLS_DISOCC | CLS_CURRENT | CLS_OWN))\n"
   "         sum = float3(1.0, ms);\n"
   "   }\n"
   "   /* 32x8 threadgroups, a SIMD group per row: each row's 8-pixel tile\n"
   "    * segments, then the 8 rows */\n"
   "   threadgroup float3 part[8][4];\n"
   "   sum += simd_shuffle_xor(sum, 1);\n"
   "   sum += simd_shuffle_xor(sum, 2);\n"
   "   sum += simd_shuffle_xor(sum, 4);\n"
   "   if ((tid.x & 7u) == 0u)\n"
   "      part[tid.y][tid.x >> 3] = sum;\n"
   "   threadgroup_barrier(mem_flags::mem_threadgroup);\n"
   "   if (tid.y == 0u && tid.x < 4u) {\n"
   "      float3 t = float3(0.0);\n"
   "      for (uint row = 0u; row < 8u; row++)\n"
   "         t += part[row][tid.x];\n"
   "      const uint2 tile = uint2(group.x * 4u + tid.x, group.y);\n"
   "      if (all(tile < c.tile_count))\n"
   "         tiles.write(float4(t, 0.0), tile);\n"
   "   }\n"
   "}\n"
   "\n"
   "/* Each tile: 1 when a tile within dilate tiles has at least active_min\n"
   " * patchable disocclusions (MetalFX's wrong fill comes in blocks larger than\n"
   " * the disocclusion itself), with those disocclusions' mean motion, and\n"
   " * whether its own 3x3 has any (w) */\n"
   "kernel void kk_fg_tiles(texture2d<float, access::read> tiles [[texture(0)]],\n"
   "                        texture2d<float, access::write> spread [[texture(1)]],\n"
   "                        constant constants &c [[buffer(0)]],\n"
   "                        uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   if (any(gid >= c.tile_count))\n"
   "      return;\n"
   "   const int2 size = int2(c.tile_count);\n"
   "   const int d = int(c.dilate);\n"
   "   float n = 0.0;\n"
   "   float2 m = float2(0.0);\n"
   "   bool any_here = false;\n"
   "   for (int dy = -d; dy <= d; dy++) {\n"
   "      for (int dx = -d; dx <= d; dx++) {\n"
   "         const int2 q = int2(gid) + int2(dx, dy);\n"
   "         if (!inside(q, size))\n"
   "            continue;\n"
   "         const float4 s = tiles.read(uint2(q));\n"
   "         if (s.x >= c.active_min) {\n"
   "            n += s.x;\n"
   "            m += s.yz;\n"
   "         }\n"
   "         any_here = any_here || (abs(dx) <= 1 && abs(dy) <= 1 && s.x > 0.0);\n"
   "      }\n"
   "   }\n"
   "   spread.write(float4(n > 0.0 ? 1.0 : 0.0, n > 0.0 ? m / n : float2(0.0),\n"
   "                       any_here ? 1.0 : 0.0), gid);\n"
   "}\n"
   "\n"
   "/* The patch: a disocclusion, or a pixel near enough to many that moves like\n"
   " * them (faded out at the dilated tiles' edge), takes the current frame along\n"
   " * its own motion where the current frame has the same surface there. The\n"
   " * interpolator's result stays everywhere else, and under the UI. One thread\n"
   " * per depth/motion pixel does the output pixels it covers and clears its\n"
   " * splat key for the next frame. Writes only the patched pixels into out\n"
   " * (the app's image, after the generated frame was copied there), or with\n"
   " * FG_COPY every pixel (into a texture of the driver's). */\n"
   "kernel void kk_fg_fix(texture2d<float, access::read> generated [[texture(0)]],\n"
   "                      texture2d<float, access::sample> color [[texture(1)]],\n"
   "                      texture2d<float, access::read> ui [[texture(2)]],\n"
   "                      texture2d<float, access::read> cls [[texture(3)]],\n"
   "                      texture2d<float, access::sample> spread [[texture(4)]],\n"
   "                      texture2d<float, access::write> out [[texture(5)]],\n"
   "                      constant constants &c [[buffer(0)]],\n"
   "                      uint2 q [[thread_position_in_grid]])\n"
   "{\n"
   "   if (any(q >= c.in_size))\n"
   "      return;\n"
   "   clear_keys(c, q);\n"
   "   /* The output pixels whose centres fall in this depth/motion pixel */\n"
   "   const uint2 o0 = uint2(max(ceil(float2(q) * c.out_per_in - 0.5), 0.0));\n"
   "   const uint2 o1 = min(uint2(max(ceil(float2(q + 1u) * c.out_per_in - 0.5), 0.0)),\n"
   "                        c.out_size);\n"
   "   const bool copy = (c.flags & FG_COPY) != 0u;\n"
   "   constexpr sampler tile_sampler(coord::normalized, filter::linear,\n"
   "                                  address::clamp_to_edge);\n"
   "   const float2 tile_scale = 1.0 / (float(FG_TILE) * float2(c.tile_count));\n"
   "   const float4 sq = spread.sample(tile_sampler, (float2(q) + 0.5) * tile_scale);\n"
   "   float2 ms = float2(0.0);\n"
   "   uint flags = 0u;\n"
   "   if (sq.x > 0.0 || sq.w > 0.0) {\n"
   "      const float4 k = cls.read(q);\n"
   "      ms = k.xy;\n"
   "      flags = uint(k.z);\n"
   "   }\n"
   "   /* A surface gone off the screen by the current frame next to such a\n"
   "    * disocclusion is one too (the interpolator's wrong fill comes in\n"
   "    * blocks; its test can stop a few pixels short) */\n"
   "   if ((flags & (CLS_CURRENT | CLS_OWN | CLS_DISOCC)) == (CLS_CURRENT | CLS_OWN)) {\n"
   "      const int2 offsets[8] = {int2(2, 0), int2(-2, 0), int2(4, 0), int2(-4, 0),\n"
   "                               int2(0, 2), int2(0, -2), int2(0, 4), int2(0, -4)};\n"
   "      const uint own_disocc = CLS_CURRENT | CLS_OWN | CLS_DISOCC;\n"
   "      for (int i = 0; i < 8; i++) {\n"
   "         const uint2 n = uint2(clamp(int2(q) + offsets[i], int2(0),\n"
   "                                     int2(c.in_size) - 1));\n"
   "         if ((uint(cls.read(n).z) & own_disocc) == own_disocc) {\n"
   "            flags |= CLS_DISOCC;\n"
   "            break;\n"
   "         }\n"
   "      }\n"
   "   }\n"
   "   /* Nothing to patch here (the spread is smooth over a pixel) */\n"
   "   if (!(flags & CLS_CURRENT) || (sq.x <= 0.0 && sq.w <= 0.0) ||\n"
   "       (!(flags & CLS_DISOCC) && (flags & CLS_OWN))) {\n"
   "      if (copy) {\n"
   "         for (uint y = o0.y; y < o1.y; y++)\n"
   "            for (uint x = o0.x; x < o1.x; x++)\n"
   "               out.write(generated.read(uint2(x, y)), uint2(x, y) + c.out_origin);\n"
   "      }\n"
   "      return;\n"
   "   }\n"
   "   constexpr sampler bilinear(coord::pixel, filter::linear,\n"
   "                              address::clamp_to_edge);\n"
   "   const float2 shift = (flags & CLS_OWN) ? float2(0.0) : c.t * ms * c.out_per_in;\n"
   "   for (uint y = o0.y; y < o1.y; y++) {\n"
   "      for (uint x = o0.x; x < o1.x; x++) {\n"
   "         const uint2 gid = uint2(x, y);\n"
   "         float w = 0.0;\n"
   "         if (flags & CLS_DISOCC) {\n"
   "            w = 1.0;\n"
   "         } else {\n"
   "            /* (not by the own-pixel stand-in: outside a disocclusion the\n"
   "             * interpolator has the surface from the previous frame) */\n"
   "            const float4 s = spread.sample(\n"
   "               tile_sampler, (float2(gid) + 0.5) / c.out_per_in * tile_scale);\n"
   "            if (s.x > 0.0) {\n"
   "               const float2 ref = s.yz / s.x;\n"
   "               const float limit = max(c.motion_abs,\n"
   "                                       c.motion_rel * max(length(ms), length(ref)));\n"
   "               if (distance(ms, ref) <= limit)\n"
   "                  w = s.x;\n"
   "            }\n"
   "         }\n"
   "         if (w > 0.0) {\n"
   "            if (c.flags & FG_UI_COMPOSITED) {\n"
   "               const float3 u = ui.read(gid).rgb;\n"
   "               const float3 v = color.read(c.color_origin + gid).rgb;\n"
   "               if (any(abs(u - v) > c.ui_threshold))\n"
   "                  w = 0.0;\n"
   "            } else if (c.flags & FG_UI_SEPARATE) {\n"
   "               if (ui.read(gid).a > c.ui_threshold)\n"
   "                  w = 0.0;\n"
   "            }\n"
   "         }\n"
   "         if (w <= 0.0) {\n"
   "            if (copy)\n"
   "               out.write(generated.read(gid), gid + c.out_origin);\n"
   "            continue;\n"
   "         }\n"
   "         const float2 src = clamp(float2(gid) + 0.5 - shift, float2(0.5),\n"
   "                                  float2(c.out_size) - 0.5);\n"
   "         const float4 g = generated.read(gid);\n"
   "         float3 v = color.sample(bilinear, src + float2(c.color_origin)).rgb;\n"
   "         v = mix(g.rgb, v, w);\n"
   "         if (c.flags & FG_DEBUG)\n"
   "            v = mix(v, float3(1.0, 0.0, 1.0), 0.5 * w);\n"
   "         out.write(float4(v, g.a), gid + c.out_origin);\n"
   "      }\n"
   "   }\n"
   "}\n"
   "\n"
   "/* Each motion vector becomes that of the nearest surface around it (raw\n"
   " * texture units: the interpolator's scale still applies) */\n"
   "kernel void kk_fg_dilate(depth_tex depth [[texture(0)]],\n"
   "                         texture2d<float, access::read> motion [[texture(1)]],\n"
   "                         texture2d<float, access::write> dilated [[texture(2)]],\n"
   "                         constant constants &c [[buffer(0)]],\n"
   "                         uint2 gid [[thread_position_in_grid]])\n"
   "{\n"
   "   if (any(gid >= c.in_size))\n"
   "      return;\n"
   "   const int2 size = int2(c.in_size);\n"
   "   uint best_key = 0u;\n"
   "   uint2 best = gid;\n"
   "   for (int dy = -1; dy <= 1; dy++) {\n"
   "      for (int dx = -1; dx <= 1; dx++) {\n"
   "         const uint2 q = uint2(clamp(int2(gid) + int2(dx, dy), int2(0), size - 1));\n"
   "         const uint k = depth_key(depth_at(depth, q), c.flags);\n"
   "         if (k > best_key) {\n"
   "            best_key = k;\n"
   "            best = q;\n"
   "         }\n"
   "      }\n"
   "   }\n"
   "   float2 v = motion.read(best).xy;\n"
   "   v = select(v, float2(0.0), isnan(v) || isinf(v));\n"
   "   dilated.write(float4(v, 0.0, 0.0), gid);\n"
   "}\n";

struct kk_mfx_scaler;
static void kk_mfx_read_ctl(struct kk_device *dev);
static mtl_texture *kk_mfx_sanitize_input(struct kk_cmd_buffer *cmd,
                                          struct kk_mfx_scaler *scaler,
                                          mtl_texture *src, mtl_texture **clean,
                                          uint32_t x, uint32_t y, uint32_t width,
                                          uint32_t height, uint32_t clean_width,
                                          uint32_t clean_height, float lo,
                                          float hi, uint32_t channels,
                                          uint32_t flags);

/* Frame generation keeps one interpolator; it holds a private output and a
 * copy of the last color, which the next frame interpolates from. */
struct kk_mfx_interpolator {
   struct list_head link;
   struct mtl_fx_frame_interpolator_desc desc;
   mtl_fx_frame_interpolator *handle;
   mtl_texture *output;
   mtl_texture *prev_color;
   bool has_prev_color;
   /* KK_MFX_FG_DISOCC: the halfway splat's keys (a buffer), each depth/motion
    * pixel's nearness and motion (dm), the per-pixel classification, the
    * per-tile sums and spread, and the fixed generated frame when the app's
    * image can't be written by shaders; KK_MFX_FG_DILATE: the dilated motion.
    * Made on first use; fg_failed once that failed. */
   struct kk_bo *keys;
   mtl_texture *dm, *fixed;
   mtl_texture *cls, *tiles, *spread;
   mtl_texture *dilated_motion;
   /* KK_MFX_INTERPOLATE_UI_PQ: the UI in PQ, made on first use */
   mtl_texture *ui_pq;
   /* ... and the real frame with the UI over it, copied to output_real */
   mtl_texture *real_ui;
   bool fg_failed, dilate_failed, ui_pq_failed;
   /* The splat keys are zero (cleared once when made, then by each fix pass
    * for the next) */
   bool keys_clear;
   /* Once retired: the interpolation count after which nothing in flight
    * uses it, and when it was retired (kk_mfx_releasable) */
   uint64_t release_after;
   int64_t retired_ns;
};

static uint64_t kk_mfx_interpolate_count;

static void
kk_mfx_release_interpolator(struct kk_device *dev,
                            struct kk_mfx_interpolator *interpolator)
{
   kk_device_remove_heap_from_residency_set(dev, interpolator->output);
   kk_device_remove_heap_from_residency_set(dev, interpolator->prev_color);
   mtl_release(interpolator->output);
   mtl_release(interpolator->prev_color);
   if (interpolator->keys)
      kk_destroy_bo(dev, interpolator->keys);
   mtl_texture *const scratch[] = {
      interpolator->dm,
      interpolator->fixed,      interpolator->dilated_motion,
      interpolator->ui_pq,      interpolator->real_ui,
      interpolator->cls,        interpolator->tiles,
      interpolator->spread,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(scratch); i++) {
      if (scratch[i]) {
         kk_device_remove_heap_from_residency_set(dev, scratch[i]);
         mtl_release(scratch[i]);
      }
   }
   mtl_release(interpolator->handle);
   free(interpolator);
}

struct kk_mfx_sharpener {
   struct list_head link;
   uint32_t step, output_x, output_y;
   mtl_compute_pipeline_state *pipeline;
};

void
kk_mfx_init(struct kk_device *dev)
{
   simple_mtx_init(&dev->mfx.mutex, mtx_plain);
   list_inithead(&dev->mfx.scalers);
   list_inithead(&dev->mfx.sharpeners);
   list_inithead(&dev->mfx.retired);
   dev->mfx.scaler_count = 0;
   dev->mfx.created_count = 0;
   dev->mfx.upscale_count = 0;
   dev->mfx.texture_table = NULL;
   dev->mfx.reactive_tried = false;
   dev->mfx.reactive_pipeline = NULL;
   dev->mfx.reactive_table = NULL;
   dev->mfx.sanitize_tried = false;
   const char *sanitize = debug_get_option("KK_MFX_SANITIZE", NULL);
   if (sanitize && !strcmp(sanitize, "zero"))
      dev->mfx.sanitize_mode = KK_MFX_SANITIZE_ZERO;
   else if (sanitize && (!strcasecmp(sanitize, "off") ||
                         !debug_parse_bool_option(sanitize, true)))
      dev->mfx.sanitize_mode = KK_MFX_SANITIZE_OFF;
   else
      dev->mfx.sanitize_mode = KK_MFX_SANITIZE_NEIGHBOURS;
   dev->mfx.direct_output = debug_get_bool_option("KK_MFX_DIRECT_OUTPUT", false);
   dev->mfx.direct_output_reported = false;
   dev->mfx.ctl_path = getenv("KK_MFX_CTL");
   dev->mfx.sanitize_pipeline = NULL;
   dev->mfx.sanitize_table = NULL;
   dev->mfx.ui_pq_tried = false;
   dev->mfx.ui_pq_pipeline = NULL;
   dev->mfx.ui_pq_table = NULL;
   dev->mfx.reactive_refused_count = 0;
   dev->mfx.reactive_usage = 0;
   dev->mfx.reactive_unwritten_count = 0;
   dev->mfx.last_scaler = NULL;
   dev->mfx.last_output = NULL;
   dev->mfx.interpolator = NULL;
   list_inithead(&dev->mfx.retired_interpolators);

   memset(dev->mfx.fg_tried, 0, sizeof(dev->mfx.fg_tried));
   memset(dev->mfx.fg_pipelines, 0, sizeof(dev->mfx.fg_pipelines));
   dev->mfx.fg_table = NULL;

   const char *disocc = getenv("KK_MFX_FG_DISOCC");
   /* On unless KK_MFX_FG_DISOCC=0 */
   kk_mfx_fg_config.debug = disocc && strcmp(disocc, "debug") == 0;
   kk_mfx_fg_config.disocc = !disocc || strcmp(disocc, "0") != 0;
   kk_mfx_fg_config.dilate = debug_get_bool_option("KK_MFX_FG_DILATE", false);
   kk_mfx_fg_config.depth_eps = 0.02f;
   kk_mfx_fg_config.motion_abs = 4.0f;
   kk_mfx_fg_config.motion_rel = 0.25f;
   kk_mfx_fg_config.dilate_tiles = 2;
   kk_mfx_fg_config.active_min = 12;
   const char *disocc_params = getenv("KK_MFX_FG_DISOCC_PARAMS");
   if (disocc_params)
      sscanf(disocc_params, "%f,%f,%f,%u,%u", &kk_mfx_fg_config.depth_eps,
             &kk_mfx_fg_config.motion_abs, &kk_mfx_fg_config.motion_rel,
             &kk_mfx_fg_config.dilate_tiles, &kk_mfx_fg_config.active_min);
   kk_mfx_fg_config.dilate_tiles = MIN2(kk_mfx_fg_config.dilate_tiles, 8);
   kk_mfx_fg_config.active_min =
      CLAMP(kk_mfx_fg_config.active_min, 1, KK_MFX_FG_TILE * KK_MFX_FG_TILE + 1);
   if (kk_mfx_fg_config.disocc || kk_mfx_fg_config.dilate)
      fprintf(stderr,
              "[kk] mfx: frame generation fix-ups: disocclusion %s (depth "
              "%.3f, motion %.1f px / %.2f, spread %u tiles from %u), "
              "dilated motion %s\n",
              kk_mfx_fg_config.debug    ? "debug"
              : kk_mfx_fg_config.disocc ? "on"
                                        : "off",
              kk_mfx_fg_config.depth_eps, kk_mfx_fg_config.motion_abs,
              kk_mfx_fg_config.motion_rel, kk_mfx_fg_config.dilate_tiles,
              kk_mfx_fg_config.active_min,
              kk_mfx_fg_config.dilate ? "on" : "off");

   kk_mfx_signs = kk_mfx_default_signs;
   const char *signs = getenv("KK_MFX_SIGNS");
   if (signs)
      sscanf(signs, "%f,%f,%f,%f", &kk_mfx_signs.jitter_x,
             &kk_mfx_signs.jitter_y, &kk_mfx_signs.motion_x,
             &kk_mfx_signs.motion_y);
}

/* Releases the scalers and interpolators (a few hundred MB at 4K) once the last
 * channel module goes: crispier-ffx and crispier-ngx destroy theirs when a game turns FSR or
 * DLSS off or recreates its contexts. Nothing recorded may use them any more, so
 * the device is waited on first; this is rare. */
void
kk_mfx_module_created(struct kk_device *dev)
{
   simple_mtx_lock(&dev->mfx.mutex);
   dev->mfx.modules++;
   simple_mtx_unlock(&dev->mfx.mutex);
}

void
kk_mfx_module_destroyed(struct kk_device *dev)
{
   simple_mtx_lock(&dev->mfx.mutex);
   const bool last = --dev->mfx.modules == 0;
   simple_mtx_unlock(&dev->mfx.mutex);
   if (!last)
      return;

   dev->vk.dispatch_table.DeviceWaitIdle(kk_device_to_handle(dev));

   simple_mtx_lock(&dev->mfx.mutex);
   if (dev->mfx.modules == 0) {
      list_for_each_entry_safe(struct kk_mfx_scaler, scaler,
                               &dev->mfx.scalers, link)
         kk_mfx_release_scaler(dev, scaler);
      list_for_each_entry_safe(struct kk_mfx_scaler, scaler,
                               &dev->mfx.retired, link)
         kk_mfx_release_scaler(dev, scaler);
      list_inithead(&dev->mfx.scalers);
      list_inithead(&dev->mfx.retired);
      dev->mfx.scaler_count = 0;
      dev->mfx.last_scaler = NULL;
      dev->mfx.last_output = NULL;
      if (dev->mfx.interpolator)
         kk_mfx_release_interpolator(dev, dev->mfx.interpolator);
      dev->mfx.interpolator = NULL;
      list_for_each_entry_safe(struct kk_mfx_interpolator, interpolator,
                               &dev->mfx.retired_interpolators, link)
         kk_mfx_release_interpolator(dev, interpolator);
      list_inithead(&dev->mfx.retired_interpolators);
   }
   simple_mtx_unlock(&dev->mfx.mutex);
}

void
kk_mfx_finish(struct kk_device *dev)
{
   list_for_each_entry_safe(struct kk_mfx_scaler, scaler, &dev->mfx.scalers,
                            link)
      kk_mfx_release_scaler(dev, scaler);
   list_for_each_entry_safe(struct kk_mfx_scaler, scaler, &dev->mfx.retired,
                            link)
      kk_mfx_release_scaler(dev, scaler);
   list_for_each_entry_safe(struct kk_mfx_sharpener, sharpener,
                            &dev->mfx.sharpeners, link) {
      mtl_release(sharpener->pipeline);
      free(sharpener);
   }
   if (dev->mfx.interpolator)
      kk_mfx_release_interpolator(dev, dev->mfx.interpolator);
   list_for_each_entry_safe(struct kk_mfx_interpolator, interpolator,
                            &dev->mfx.retired_interpolators, link)
      kk_mfx_release_interpolator(dev, interpolator);
   if (dev->mfx.texture_table)
      mtl_release(dev->mfx.texture_table);
   if (dev->mfx.reactive_pipeline)
      mtl_release(dev->mfx.reactive_pipeline);
   if (dev->mfx.reactive_table)
      mtl_release(dev->mfx.reactive_table);
   if (dev->mfx.sanitize_pipeline)
      mtl_release(dev->mfx.sanitize_pipeline);
   if (dev->mfx.sanitize_table)
      mtl_release(dev->mfx.sanitize_table);
   if (dev->mfx.ui_pq_pipeline)
      mtl_release(dev->mfx.ui_pq_pipeline);
   if (dev->mfx.ui_pq_table)
      mtl_release(dev->mfx.ui_pq_table);
   for (unsigned kind = 0; kind < 2; kind++) {
      for (unsigned i = 0; i < KK_MFX_FG_PASSES; i++) {
         if (dev->mfx.fg_pipelines[kind][i])
            mtl_release(dev->mfx.fg_pipelines[kind][i]);
      }
   }
   if (dev->mfx.fg_table)
      mtl_release(dev->mfx.fg_table);
   simple_mtx_destroy(&dev->mfx.mutex);
}

struct kk_image_view *
kk_mfx_view_from_handle(struct kk_device *dev, uint64_t handle)
{
   struct kk_image_view *view = (struct kk_image_view *)(uintptr_t)handle;
   if (!view || view->vk.base.type != VK_OBJECT_TYPE_IMAGE_VIEW ||
       view->vk.base.device != &dev->vk)
      return NULL;
   return view;
}

/* The scaler for desc, created if needed. On failure *refused tells whether
 * MetalFX refused the descriptor, as opposed to running out of memory for the
 * scaler's output. */
static struct kk_mfx_scaler *
kk_mfx_get_scaler(struct kk_device *dev,
                  const struct mtl_fx_temporal_scaler_desc *desc,
                  bool *refused)
{
   *refused = false;
   simple_mtx_lock(&dev->mfx.mutex);
   const uint64_t upscale = ++dev->mfx.upscale_count;
   list_for_each_entry_safe(struct kk_mfx_scaler, retired, &dev->mfx.retired,
                            link) {
      if (kk_mfx_releasable(retired->release_after, retired->retired_ns,
                            upscale)) {
         list_del(&retired->link);
         kk_mfx_release_scaler(dev, retired);
      }
   }
   list_for_each_entry_safe(struct kk_mfx_scaler, scaler, &dev->mfx.scalers,
                            link) {
      if (memcmp(&scaler->desc, desc, sizeof(*desc)) == 0) {
         /* Most recently used first */
         list_del(&scaler->link);
         list_add(&scaler->link, &dev->mfx.scalers);
         scaler->last_used = upscale;
         simple_mtx_unlock(&dev->mfx.mutex);
         return scaler;
      }
      /* Idle for a while, or for a while less for another output: the output
       * resolution or format changed, and a scaler (hundreds of MB at 4K) for
       * the old one is only wanted again if it changes back */
      const bool other_output = scaler->desc.output_width != desc->output_width ||
                                scaler->desc.output_height != desc->output_height ||
                                scaler->desc.output_format != desc->output_format;
      const uint64_t idle_limit =
         other_output ? KK_MFX_OTHER_OUTPUT_IDLE_UPSCALES : KK_MFX_IDLE_UPSCALES;
      if (scaler->last_used + idle_limit < upscale) {
         list_del(&scaler->link);
         scaler->release_after = upscale + KK_MFX_RELEASE_DELAY;
         scaler->retired_ns = os_time_get_nano();
         list_add(&scaler->link, &dev->mfx.retired);
         dev->mfx.scaler_count--;
         if (dev->mfx.last_scaler == scaler)
            dev->mfx.last_scaler = NULL;
      }
   }

   struct kk_mfx_scaler *scaler = calloc(1, sizeof(*scaler));
   if (scaler) {
      scaler->desc = *desc;
      scaler->handle = mtl_new_fx_temporal_scaler(
         dev->mtl_handle, dev->mtl_compiler_handle, desc);
      *refused = !scaler->handle;
      if (scaler->handle)
         scaler->output = mtl_fx_new_output_texture(dev->mtl_handle,
                                                    scaler->handle);
      if (!scaler->output) {
         if (scaler->handle)
            mtl_release(scaler->handle);
         free(scaler);
         scaler = NULL;
      }
   }
   if (scaler) {
      kk_device_add_heap_to_residency_set(dev, scaler->output);
      scaler->last_used = upscale;
      list_add(&scaler->link, &dev->mfx.scalers);
      if (++dev->mfx.scaler_count > KK_MFX_MAX_SCALERS) {
         struct kk_mfx_scaler *oldest =
            list_last_entry(&dev->mfx.scalers, struct kk_mfx_scaler, link);
         list_del(&oldest->link);
         oldest->release_after = upscale + KK_MFX_RELEASE_DELAY;
         oldest->retired_ns = os_time_get_nano();
         list_add(&oldest->link, &dev->mfx.retired);
         dev->mfx.scaler_count--;
         if (dev->mfx.last_scaler == oldest)
            dev->mfx.last_scaler = NULL;
      }
   }
   const uint32_t created = ++dev->mfx.created_count;
   simple_mtx_unlock(&dev->mfx.mutex);

   /* Every new render size logs; with frequent changes only some do */
   if (scaler && created > 32 && created % 100 != 0)
      return scaler;
   fprintf(stderr,
           "[kk] mfx: %s temporal scaler #%u %ux%u -> %ux%u (formats color %u "
           "depth %u motion %u output %u, auto exposure %d, output-res motion "
           "%d)\n",
           scaler ? "created" : "FAILED to create", created, desc->input_width,
           desc->input_height, desc->output_width, desc->output_height,
           desc->color_format, desc->depth_format, desc->motion_format,
           desc->output_format, desc->auto_exposure,
           desc->output_resolution_motion);
   if (desc->reactive_format != MTL_PIXEL_FORMAT_INVALID)
      fprintf(stderr, "[kk] mfx: temporal scaler #%u uses a reactive mask "
              "(format %u)\n", created, desc->reactive_format);
   return scaler;
}

/* The sharpening pipeline for a strength step and output offset */
static mtl_compute_pipeline_state *
kk_mfx_get_sharpener(struct kk_device *dev, uint32_t step, uint32_t output_x,
                     uint32_t output_y)
{
   mtl_compute_pipeline_state *pipeline = NULL;

   simple_mtx_lock(&dev->mfx.mutex);
   list_for_each_entry(struct kk_mfx_sharpener, sharpener,
                       &dev->mfx.sharpeners, link) {
      if (sharpener->step == step && sharpener->output_x == output_x &&
          sharpener->output_y == output_y) {
         pipeline = sharpener->pipeline;
         break;
      }
   }
   if (!pipeline) {
      char defines[160];
      snprintf(defines, sizeof(defines),
               "#define SHARPNESS %.4f\n#define OUTPUT_X %uu\n"
               "#define OUTPUT_Y %uu\n",
               (float)step / KK_MFX_SHARPEN_STEPS, output_x, output_y);
      char *source = malloc(strlen(defines) + sizeof(kk_mfx_sharpen_source));
      mtl_library *library = NULL;
      mtl_function_descriptor *function = NULL;
      if (source) {
         strcpy(source, defines);
         strcat(source, kk_mfx_sharpen_source);
         library = mtl_new_library(dev->mtl_compiler_handle, source,
                                   MTL_LANGUAGE_VERSION_4_0,
                                   MTL_MATH_MODE_FAST,
                                   MTL_MATH_FLOATING_POINT_FUNCTIONS_FAST);
         free(source);
      }
      if (library)
         function =
            mtl_new_library_function_descriptor(library, "kk_mfx_sharpen");
      if (function)
         pipeline =
            mtl_new_compute_pipeline_state(dev->mtl_compiler_handle, function, 256);
      struct kk_mfx_sharpener *sharpener =
         pipeline ? calloc(1, sizeof(*sharpener)) : NULL;
      if (sharpener) {
         sharpener->step = step;
         sharpener->output_x = output_x;
         sharpener->output_y = output_y;
         sharpener->pipeline = pipeline;
         list_add(&sharpener->link, &dev->mfx.sharpeners);
      } else if (pipeline) {
         mtl_release(pipeline);
         pipeline = NULL;
      }
      if (function)
         mtl_release(function);
      if (library)
         mtl_release(library);
      if (!dev->mfx.texture_table)
         dev->mfx.texture_table = mtl_fx_new_texture_table(dev->mtl_handle);
      if (!pipeline || !dev->mfx.texture_table)
         fprintf(stderr, "[kk] mfx: couldn't build the sharpening pass\n");
   }
   simple_mtx_unlock(&dev->mfx.mutex);
   return dev->mfx.texture_table ? pipeline : NULL;
}

static mtl_texture *
kk_mfx_view_texture(const struct kk_image_view *view)
{
   return view->planes[0].mtl_handle_sampled;
}

static void
kk_mfx_warn(const char *message, uint64_t handle)
{
   static uint32_t warn_count;
   if (p_atomic_inc_return(&warn_count) <= 16)
      fprintf(stderr, "[kk] mfx: skipped: %s (0x%" PRIx64 ")\n",
              message, handle);
}

/* Formats MetalFX reads as a single 0..1 value. MetalFX itself creates a
 * scaler for any format (integer, sRGB and multi-channel ones included), so
 * this is the only check. */
static bool
kk_mfx_reactive_format_supported(enum mtl_pixel_format format)
{
   switch (format) {
   case MTL_PIXEL_FORMAT_R8_UNORM:
   case MTL_PIXEL_FORMAT_R16_UNORM:
   case MTL_PIXEL_FORMAT_R16_FLOAT:
   case MTL_PIXEL_FORMAT_R32_FLOAT:
      return true;
   default:
      return false;
   }
}

static bool
kk_mfx_reactive_format_refused(struct kk_device *dev,
                               enum mtl_pixel_format format)
{
   bool refused = false;
   simple_mtx_lock(&dev->mfx.mutex);
   for (uint32_t i = 0; i < dev->mfx.reactive_refused_count; i++)
      refused |= dev->mfx.reactive_refused[i] == format;
   simple_mtx_unlock(&dev->mfx.mutex);
   return refused;
}

static void
kk_mfx_refuse_reactive_format(struct kk_device *dev,
                              enum mtl_pixel_format format)
{
   simple_mtx_lock(&dev->mfx.mutex);
   if (dev->mfx.reactive_refused_count < KK_MFX_MAX_REFUSED_FORMATS)
      dev->mfx.reactive_refused[dev->mfx.reactive_refused_count++] = format;
   simple_mtx_unlock(&dev->mfx.mutex);
}

/* Called with dev->mfx.mutex held */
static void
kk_mfx_forget_unwritten(struct kk_device *dev, const struct kk_image *image)
{
   uint32_t kept = 0;
   for (uint32_t i = 0; i < dev->mfx.reactive_unwritten_count; i++) {
      if (dev->mfx.reactive_unwritten[i] != image)
         dev->mfx.reactive_unwritten[kept++] = dev->mfx.reactive_unwritten[i];
   }
   p_atomic_set(&dev->mfx.reactive_unwritten_count, kept);
}

/* Whether a generation into image failed (true) or wrote it (false) */
static void
kk_mfx_set_unwritten(struct kk_device *dev, const struct kk_image *image,
                     bool unwritten)
{
   if (!unwritten && !p_atomic_read(&dev->mfx.reactive_unwritten_count))
      return;
   simple_mtx_lock(&dev->mfx.mutex);
   kk_mfx_forget_unwritten(dev, image);
   if (unwritten) {
      uint32_t count = dev->mfx.reactive_unwritten_count;
      /* Full: the oldest goes */
      if (count == KK_MFX_MAX_UNWRITTEN_MASKS) {
         memmove(&dev->mfx.reactive_unwritten[0],
                 &dev->mfx.reactive_unwritten[1],
                 (count - 1) * sizeof(dev->mfx.reactive_unwritten[0]));
         count--;
      }
      dev->mfx.reactive_unwritten[count] = image;
      p_atomic_set(&dev->mfx.reactive_unwritten_count, count + 1);
   }
   simple_mtx_unlock(&dev->mfx.mutex);
}

static bool
kk_mfx_is_unwritten(struct kk_device *dev, const struct kk_image *image)
{
   if (!p_atomic_read(&dev->mfx.reactive_unwritten_count))
      return false;
   bool unwritten = false;
   simple_mtx_lock(&dev->mfx.mutex);
   for (uint32_t i = 0; i < dev->mfx.reactive_unwritten_count; i++)
      unwritten |= dev->mfx.reactive_unwritten[i] == image;
   simple_mtx_unlock(&dev->mfx.mutex);
   return unwritten;
}

void
kk_mfx_image_destroyed(struct kk_device *dev, const struct kk_image *image)
{
   if (!p_atomic_read(&dev->mfx.reactive_unwritten_count))
      return;
   simple_mtx_lock(&dev->mfx.mutex);
   kk_mfx_forget_unwritten(dev, image);
   simple_mtx_unlock(&dev->mfx.mutex);
}

void
kk_mfx_cmd_upscale(struct kk_cmd_buffer *cmd,
                   const struct kk_mfx_upscale_params *params)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);

   if (params->magic != KK_MFX_PARAMS_MAGIC ||
       params->version != KK_MFX_PARAMS_VERSION) {
      kk_mfx_warn("bad parameter block", params->magic);
      return;
   }

   const struct {
      uint64_t handle;
      const char *name;
   } inputs[] = {
      {params->color, "color"},
      {params->depth, "depth"},
      {params->motion, "motion"},
      {params->output, "output"},
   };
   struct kk_image_view *views[4];
   for (unsigned i = 0; i < ARRAY_SIZE(inputs); i++) {
      views[i] = kk_mfx_view_from_handle(dev, inputs[i].handle);
      if (!views[i]) {
         kk_mfx_warn(inputs[i].name, inputs[i].handle);
         return;
      }
   }
   const bool auto_exposure = params->flags & KK_MFX_FLAG_AUTO_EXPOSURE;
   struct kk_image_view *exposure_view =
      (!auto_exposure && params->exposure)
         ? kk_mfx_view_from_handle(dev, params->exposure)
         : NULL;
   /* A reactive mask MetalFX can't take is left out (warned), not the frame */
   const uint64_t reactive_handle = params->reactive;
   struct kk_image_view *reactive_view =
      reactive_handle ? kk_mfx_view_from_handle(dev, reactive_handle) : NULL;
   mtl_texture *reactive =
      reactive_view ? kk_mfx_view_texture(reactive_view) : NULL;
   if (reactive_handle && !reactive) {
      kk_mfx_warn("reactive mask", reactive_handle);
   } else if (reactive &&
              (params->reactive_x || params->reactive_y) &&
              !mtl_fx_reactive_offset_supported()) {
      kk_mfx_warn("reactive mask at an offset (needs macOS 27)",
                  reactive_handle);
      reactive = NULL;
   } else if (reactive &&
              (mtl_texture_get_width(reactive) <
                  (uint64_t)params->reactive_x + params->render_width ||
               mtl_texture_get_height(reactive) <
                  (uint64_t)params->reactive_y + params->render_height ||
               !(mtl_texture_get_usage(reactive) &
                 MTL_TEXTURE_USAGE_SHADER_READ))) {
      kk_mfx_warn("reactive mask smaller than the render size or unreadable",
                  reactive_handle);
      reactive = NULL;
   } else if (reactive && !kk_mfx_reactive_format_supported(
                             mtl_texture_get_pixel_format(reactive))) {
      kk_mfx_warn("reactive mask not in a single-channel float or unorm format",
                  mtl_texture_get_pixel_format(reactive));
      reactive = NULL;
   } else if (reactive && kk_mfx_reactive_format_refused(
                             dev, mtl_texture_get_pixel_format(reactive))) {
      reactive = NULL;
   } else if (reactive &&
              kk_mfx_is_unwritten(dev, container_of(reactive_view->vk.image,
                                                    struct kk_image, vk))) {
      kk_mfx_warn("reactive mask whose generation failed", reactive_handle);
      reactive = NULL;
   } else if (reactive) {
      /* Known once a scaler with a mask exists; until then checked below */
      const uint32_t usage = p_atomic_read(&dev->mfx.reactive_usage);
      if ((mtl_texture_get_usage(reactive) & usage) != usage) {
         kk_mfx_warn("the reactive mask lacks the usage MetalFX needs", usage);
         reactive = NULL;
      }
   }

   mtl_texture *color = kk_mfx_view_texture(views[0]);
   mtl_texture *depth = kk_mfx_view_texture(views[1]);
   mtl_texture *motion = kk_mfx_view_texture(views[2]);
   struct kk_image_view *output_view = views[3];
   struct kk_image *output_image =
      container_of(output_view->vk.image, struct kk_image, vk);
   mtl_texture *output = output_image->planes[0].mtl_handle;

   if (!params->render_width || !params->render_height ||
       !params->output_width || !params->output_height) {
      kk_mfx_warn("empty render or output size", 0);
      return;
   }
   /* MetalFX aborts the process beyond its largest ratio (3x per axis) */
   const float limit = mtl_fx_temporal_scaler_max_scale(dev->mtl_handle);
   if (params->output_width > limit * params->render_width ||
       params->output_height > limit * params->render_height) {
      kk_mfx_warn("render size below MetalFX's limit (output / 3)",
                  ((uint64_t)params->render_width << 32) | params->render_height);
      return;
   }
   const uint32_t input_width = params->render_width;
   const uint32_t input_height = params->render_height;
   struct mtl_fx_temporal_scaler_desc desc = {
      .color_format = mtl_texture_get_pixel_format(color),
      .depth_format = mtl_texture_get_pixel_format(depth),
      .motion_format = mtl_texture_get_pixel_format(motion),
      .output_format = mtl_texture_get_pixel_format(output),
      .reactive_format = reactive ? mtl_texture_get_pixel_format(reactive)
                                  : MTL_PIXEL_FORMAT_INVALID,
      .input_width = input_width,
      .input_height = input_height,
      .output_width = params->output_width,
      .output_height = params->output_height,
      .auto_exposure = auto_exposure,
      /* MetalFX's input content mode is not used: it costs too much quality
       * (mfxUpscaleTest dynamic: 0.083 vs 0.043 at a constant 192 in 256
       * textures). Dynamic resolution uses a scaler per render size instead. */
      .output_resolution_motion = !(params->flags & KK_MFX_FLAG_MV_LOW_RES),
      .jittered_motion = params->flags & KK_MFX_FLAG_MV_JITTERED,
   };
   bool refused;
   struct kk_mfx_scaler *scaler = kk_mfx_get_scaler(dev, &desc, &refused);
   if (scaler && reactive) {
      const uint32_t usage = mtl_fx_reactive_usage(scaler->handle);
      p_atomic_set(&dev->mfx.reactive_usage, usage);
      if ((mtl_texture_get_usage(reactive) & usage) != usage) {
         kk_mfx_warn("the reactive mask lacks the usage MetalFX needs", usage);
         reactive = NULL;
         desc.reactive_format = MTL_PIXEL_FORMAT_INVALID;
         scaler = kk_mfx_get_scaler(dev, &desc, &refused);
      }
   } else if (!scaler && reactive && refused) {
      /* MetalFX refused the scaler with a mask. Only if it takes the same one
       * without is the mask's format to blame: masks in it are left out from
       * then on. Running out of memory blames nothing. */
      const enum mtl_pixel_format format = desc.reactive_format;
      reactive = NULL;
      desc.reactive_format = MTL_PIXEL_FORMAT_INVALID;
      scaler = kk_mfx_get_scaler(dev, &desc, &refused);
      if (scaler) {
         kk_mfx_warn("MetalFX refused the reactive mask's format", format);
         kk_mfx_refuse_reactive_format(dev, format);
      }
   }
   if (!scaler) {
      kk_mfx_warn("no scaler for these formats and sizes", params->color);
      return;
   }

   kk_mfx_read_ctl(dev);

   const uint32_t needed = mtl_fx_input_usage(scaler->handle);
   if ((mtl_texture_get_usage(color) & needed) != needed ||
       (mtl_texture_get_usage(depth) & needed) != needed ||
       (mtl_texture_get_usage(motion) & needed) != needed) {
      kk_mfx_warn("an input lacks the usage MetalFX needs", needed);
      return;
   }

   /* A render size change for the same output switches scalers; the one
    * switched to holds history from whenever it last ran, so start it over. */
   simple_mtx_lock(&dev->mfx.mutex);
   const bool reset = (params->flags & KK_MFX_FLAG_RESET) ||
                      (dev->mfx.last_output == output &&
                       dev->mfx.last_scaler != scaler);
   simple_mtx_unlock(&dev->mfx.mutex);

   /* MetalFX encodes its own passes, so no encoder may be open. Leaving a
    * render pass is what cs_get_compute does too. */
   if (cmd->metal.render) {
      kk_apply_attachment_store_ops(cmd, true);
      cs_end(cmd);
      kk_cmd_buffer_dirty_all_gfx(cmd);
      cmd->state.gfx.need_to_start_render_pass = true;
   }
   cs_end(cmd);

   /* NaN/Inf-free copies of the float inputs. Motion is at the render size,
    * or the output size with full-resolution vectors. */
   uint32_t color_x = params->color_x, color_y = params->color_y;
   uint32_t motion_x = params->motion_x, motion_y = params->motion_y;
   const bool full_res_motion = !(params->flags & KK_MFX_FLAG_MV_LOW_RES);
   const uint32_t motion_w = full_res_motion ? params->output_width
                                             : params->render_width;
   const uint32_t motion_h = full_res_motion ? params->output_height
                                             : params->render_height;
   mtl_texture *clean = kk_mfx_sanitize_input(
      cmd, scaler, motion, &scaler->clean_motion, params->motion_x,
      params->motion_y, motion_w, motion_h,
      full_res_motion ? params->output_width : input_width,
      full_res_motion ? params->output_height : input_height, -32768.0f,
      32768.0f, 2,
      KK_MFX_SANITIZE_FLAG_NEIGHBOURS | KK_MFX_SANITIZE_FLAG_INF_INVALID);
   if (clean) {
      motion = clean;
      motion_x = motion_y = 0;
   }
   clean = kk_mfx_sanitize_input(
      cmd, scaler, color, &scaler->clean_color, params->color_x,
      params->color_y, params->render_width, params->render_height,
      input_width, input_height, 0.0f, 65504.0f, 3,
      KK_MFX_SANITIZE_FLAG_NEIGHBOURS);
   if (clean) {
      color = clean;
      color_x = color_y = 0;
   }

   /* KK_MFX_DIRECT_OUTPUT: without sharpening the scaler's own output texture
    * is only copied into the app's image. MetalFX writes there itself when
    * the image is exactly the output (whole level 0 of a plain 2D texture of
    * the scaler's size, with the usage MetalFX asks of its output). */
   const uint32_t sharpen_step =
      (uint32_t)roundf(CLAMP(params->sharpness, 0.0f, 1.0f) * KK_MFX_SHARPEN_STEPS);
   const uint32_t output_usage = mtl_fx_output_usage(scaler->handle);
   const bool direct =
      dev->mfx.direct_output && !sharpen_step && !params->output_x &&
      !params->output_y && output_view->vk.base_array_layer == 0 &&
      output_view->vk.base_mip_level == 0 &&
      output_image->vk.image_type == VK_IMAGE_TYPE_2D &&
      output_image->vk.array_layers == 1 && output_image->vk.samples == 1 &&
      output_image->vk.extent.width == params->output_width &&
      output_image->vk.extent.height == params->output_height &&
      (mtl_texture_get_usage(output) & output_usage) == output_usage;
   if (dev->mfx.direct_output && !sharpen_step &&
       !p_atomic_xchg(&dev->mfx.direct_output_reported, true))
      fprintf(stderr, "[kk] mfx: direct output %s (image %ux%u usage 0x%x, "
                      "MetalFX output %ux%u at %u,%u usage 0x%x)\n",
              direct ? "on" : "not possible", output_image->vk.extent.width,
              output_image->vk.extent.height,
              (unsigned)mtl_texture_get_usage(output), params->output_width,
              params->output_height, params->output_x, params->output_y,
              output_usage);

   /* The previous encoder ended with a barrier before all later queue stages,
    * so MetalFX sees its writes. */
   const struct mtl_fx_temporal_scaler_frame frame = {
      .color = color,
      .depth = depth,
      .motion = motion,
      .output = direct ? output : scaler->output,
      .exposure = exposure_view ? kk_mfx_view_texture(exposure_view) : NULL,
      .reactive = reactive,
      .reactive_x = params->reactive_x,
      .reactive_y = params->reactive_y,
      /* Within what the scaler accepts: at most its input size, at least the
       * output over its largest ratio */
      .content_width = params->render_width,
      .content_height = params->render_height,
      .color_x = color_x,
      .color_y = color_y,
      .depth_x = params->depth_x,
      .depth_y = params->depth_y,
      .motion_x = motion_x,
      .motion_y = motion_y,
      .jitter_x = kk_mfx_signs.jitter_x * params->jitter_x,
      .jitter_y = kk_mfx_signs.jitter_y * params->jitter_y,
      .motion_scale_x = kk_mfx_signs.motion_x * params->mv_scale_x,
      .motion_scale_y = kk_mfx_signs.motion_y * params->mv_scale_y,
      .pre_exposure = params->pre_exposure > 0.0f ? params->pre_exposure : 1.0f,
      .reset = reset,
      .depth_reversed = params->flags & KK_MFX_FLAG_DEPTH_INVERTED,
   };
   /* The scaler's per-frame state is shared; encode one frame at a time */
   simple_mtx_lock(&dev->mfx.mutex);
   dev->mfx.last_scaler = scaler;
   dev->mfx.last_output = output;
   cmd->counts.mfx_scales++;
   kk_cmd_note_direct_encode(cmd);
   mtl_fx_temporal_scaler_encode(scaler->handle, cmd->metal.cmd_buf, &frame);
   simple_mtx_unlock(&dev->mfx.mutex);
   if (direct) {
      /* Nothing orders later work after MetalFX's own passes: the encoder
       * that copies does, so one without the copy does it here. Without it
       * the next frame's inputs were written while MetalFX still read this
       * frame's (mfxUpscaleTest: a moving scene worse than without motion
       * vectors). */
      mtl_compute_encoder *encoder =
         cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_MFX);
      mtl_barrier_after_queue_stages(encoder, MTL_STAGE_ALL, MTL_STAGE_ALL);
      return;
   }

   /* Sharpen into the app's image, if it asked and can be written by shaders */
   if (sharpen_step &&
       (mtl_texture_get_usage(output) & MTL_TEXTURE_USAGE_SHADER_WRITE) &&
       output_view->vk.base_array_layer == 0 && output_view->vk.base_mip_level == 0) {
      mtl_compute_pipeline_state *pipeline =
         kk_mfx_get_sharpener(dev, sharpen_step, params->output_x, params->output_y);
      if (pipeline) {
         simple_mtx_lock(&dev->mfx.mutex);
         kk_cmd_note_direct_encode(cmd);
         mtl_fx_encode_texture_pass(cmd->metal.cmd_buf, pipeline,
                                    dev->mfx.texture_table, scaler->output,
                                    output, params->output_width,
                                    params->output_height);
         simple_mtx_unlock(&dev->mfx.mutex);
         return;
      }
   }

   /* Copy into the app's image once MetalFX is done writing */
   mtl_compute_encoder *encoder = cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_MFX);
   mtl_barrier_after_queue_stages(encoder, MTL_STAGE_ALL, MTL_STAGE_ALL);
   mtl_copy_from_texture_to_texture(
      encoder, scaler->output, 0, 0, (struct mtl_origin){0, 0, 0},
      (struct mtl_size){params->output_width, params->output_height, 1},
      output, output_view->vk.base_array_layer, output_view->vk.base_mip_level,
      (struct mtl_origin){params->output_x, params->output_y, 0});
}

/* The interpolator for these inputs, creating it (and retiring the previous
 * one) when they change. Called with dev->mfx.mutex held. */
static struct kk_mfx_interpolator *
kk_mfx_get_interpolator(struct kk_device *dev,
                        const struct mtl_fx_frame_interpolator_desc *desc)
{
   const uint64_t count = ++kk_mfx_interpolate_count;
   list_for_each_entry_safe(struct kk_mfx_interpolator, retired,
                            &dev->mfx.retired_interpolators, link) {
      if (kk_mfx_releasable(retired->release_after, retired->retired_ns,
                            count)) {
         list_del(&retired->link);
         kk_mfx_release_interpolator(dev, retired);
      }
   }

   struct kk_mfx_interpolator *current = dev->mfx.interpolator;
   if (current && memcmp(&current->desc, desc, sizeof(*desc)) == 0)
      return current;

   struct kk_mfx_interpolator *interpolator = calloc(1, sizeof(*interpolator));
   if (!interpolator)
      return NULL;
   interpolator->desc = *desc;
   interpolator->handle = mtl_new_fx_frame_interpolator(
      dev->mtl_handle, dev->mtl_compiler_handle, desc);
   if (interpolator->handle) {
      interpolator->output = mtl_fx_interpolator_new_output_texture(
         dev->mtl_handle, interpolator->handle);
      interpolator->prev_color = mtl_fx_interpolator_new_color_texture(
         dev->mtl_handle, interpolator->handle);
   }
   if (!interpolator->output || !interpolator->prev_color) {
      if (interpolator->output)
         mtl_release(interpolator->output);
      if (interpolator->prev_color)
         mtl_release(interpolator->prev_color);
      if (interpolator->handle)
         mtl_release(interpolator->handle);
      free(interpolator);
      return NULL;
   }
   kk_device_add_heap_to_residency_set(dev, interpolator->output);
   kk_device_add_heap_to_residency_set(dev, interpolator->prev_color);

   if (current) {
      current->release_after = count + KK_MFX_RELEASE_DELAY;
      current->retired_ns = os_time_get_nano();
      list_add(&current->link, &dev->mfx.retired_interpolators);
   }
   dev->mfx.interpolator = interpolator;

   fprintf(stderr,
           "[kk] mfx: created frame interpolator %ux%u (depth/motion %ux%u, "
           "formats color %u depth %u motion %u output %u ui %u)\n",
           desc->output_width, desc->output_height, desc->input_width,
           desc->input_height, desc->color_format, desc->depth_format,
           desc->motion_format, desc->output_format, desc->ui_format);
   return interpolator;
}

static bool
kk_mfx_fg_depth_is_color(enum mtl_pixel_format format)
{
   switch (format) {
   case MTL_PIXEL_FORMAT_Z16_UNORM:
   case MTL_PIXEL_FORMAT_Z32_FLOAT:
   case MTL_PIXEL_FORMAT_Z24_UNORM_S8_UINT:
   case MTL_PIXEL_FORMAT_Z32_FLOAT_S8X24_UINT:
      return false;
   default:
      return true;
   }
}

/* The fix-up pipelines for a depth texture kind (0: a depth format, 1: a color
 * format), built once. Called with dev->mfx.mutex held. */
static bool
kk_mfx_fg_get_pipelines(struct kk_device *dev, unsigned kind)
{
   mtl_compute_pipeline_state **pipelines = dev->mfx.fg_pipelines[kind];
   if (!dev->mfx.fg_tried[kind]) {
      dev->mfx.fg_tried[kind] = true;
      char *source = NULL;
      if (asprintf(&source, "#define KK_DEPTH_COLOR %u\n%s", kind,
                   kk_mfx_fg_source) < 0)
         source = NULL;
      mtl_library *library =
         source ? mtl_new_library(dev->mtl_compiler_handle, source,
                                  MTL_LANGUAGE_VERSION_4_0, MTL_MATH_MODE_SAFE,
                                  MTL_MATH_FLOATING_POINT_FUNCTIONS_PRECISE)
                : NULL;
      free(source);
      bool ok = library != NULL;
      for (unsigned i = 0; ok && i < KK_MFX_FG_PASSES; i++) {
         mtl_function_descriptor *function =
            mtl_new_library_function_descriptor(library, kk_mfx_fg_functions[i]);
         pipelines[i] = function ? mtl_new_compute_pipeline_state(
                                      dev->mtl_compiler_handle, function, 256)
                                 : NULL;
         if (function)
            mtl_release(function);
         ok = pipelines[i] != NULL;
      }
      if (library)
         mtl_release(library);
      if (ok && !dev->mfx.fg_table) {
         dev->mfx.fg_table =
            mtl_fx_new_compute_table(dev->mtl_handle, KK_MFX_FG_TEXTURES);
         ok = dev->mfx.fg_table != NULL;
      }
      if (!ok) {
         for (unsigned i = 0; i < KK_MFX_FG_PASSES; i++) {
            if (pipelines[i])
               mtl_release(pipelines[i]);
            pipelines[i] = NULL;
         }
         fprintf(stderr, "[kk] mfx: couldn't build the frame generation "
                         "fix-up passes; frames are generated without them\n");
      }
   }
   return pipelines[KK_MFX_FG_PASSES - 1] != NULL;
}

static void
kk_mfx_fg_release_scratch(struct kk_device *dev, mtl_texture **textures,
                          unsigned count)
{
   for (unsigned i = 0; i < count; i++) {
      if (textures[i]) {
         kk_device_remove_heap_from_residency_set(dev, textures[i]);
         mtl_release(textures[i]);
         textures[i] = NULL;
      }
   }
}

/* The disocclusion pass's buffer and textures, made on first use. Called with
 * dev->mfx.mutex held. */
static bool
kk_mfx_fg_disocc_scratch(struct kk_device *dev,
                         struct kk_mfx_interpolator *interpolator,
                         bool direct)
{
   if (interpolator->keys && interpolator->spread &&
       (direct || interpolator->fixed))
      return true;
   if (interpolator->fg_failed)
      return false;
   const uint32_t rw =
      MTL_TEXTURE_USAGE_SHADER_READ | MTL_TEXTURE_USAGE_SHADER_WRITE;
   const uint32_t w = interpolator->desc.input_width;
   const uint32_t h = interpolator->desc.input_height;
   const uint32_t tw = DIV_ROUND_UP(w, KK_MFX_FG_TILE);
   const uint32_t th = DIV_ROUND_UP(h, KK_MFX_FG_TILE);
   const struct {
      mtl_texture **texture;
      enum mtl_pixel_format format;
      uint32_t width, height, usage;
   } scratch[] = {
      {&interpolator->dm, MTL_PIXEL_FORMAT_R32G32_UINT, w, h, rw},
      {&interpolator->cls, MTL_PIXEL_FORMAT_R16G16B16A16_FLOAT, w, h, rw},
      {&interpolator->tiles, MTL_PIXEL_FORMAT_R32G32B32A32_FLOAT, tw, th, rw},
      {&interpolator->spread, MTL_PIXEL_FORMAT_R16G16B16A16_FLOAT, tw, th, rw},
      {&interpolator->fixed, interpolator->desc.output_format,
       interpolator->desc.output_width, interpolator->desc.output_height, rw},
   };
   const unsigned count = ARRAY_SIZE(scratch) - (direct ? 1 : 0);
   bool ok = true;
   if (!interpolator->keys) {
      interpolator->keys_clear = false;
      ok = kk_alloc_bo(dev, &dev->vk.base, (uint64_t)w * h * 4, 16,
                       &interpolator->keys) == VK_SUCCESS;
      if (!ok)
         interpolator->keys = NULL;
   }
   for (unsigned i = 0; i < count; i++) {
      if (*scratch[i].texture)
         continue;
      *scratch[i].texture = mtl_fx_new_scratch_texture(
         dev->mtl_handle, scratch[i].format, scratch[i].width,
         scratch[i].height, scratch[i].usage);
      if (*scratch[i].texture)
         kk_device_add_heap_to_residency_set(dev, *scratch[i].texture);
      else
         ok = false;
   }
   if (ok && !(dev->mfx.fg_logged & (direct ? 1 : 2))) {
      dev->mfx.fg_logged |= direct ? 1 : 2;
      fprintf(stderr, "[kk] mfx: disocclusion fix-up %s\n",
              direct ? "into the output image" : "into a copy");
   }
   if (!ok) {
      for (unsigned i = 0; i < ARRAY_SIZE(scratch); i++)
         kk_mfx_fg_release_scratch(dev, scratch[i].texture, 1);
      if (interpolator->keys)
         kk_destroy_bo(dev, interpolator->keys);
      interpolator->keys = NULL;
      interpolator->fg_failed = true;
      fprintf(stderr, "[kk] mfx: no memory for the disocclusion pass; frames "
                      "are generated without it\n");
   }
   return ok;
}

static bool
kk_mfx_fg_readable(mtl_texture *texture)
{
   return texture &&
          (mtl_texture_get_usage(texture) & MTL_TEXTURE_USAGE_SHADER_READ);
}

/* KK_MFX_FG_DILATE: the motion texture to hand the interpolator, or NULL to
 * use the game's. Called with no encoder open. */
static mtl_texture *
kk_mfx_fg_encode_dilate(struct kk_cmd_buffer *cmd,
                        struct kk_mfx_interpolator *interpolator,
                        mtl_texture *depth, mtl_texture *motion,
                        const struct kk_mfx_fg_constants *constants)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   if (!kk_mfx_fg_readable(depth) || !kk_mfx_fg_readable(motion) ||
       interpolator->dilate_failed)
      return NULL;
   const unsigned kind =
      kk_mfx_fg_depth_is_color(mtl_texture_get_pixel_format(depth));
   const struct kk_ptr buffer =
      kk_pool_upload(cmd, constants, sizeof(*constants), 16);
   if (!buffer.gpu)
      return NULL;

   mtl_texture *result = NULL;
   simple_mtx_lock(&dev->mfx.mutex);
   if (!interpolator->dilated_motion) {
      interpolator->dilated_motion = mtl_fx_interpolator_new_motion_texture(
         dev->mtl_handle, interpolator->handle);
      if (interpolator->dilated_motion)
         kk_device_add_heap_to_residency_set(dev, interpolator->dilated_motion);
      else
         interpolator->dilate_failed = true;
   }
   if (interpolator->dilated_motion && kk_mfx_fg_get_pipelines(dev, kind)) {
      mtl_texture *const textures[] = {depth, motion,
                                       interpolator->dilated_motion};
      kk_cmd_note_direct_encode(cmd);
      mtl_fx_encode_compute_pass(
         cmd->metal.cmd_buf, dev->mfx.fg_pipelines[kind][KK_MFX_FG_DILATE],
         dev->mfx.fg_table, textures, ARRAY_SIZE(textures), buffer.gpu,
         constants->in_width, constants->in_height);
      result = interpolator->dilated_motion;
   }
   simple_mtx_unlock(&dev->mfx.mutex);
   return result;
}

/* The fix pass of KK_MFX_FG_DISOCC, when it writes into the app's image after
 * the generated frame was copied there */
struct kk_mfx_fg_fix {
   uint64_t buffer;
   unsigned kind;
   mtl_texture *textures[6];
   uint32_t width, height;
};

static bool
kk_mfx_fg_format_writable(enum mtl_pixel_format format)
{
   switch (format) {
   case MTL_PIXEL_FORMAT_R8G8B8A8_UNORM:
   case MTL_PIXEL_FORMAT_B8G8R8A8_UNORM:
   case MTL_PIXEL_FORMAT_R10G10B10A2_UNORM:
   case MTL_PIXEL_FORMAT_B10G10R10A2_UNORM:
   case MTL_PIXEL_FORMAT_R16G16B16A16_FLOAT:
   case MTL_PIXEL_FORMAT_R32G32B32A32_FLOAT:
      return true;
   default:
      return false;
   }
}

/* KK_MFX_FG_DISOCC, in `encoder` (the command buffer's compute encoder,
 * ordered after the interpolator). When the app's image (output, its view at
 * level 0 / layer 0, the frame at out_x, out_y) can be written by shaders,
 * leaves the generated frame as it is and fills `later` with the fix pass,
 * which kk_mfx_fg_encode_disocc_fix runs once the frame is in the image; else
 * fixes the generated frame into the interpolator's fixed texture. Returns
 * the texture to copy into the app's image, or NULL to keep the output as it
 * is (and nothing for later). */
static mtl_texture *
kk_mfx_fg_encode_disocc(struct kk_cmd_buffer *cmd, mtl_compute_encoder *encoder,
                        struct kk_mfx_interpolator *interpolator,
                        mtl_texture *color, mtl_texture *depth,
                        mtl_texture *motion, mtl_texture *ui,
                        mtl_texture *output, bool output_base, uint32_t out_x,
                        uint32_t out_y, const struct kk_mfx_fg_constants *base,
                        struct kk_mfx_fg_fix *later)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   later->buffer = 0;
   if (!kk_mfx_fg_readable(color) || !kk_mfx_fg_readable(depth) ||
       !kk_mfx_fg_readable(motion) || (ui && !kk_mfx_fg_readable(ui)) ||
       mtl_texture_get_width(color) <
          (uint64_t)base->color_x + base->out_width ||
       mtl_texture_get_height(color) <
          (uint64_t)base->color_y + base->out_height ||
       mtl_texture_get_width(depth) < base->in_width ||
       mtl_texture_get_height(depth) < base->in_height ||
       mtl_texture_get_width(motion) < base->in_width ||
       mtl_texture_get_height(motion) < base->in_height ||
       (ui && (mtl_texture_get_width(ui) < base->out_width ||
               mtl_texture_get_height(ui) < base->out_height)))
      return NULL;
   const unsigned kind =
      kk_mfx_fg_depth_is_color(mtl_texture_get_pixel_format(depth));
   const bool direct =
      output_base &&
      (mtl_texture_get_usage(output) & MTL_TEXTURE_USAGE_SHADER_WRITE) &&
      kk_mfx_fg_format_writable(mtl_texture_get_pixel_format(output)) &&
      mtl_texture_get_width(output) >= (uint64_t)out_x + base->out_width &&
      mtl_texture_get_height(output) >= (uint64_t)out_y + base->out_height;
   struct kk_mfx_fg_constants constants = *base;
   constants.tile_count_x = DIV_ROUND_UP(base->in_width, KK_MFX_FG_TILE);
   constants.tile_count_y = DIV_ROUND_UP(base->in_height, KK_MFX_FG_TILE);
   constants.dilate = kk_mfx_fg_config.dilate_tiles;
   constants.active_min = kk_mfx_fg_config.active_min;
   if (direct) {
      constants.out_x = out_x;
      constants.out_y = out_y;
   } else {
      constants.flags |= KK_MFX_FG_COPY;
   }

   mtl_texture *result = NULL;
   simple_mtx_lock(&dev->mfx.mutex);
   struct kk_ptr buffer = {0};
   if (kk_mfx_fg_disocc_scratch(dev, interpolator, direct) &&
       kk_mfx_fg_get_pipelines(dev, kind)) {
      constants.keys = interpolator->keys->gpu;
      buffer = kk_pool_upload(cmd, &constants, sizeof(constants), 16);
   }
   if (buffer.gpu) {
      mtl_compute_pipeline_state *const *pipelines = dev->mfx.fg_pipelines[kind];
      struct kk_mfx_interpolator *ip = interpolator;
      mtl_texture *const splat[] = {depth, motion, ip->dm};
      mtl_texture *const classify[] = {ip->dm, ip->cls, ip->tiles};
      mtl_texture *const tiles[] = {ip->tiles, ip->spread};
      mtl_texture *const fix[] = {ip->output, color,      ui ? ui : ip->output,
                                  ip->cls,    ip->spread, direct ? output : ip->fixed};
      const struct {
         enum kk_mfx_fg_pass pass;
         mtl_texture *const *textures;
         uint32_t count, width, height, group_width, group_height;
      } passes[] = {
         {KK_MFX_FG_CLEAR, NULL, 0, constants.in_width, constants.in_height,
          0, 0},
         {KK_MFX_FG_SPLAT, splat, ARRAY_SIZE(splat), constants.in_width,
          constants.in_height, 0, 0},
         /* Whole 32x8 threadgroups: four tiles each */
         {KK_MFX_FG_CLASSIFY, classify, ARRAY_SIZE(classify),
          align(constants.tile_count_x, 4) * KK_MFX_FG_TILE,
          constants.tile_count_y * KK_MFX_FG_TILE, 4 * KK_MFX_FG_TILE,
          KK_MFX_FG_TILE},
         {KK_MFX_FG_TILES, tiles, ARRAY_SIZE(tiles), constants.tile_count_x,
          constants.tile_count_y, 0, 0},
         /* One thread per depth/motion pixel */
         {KK_MFX_FG_FIX, fix, ARRAY_SIZE(fix), constants.in_width,
          constants.in_height, 0, 0},
      };
      struct mtl_fx_compute_dispatch dispatches[ARRAY_SIZE(passes)];
      uint32_t count = 0;
      /* The clear only once (each fix pass clears for the next frame); the
       * fix pass later when it writes into the app's image */
      const unsigned last = ARRAY_SIZE(passes) - (direct ? 1 : 0);
      for (unsigned i = ip->keys_clear ? 1 : 0; i < last; i++) {
         dispatches[count++] = (struct mtl_fx_compute_dispatch){
            .pipeline = pipelines[passes[i].pass],
            .textures = passes[i].textures,
            .texture_count = passes[i].count,
            .width = passes[i].width,
            .height = passes[i].height,
            .group_width = passes[i].group_width,
            .group_height = passes[i].group_height,
         };
      }
      mtl_fx_encode_compute_passes(encoder, dev->mfx.fg_table, buffer.gpu,
                                   dispatches, count, false);
      /* The encoder's own table back for the commands after */
      mtl_compute_set_argument_table(encoder, cmd->argument_table);
      ip->keys_clear = true;
      if (direct) {
         later->buffer = buffer.gpu;
         later->kind = kind;
         memcpy(later->textures, fix, sizeof(fix));
         later->width = constants.in_width;
         later->height = constants.in_height;
         result = ip->output;
      } else {
         result = ip->fixed;
      }
   }
   simple_mtx_unlock(&dev->mfx.mutex);
   return result;
}

/* KK_MFX_FG_DISOCC's fix pass into the app's image (see above), after the
 * generated frame was copied there in `encoder` */
static void
kk_mfx_fg_encode_disocc_fix(struct kk_cmd_buffer *cmd,
                            mtl_compute_encoder *encoder,
                            const struct kk_mfx_fg_fix *fix)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   simple_mtx_lock(&dev->mfx.mutex);
   const struct mtl_fx_compute_dispatch dispatch = {
      .pipeline = dev->mfx.fg_pipelines[fix->kind][KK_MFX_FG_FIX],
      .textures = fix->textures,
      .texture_count = ARRAY_SIZE(fix->textures),
      .width = fix->width,
      .height = fix->height,
   };
   mtl_fx_encode_compute_passes(encoder, dev->mfx.fg_table, fix->buffer,
                                &dispatch, 1, true);
   mtl_compute_set_argument_table(encoder, cmd->argument_table);
   simple_mtx_unlock(&dev->mfx.mutex);
}

/* The KK_MFX_INTERPOLATE_UI_PQ pass's pipeline and argument table, built
 * once. Called with dev->mfx.mutex held. */
static mtl_compute_pipeline_state *
kk_mfx_get_ui_pq_pipeline(struct kk_device *dev)
{
   if (!dev->mfx.ui_pq_tried) {
      dev->mfx.ui_pq_tried = true;
      mtl_library *library = mtl_new_library(
         dev->mtl_compiler_handle, kk_mfx_ui_pq_source,
         MTL_LANGUAGE_VERSION_4_0, MTL_MATH_MODE_SAFE,
         MTL_MATH_FLOATING_POINT_FUNCTIONS_PRECISE);
      mtl_function_descriptor *function =
         library ? mtl_new_library_function_descriptor(library, "kk_mfx_ui_pq")
                 : NULL;
      mtl_compute_pipeline_state *pipeline =
         function ? mtl_new_compute_pipeline_state(dev->mtl_compiler_handle,
                                                   function, 256)
                  : NULL;
      mtl_argument_table *table =
         pipeline ? mtl_fx_new_compute_table(dev->mtl_handle, 4) : NULL;
      if (function)
         mtl_release(function);
      if (library)
         mtl_release(library);
      if (pipeline && table) {
         dev->mfx.ui_pq_pipeline = pipeline;
         dev->mfx.ui_pq_table = table;
      } else {
         if (pipeline)
            mtl_release(pipeline);
         fprintf(stderr, "[kk] mfx: couldn't build the HDR UI pass; the UI "
                         "goes over generated frames as it is\n");
      }
   }
   return dev->mfx.ui_pq_pipeline;
}

void
kk_mfx_cmd_interpolate(struct kk_cmd_buffer *cmd,
                       const struct kk_mfx_interpolate_params *params)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);

   if (params->magic != KK_MFX_INTERPOLATE_MAGIC ||
       params->version != KK_MFX_INTERPOLATE_VERSION) {
      kk_mfx_warn("bad interpolation parameter block", params->magic);
      return;
   }
   if (!params->width || !params->height || !params->input_width ||
       !params->input_height) {
      kk_mfx_warn("empty interpolation size", 0);
      return;
   }

   const struct {
      uint64_t handle;
      const char *name;
   } inputs[] = {
      {params->color, "color"},
      {params->depth, "depth"},
      {params->motion, "motion"},
      {params->output, "output"},
   };
   struct kk_image_view *views[4];
   for (unsigned i = 0; i < ARRAY_SIZE(inputs); i++) {
      views[i] = kk_mfx_view_from_handle(dev, inputs[i].handle);
      if (!views[i]) {
         kk_mfx_warn(inputs[i].name, inputs[i].handle);
         return;
      }
   }
   struct kk_image_view *prev_view =
      params->prev_color ? kk_mfx_view_from_handle(dev, params->prev_color)
                         : NULL;
   const bool ui_separate = params->flags & KK_MFX_INTERPOLATE_UI_SEPARATE;
   struct kk_image_view *ui_view =
      params->ui ? kk_mfx_view_from_handle(dev, params->ui) : NULL;

   mtl_texture *color = kk_mfx_view_texture(views[0]);
   mtl_texture *depth = kk_mfx_view_texture(views[1]);
   mtl_texture *motion = kk_mfx_view_texture(views[2]);
   struct kk_image_view *output_view = views[3];
   struct kk_image *output_image =
      container_of(output_view->vk.image, struct kk_image, vk);
   mtl_texture *output = output_image->planes[0].mtl_handle;
   mtl_texture *ui = ui_view ? kk_mfx_view_texture(ui_view) : NULL;
   bool ui_pq = ui && ui_separate &&
                (params->flags & KK_MFX_INTERPOLATE_UI_PQ) &&
                (mtl_texture_get_usage(ui) & MTL_TEXTURE_USAGE_SHADER_READ);
   if (ui_pq) {
      /* Decided before the interpolator, whose UI format depends on it */
      simple_mtx_lock(&dev->mfx.mutex);
      ui_pq = kk_mfx_get_ui_pq_pipeline(dev) != NULL;
      simple_mtx_unlock(&dev->mfx.mutex);
   }

   const struct mtl_fx_frame_interpolator_desc desc = {
      .color_format = mtl_texture_get_pixel_format(color),
      .depth_format = mtl_texture_get_pixel_format(depth),
      .motion_format = mtl_texture_get_pixel_format(motion),
      .output_format = mtl_texture_get_pixel_format(output),
      /* UI_PQ: MetalFX gets the driver's PQ copy of the UI */
      .ui_format = !ui ? MTL_PIXEL_FORMAT_INVALID
                   : ui_pq ? MTL_PIXEL_FORMAT_R16G16B16A16_FLOAT
                           : mtl_texture_get_pixel_format(ui),
      .input_width = params->input_width,
      .input_height = params->input_height,
      .output_width = params->width,
      .output_height = params->height,
   };

   simple_mtx_lock(&dev->mfx.mutex);
   struct kk_mfx_interpolator *interpolator = kk_mfx_get_interpolator(dev, &desc);
   simple_mtx_unlock(&dev->mfx.mutex);
   if (!interpolator) {
      kk_mfx_warn("no frame interpolator for these formats and sizes",
                  params->color);
      return;
   }
   const uint32_t needed = mtl_fx_interpolator_input_usage(interpolator->handle);
   if ((mtl_texture_get_usage(color) & needed) != needed ||
       (mtl_texture_get_usage(depth) & needed) != needed ||
       (mtl_texture_get_usage(motion) & needed) != needed) {
      kk_mfx_warn("an interpolation input lacks the usage MetalFX needs", needed);
      return;
   }

   /* MetalFX encodes its own passes, so no encoder may be open */
   if (cmd->metal.render) {
      kk_apply_attachment_store_ops(cmd, true);
      cs_end(cmd);
      kk_cmd_buffer_dirty_all_gfx(cmd);
      cmd->state.gfx.need_to_start_render_pass = true;
   }
   cs_end(cmd);

   const float mv_scale_x = kk_mfx_signs.motion_x * params->mv_scale_x;
   const float mv_scale_y = kk_mfx_signs.motion_y * params->mv_scale_y;
   const struct kk_mfx_fg_constants fg_constants = {
      .in_width = params->input_width,
      .in_height = params->input_height,
      .out_width = params->width,
      .out_height = params->height,
      .color_x = params->color_x,
      .color_y = params->color_y,
      .mv_scale_x = mv_scale_x,
      .mv_scale_y = mv_scale_y,
      .out_per_in_x = (float)params->width / params->input_width,
      .out_per_in_y = (float)params->height / params->input_height,
      /* MetalFX generates the frame halfway */
      .t = 0.5f,
      .flags = ((params->flags & KK_MFX_INTERPOLATE_DEPTH_INVERTED)
                   ? KK_MFX_FG_REVERSED
                   : 0) |
               (ui ? (ui_separate ? KK_MFX_FG_UI_SEPARATE
                                  : KK_MFX_FG_UI_COMPOSITED)
                   : 0) |
               (kk_mfx_fg_config.debug ? KK_MFX_FG_DEBUG : 0),
      .depth_eps = kk_mfx_fg_config.depth_eps,
      .motion_abs = kk_mfx_fg_config.motion_abs,
      .motion_rel = kk_mfx_fg_config.motion_rel,
      .ui_threshold = 0.01f,
   };
   mtl_texture *interpolator_motion = motion;
   if (kk_mfx_fg_config.dilate) {
      mtl_texture *dilated = kk_mfx_fg_encode_dilate(cmd, interpolator, depth,
                                                     motion, &fg_constants);
      if (dilated)
         interpolator_motion = dilated;
   }

   simple_mtx_lock(&dev->mfx.mutex);
   /* KK_MFX_INTERPOLATE_UI_PQ: the UI in PQ for MetalFX, and the real frame
    * with it composited, before the interpolation */
   bool real_composited = false;
   mtl_texture *frame_ui = ui;
   if (ui_pq) {
      frame_ui = NULL;
      mtl_compute_pipeline_state *pipeline = kk_mfx_get_ui_pq_pipeline(dev);
      if (pipeline && !interpolator->ui_pq && !interpolator->ui_pq_failed) {
         interpolator->ui_pq = mtl_fx_new_scratch_texture(
            dev->mtl_handle, MTL_PIXEL_FORMAT_R16G16B16A16_FLOAT, params->width,
            params->height,
            MTL_TEXTURE_USAGE_SHADER_READ | MTL_TEXTURE_USAGE_SHADER_WRITE);
         if (interpolator->ui_pq)
            kk_device_add_heap_to_residency_set(dev, interpolator->ui_pq);
         else
            interpolator->ui_pq_failed = true;
      }
      /* The real frame is composited into a texture of the driver's and
       * copied to output_real with the plain copy below: writing DLSS-G's
       * OutputReal straight from the pass went with GPU timeouts in DOOM:
       * The Dark Ages. KK_MFX_UI_PQ_REAL=0: color is copied (no UI). */
      static int real_wanted = -1;
      if (real_wanted < 0)
         real_wanted = debug_get_bool_option("KK_MFX_UI_PQ_REAL", true);
      if (real_wanted && params->output_real && !interpolator->real_ui &&
          !interpolator->ui_pq_failed) {
         interpolator->real_ui = mtl_fx_new_scratch_texture(
            dev->mtl_handle, interpolator->desc.output_format, params->width,
            params->height,
            MTL_TEXTURE_USAGE_SHADER_READ | MTL_TEXTURE_USAGE_SHADER_WRITE);
         if (interpolator->real_ui)
            kk_device_add_heap_to_residency_set(dev, interpolator->real_ui);
      }
      mtl_texture *real = real_wanted && params->output_real
                             ? interpolator->real_ui : NULL;
      const uint32_t nits = KK_MFX_INTERPOLATE_UI_NITS(params->flags);
      const struct kk_mfx_ui_pq_constants constants = {
         .width = params->width,
         .height = params->height,
         .color_x = params->color_x,
         .color_y = params->color_y,
         .real_x = 0,
         .real_y = 0,
         .scale = (nits ? nits : 203) / 10000.0f,
         .real = real != NULL,
      };
      struct kk_ptr buffer =
         kk_pool_upload(cmd, &constants, sizeof(constants), 16);
      if (pipeline && interpolator->ui_pq && buffer.gpu) {
         /* Unused binding slots get the UI copy (never written there) */
         mtl_texture *const textures[] = {ui, color, interpolator->ui_pq,
                                          real ? real : interpolator->ui_pq};
         kk_cmd_note_direct_encode(cmd);
         mtl_fx_encode_compute_pass(cmd->metal.cmd_buf, pipeline,
                                    dev->mfx.ui_pq_table, textures,
                                    ARRAY_SIZE(textures), buffer.gpu,
                                    params->width, params->height);
         frame_ui = interpolator->ui_pq;
         real_composited = real != NULL;
         static bool reported;
         if (!p_atomic_xchg(&reported, true))
            fprintf(stderr, "[kk] mfx: HDR UI: the UI goes to PQ at %u nits "
                    "for generated frames%s\n", nits ? nits : 203,
                    real ? ", and over the real frame" : "");
      }
   }
   /* Without a previous frame there is nothing to interpolate from yet: the
    * current color stands in, with history reset */
   mtl_texture *prev = prev_view ? kk_mfx_view_texture(prev_view)
                                 : interpolator->prev_color;
   const bool first = !prev_view && !interpolator->has_prev_color;
   const float fov_degrees =
      params->fov > 0.0f ? params->fov * (180.0f / (float)M_PI) : 60.0f;
   const struct mtl_fx_frame_interpolator_frame frame = {
      .color = color,
      .prev_color = first ? color : prev,
      .depth = depth,
      .motion = interpolator_motion,
      .ui = frame_ui,
      .output = interpolator->output,
      .motion_scale_x = mv_scale_x,
      .motion_scale_y = mv_scale_y,
      .jitter_x = kk_mfx_signs.jitter_x * params->jitter_x,
      .jitter_y = kk_mfx_signs.jitter_y * params->jitter_y,
      .delta_time = params->delta_time > 0.0f ? params->delta_time : 1.0f / 60.0f,
      .near_plane = params->near_plane > 0.0f ? params->near_plane : 0.1f,
      .far_plane = params->far_plane > 0.0f ? params->far_plane : 10000.0f,
      .field_of_view = fov_degrees,
      .aspect_ratio = params->aspect_ratio > 0.0f
                         ? params->aspect_ratio
                         : (float)params->width / params->height,
      .reset = first || (params->flags & KK_MFX_INTERPOLATE_RESET),
      .depth_reversed = params->flags & KK_MFX_INTERPOLATE_DEPTH_INVERTED,
      .ui_composited = ui && !ui_separate,
   };
   cmd->counts.mfx_interpolations++;
   kk_cmd_note_direct_encode(cmd);
   mtl_fx_frame_interpolator_encode(interpolator->handle, cmd->metal.cmd_buf,
                                    &frame);
   interpolator->has_prev_color = true;
   simple_mtx_unlock(&dev->mfx.mutex);

   /* Once MetalFX is done: the disocclusion fix-up, the generated frame into
    * the app's image, and this frame's color kept for the next interpolation */
   mtl_compute_encoder *encoder = cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_MFX);
   mtl_barrier_after_queue_stages(encoder, MTL_STAGE_ALL, MTL_STAGE_ALL);

   /* The fix-up compares against the frame MetalFX interpolated from, so not
    * on the first frame after a reset */
   mtl_texture *generated = interpolator->output;
   struct kk_mfx_fg_fix fix_later = {0};
   if (kk_mfx_fg_config.disocc && !frame.reset) {
      mtl_texture *fixed = kk_mfx_fg_encode_disocc(
         cmd, encoder, interpolator, color, depth, motion, ui, output,
         output_view->vk.base_array_layer == 0 &&
            output_view->vk.base_mip_level == 0,
         params->output_x, params->output_y, &fg_constants, &fix_later);
      if (fixed)
         generated = fixed;
   }
   mtl_copy_from_texture_to_texture(
      encoder, generated, 0, 0, (struct mtl_origin){0, 0, 0},
      (struct mtl_size){params->width, params->height, 1}, output,
      output_view->vk.base_array_layer, output_view->vk.base_mip_level,
      (struct mtl_origin){params->output_x, params->output_y, 0});
   if (fix_later.buffer)
      kk_mfx_fg_encode_disocc_fix(cmd, encoder, &fix_later);
   if (!prev_view) {
      mtl_copy_from_texture_to_texture(
         encoder, color, 0, 0,
         (struct mtl_origin){params->color_x, params->color_y, 0},
         (struct mtl_size){params->width, params->height, 1},
         interpolator->prev_color, 0, 0, (struct mtl_origin){0, 0, 0});
   }
   struct kk_image_view *real_view =
      params->output_real ? kk_mfx_view_from_handle(dev, params->output_real)
                          : NULL;
   /* Not when the real frame is already where the output goes (another view of
    * the same image): copying a texture onto itself is undefined in Metal */
   if (real_view &&
       (real_composited ||
        real_view->vk.image != views[0]->vk.image ||
        real_view->vk.base_array_layer != views[0]->vk.base_array_layer ||
        real_view->vk.base_mip_level != views[0]->vk.base_mip_level ||
        params->color_x != params->output_x ||
        params->color_y != params->output_y)) {
      struct kk_image *real_image =
         container_of(real_view->vk.image, struct kk_image, vk);
      /* UI_PQ: the composited real frame, else this frame's color */
      mtl_copy_from_texture_to_texture(
         encoder, real_composited ? interpolator->real_ui : color, 0, 0,
         real_composited ? (struct mtl_origin){0, 0, 0}
                         : (struct mtl_origin){params->color_x, params->color_y, 0},
         (struct mtl_size){params->width, params->height, 1},
         real_image->planes[0].mtl_handle, real_view->vk.base_array_layer,
         real_view->vk.base_mip_level,
         (struct mtl_origin){params->output_x, params->output_y, 0});
   }
}

/* The upscale input sanitizing pipeline and its argument table, built once */
static mtl_compute_pipeline_state *
kk_mfx_get_sanitize_pipeline(struct kk_device *dev)
{
   simple_mtx_lock(&dev->mfx.mutex);
   if (!dev->mfx.sanitize_tried) {
      dev->mfx.sanitize_tried = true;
      mtl_library *library = mtl_new_library(
         dev->mtl_compiler_handle, kk_mfx_sanitize_source,
         MTL_LANGUAGE_VERSION_4_0, MTL_MATH_MODE_SAFE,
         MTL_MATH_FLOATING_POINT_FUNCTIONS_PRECISE);
      mtl_function_descriptor *function =
         library ? mtl_new_library_function_descriptor(library,
                                                       "kk_mfx_sanitize")
                 : NULL;
      mtl_compute_pipeline_state *pipeline =
         function ? mtl_new_compute_pipeline_state(dev->mtl_compiler_handle,
                                                   function, 256)
                  : NULL;
      mtl_argument_table *table =
         pipeline ? mtl_fx_new_compute_table(dev->mtl_handle, 2) : NULL;
      if (function)
         mtl_release(function);
      if (library)
         mtl_release(library);
      if (pipeline && table) {
         dev->mfx.sanitize_pipeline = pipeline;
         dev->mfx.sanitize_table = table;
      } else {
         if (pipeline)
            mtl_release(pipeline);
         fprintf(stderr, "[kk] mfx: couldn't build the input sanitizing pass\n");
      }
   }
   simple_mtx_unlock(&dev->mfx.mutex);
   return dev->mfx.sanitize_pipeline;
}

/* Formats that can hold NaN and Inf (RGB9E5 and unorm formats can't) */
static bool
kk_mfx_format_holds_nan(enum mtl_pixel_format format)
{
   switch ((uint32_t)format) {
   case 25:  /* R16Float */
   case 55:  /* R32Float */
   case 65:  /* RG16Float */
   case 92:  /* RG11B10Float */
   case 105: /* RG32Float */
   case 115: /* RGBA16Float */
   case 125: /* RGBA32Float */
      return true;
   default:
      return false;
   }
}

/* KK_MFX_CTL: see kk_mfx.h. Missing keys and a missing file change nothing.
 * "merge=0|1" is KK_MERGE_PASSES (kk_cmd_draw.c). */
static void
kk_mfx_read_ctl(struct kk_device *dev)
{
   static uint32_t calls;
   if (likely(!dev->mfx.ctl_path) || (p_atomic_inc_return(&calls) & 63u) != 1u)
      return;
   FILE *f = fopen(dev->mfx.ctl_path, "r");
   if (!f)
      return;
   char text[128] = {0};
   const size_t n = fread(text, 1, sizeof(text) - 1, f);
   fclose(f);
   text[n] = '\0';
   const char *s = strstr(text, "sanitize="), *d = strstr(text, "direct=");
   const char *m = strstr(text, "merge=");
   if (m && (m[6] == '1') != (p_atomic_read(&kk_merge_passes_ctl) > 0)) {
      fprintf(stderr, "[kk] mfx: control file: merge %c\n", m[6]);
      p_atomic_set(&kk_merge_passes_ctl, m[6] == '1');
   }
   const enum kk_mfx_sanitize_mode mode =
      s && s[9] == '0' ? KK_MFX_SANITIZE_OFF : KK_MFX_SANITIZE_NEIGHBOURS;
   const bool direct = d ? d[7] == '1' : dev->mfx.direct_output;
   if ((s && mode != dev->mfx.sanitize_mode) ||
       direct != dev->mfx.direct_output)
      fprintf(stderr, "[kk] mfx: control file: sanitize %d direct %d\n",
              s ? mode != KK_MFX_SANITIZE_OFF
                : dev->mfx.sanitize_mode != KK_MFX_SANITIZE_OFF,
              direct);
   if (s)
      dev->mfx.sanitize_mode = mode;
   dev->mfx.direct_output = direct;
}

/* KK_MFX_CTL is read at submits too, so that "merge=" also switches while
 * the app does not upscale */
void
kk_mfx_ctl_poll(struct kk_device *dev)
{
   kk_mfx_read_ctl(dev);
}

/* Writes the sanitized copy of src's region (x, y, width x height) to
 * *clean (created on first use, at the scaler's input size) and returns it,
 * or NULL to use src as it is. A NaN in src's first `channels` channels
 * (with KK_MFX_SANITIZE_FLAG_INF_INVALID also an Inf) invalidates the pixel.
 * Called with no encoder open. */
static mtl_texture *
kk_mfx_sanitize_input(struct kk_cmd_buffer *cmd, struct kk_mfx_scaler *scaler,
                      mtl_texture *src, mtl_texture **clean, uint32_t x,
                      uint32_t y, uint32_t width, uint32_t height,
                      uint32_t clean_width, uint32_t clean_height, float lo,
                      float hi, uint32_t channels, uint32_t flags)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   const enum mtl_pixel_format format = mtl_texture_get_pixel_format(src);
   if (dev->mfx.sanitize_mode == KK_MFX_SANITIZE_OFF ||
       !kk_mfx_format_holds_nan(format) ||
       !(mtl_texture_get_usage(src) & MTL_TEXTURE_USAGE_SHADER_READ) ||
       mtl_texture_get_width(src) < (uint64_t)x + width ||
       mtl_texture_get_height(src) < (uint64_t)y + height ||
       width > clean_width || height > clean_height)
      return NULL;
   mtl_compute_pipeline_state *pipeline = kk_mfx_get_sanitize_pipeline(dev);
   if (!pipeline)
      return NULL;
   const struct kk_mfx_sanitize_constants constants = {
      .width = width, .height = height, .x = x, .y = y, .lo = lo, .hi = hi,
      .channels = channels,
      .flags = dev->mfx.sanitize_mode == KK_MFX_SANITIZE_ZERO ? 0 : flags,
   };
   struct kk_ptr buffer = kk_pool_upload(cmd, &constants, sizeof(constants), 16);
   if (!buffer.gpu)
      return NULL;

   simple_mtx_lock(&dev->mfx.mutex);
   if (!*clean) {
      *clean = mtl_fx_new_writable_input_texture(dev->mtl_handle, scaler->handle,
                                                 format, clean_width,
                                                 clean_height);
      if (*clean) {
         kk_device_add_heap_to_residency_set(dev, *clean);
         static bool reported;
         if (!p_atomic_xchg(&reported, true))
            fprintf(stderr, "[kk] mfx: upscale inputs go through a NaN/Inf "
                            "sanitizing pass (%s)\n",
                    dev->mfx.sanitize_mode == KK_MFX_SANITIZE_ZERO
                       ? "as 0"
                       : "neighbours");
      }
   }
   mtl_texture *result = *clean;
   if (result) {
      mtl_texture *const textures[] = {src, result};
      kk_cmd_note_direct_encode(cmd);
      mtl_fx_encode_compute_pass(cmd->metal.cmd_buf, pipeline,
                                 dev->mfx.sanitize_table, textures,
                                 ARRAY_SIZE(textures), buffer.gpu, width,
                                 height);
   }
   simple_mtx_unlock(&dev->mfx.mutex);
   return result;
}

/* The reactive mask pipeline and its argument table, built once */
static mtl_compute_pipeline_state *
kk_mfx_get_reactive_pipeline(struct kk_device *dev)
{
   simple_mtx_lock(&dev->mfx.mutex);
   if (!dev->mfx.reactive_tried) {
      dev->mfx.reactive_tried = true;
      mtl_library *library = mtl_new_library(
         dev->mtl_compiler_handle, kk_mfx_reactive_source,
         MTL_LANGUAGE_VERSION_4_0, MTL_MATH_MODE_FAST,
         MTL_MATH_FLOATING_POINT_FUNCTIONS_FAST);
      mtl_function_descriptor *function =
         library ? mtl_new_library_function_descriptor(library, "kk_mfx_reactive")
                 : NULL;
      mtl_compute_pipeline_state *pipeline =
         function ? mtl_new_compute_pipeline_state(dev->mtl_compiler_handle,
                                                   function, 256)
                  : NULL;
      mtl_argument_table *table =
         pipeline ? mtl_fx_new_compute_table(dev->mtl_handle, 3) : NULL;
      if (function)
         mtl_release(function);
      if (library)
         mtl_release(library);
      if (pipeline && table) {
         dev->mfx.reactive_pipeline = pipeline;
         dev->mfx.reactive_table = table;
      } else {
         if (pipeline)
            mtl_release(pipeline);
         fprintf(stderr, "[kk] mfx: couldn't build the reactive mask pass\n");
      }
   }
   simple_mtx_unlock(&dev->mfx.mutex);
   return dev->mfx.reactive_pipeline;
}

void
kk_mfx_cmd_reactive(struct kk_cmd_buffer *cmd,
                    const struct kk_mfx_reactive_params *params)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);

   if (params->magic != KK_MFX_REACTIVE_MAGIC ||
       params->version != KK_MFX_REACTIVE_VERSION) {
      kk_mfx_warn("bad reactive mask parameter block", params->magic);
      return;
   }

   const struct {
      uint64_t handle;
      const char *name;
   } inputs[] = {
      {params->output, "reactive output"},
      {params->opaque, "reactive opaque color"},
      {params->color, "reactive color"},
   };
   struct kk_image_view *views[3];
   for (unsigned i = 0; i < ARRAY_SIZE(inputs); i++)
      views[i] = kk_mfx_view_from_handle(dev, inputs[i].handle);
   if (!views[0]) {
      kk_mfx_warn(inputs[0].name, inputs[0].handle);
      return;
   }
   /* From here on a failure leaves the app's mask unwritten, holding whatever
    * it held: upscales leave it out until a generation writes it */
   struct kk_image_view *output_view = views[0];
   struct kk_image *output_image =
      container_of(output_view->vk.image, struct kk_image, vk);
   for (unsigned i = 1; i < ARRAY_SIZE(inputs); i++) {
      if (!views[i]) {
         kk_mfx_warn(inputs[i].name, inputs[i].handle);
         kk_mfx_set_unwritten(dev, output_image, true);
         return;
      }
   }
   mtl_texture *opaque = kk_mfx_view_texture(views[1]);
   mtl_texture *color = kk_mfx_view_texture(views[2]);
   mtl_texture *output = output_image->planes[0].mtl_handle;
   if (!(mtl_texture_get_usage(opaque) & MTL_TEXTURE_USAGE_SHADER_READ) ||
       !(mtl_texture_get_usage(color) & MTL_TEXTURE_USAGE_SHADER_READ) ||
       !(mtl_texture_get_usage(output) & MTL_TEXTURE_USAGE_SHADER_WRITE) ||
       output_view->vk.base_array_layer || output_view->vk.base_mip_level) {
      kk_mfx_warn("a reactive mask image lacks shader access", params->output);
      kk_mfx_set_unwritten(dev, output_image, true);
      return;
   }
   /* Within all three images */
   const uint32_t width =
      MIN2(params->width,
           MIN3(mtl_texture_get_width(opaque), mtl_texture_get_width(color),
                mtl_texture_get_width(output)));
   const uint32_t height =
      MIN2(params->height,
           MIN3(mtl_texture_get_height(opaque), mtl_texture_get_height(color),
                mtl_texture_get_height(output)));
   if (!width || !height) {
      kk_mfx_warn("empty reactive mask size", params->output);
      kk_mfx_set_unwritten(dev, output_image, true);
      return;
   }

   mtl_compute_pipeline_state *pipeline = kk_mfx_get_reactive_pipeline(dev);
   if (!pipeline) {
      kk_mfx_set_unwritten(dev, output_image, true);
      return;
   }

   const struct kk_mfx_reactive_constants constants = {
      .width = width,
      .height = height,
      .scale = params->scale,
      .threshold = params->threshold,
      .binary_value = params->binary_value,
      .flags = params->flags,
   };
   const struct kk_ptr buffer =
      kk_pool_upload(cmd, &constants, sizeof(constants), 16);
   if (!buffer.gpu) {
      kk_mfx_warn("no memory for the reactive mask pass", params->output);
      kk_mfx_set_unwritten(dev, output_image, true);
      return;
   }

   /* The pass opens its own encoder, so no other may be open */
   if (cmd->metal.render) {
      kk_apply_attachment_store_ops(cmd, true);
      cs_end(cmd);
      kk_cmd_buffer_dirty_all_gfx(cmd);
      cmd->state.gfx.need_to_start_render_pass = true;
   }
   cs_end(cmd);

   mtl_texture *const textures[] = {opaque, color, output};
   simple_mtx_lock(&dev->mfx.mutex);
   kk_cmd_note_direct_encode(cmd);
   mtl_fx_encode_compute_pass(cmd->metal.cmd_buf, pipeline,
                              dev->mfx.reactive_table, textures,
                              ARRAY_SIZE(textures), buffer.gpu, width, height);
   simple_mtx_unlock(&dev->mfx.mutex);
   kk_mfx_set_unwritten(dev, output_image, false);
}
