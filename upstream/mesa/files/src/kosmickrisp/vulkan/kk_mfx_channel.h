/*
 * SPDX-License-Identifier: MIT
 */

/* The private MetalFX upscale channel over VK_NVX_binary_import.
 *
 * Shared with the NGX runtime (crispier-ngx), so it only uses plain C types.
 *
 * - vkCreateCuModuleNVX with data that starts with KK_MFX_MODULE_MAGIC creates
 *   the upscaler module. Any other data is refused (no CUDA on Apple GPUs).
 * - vkCreateCuFunctionNVX with pName KK_MFX_FUNCTION_UPSCALE,
 *   KK_MFX_FUNCTION_INTERPOLATE or KK_MFX_FUNCTION_REACTIVE on it.
 * - vkCmdCuLaunchKernelNVX with that function, pParams pointing at a
 *   struct kk_mfx_upscale_params (or kk_mfx_interpolate_params,
 *   kk_mfx_reactive_params) and paramCount = sizeof(that struct), in bytes. (This deliberately differs from CUDA's meaning: Mesa's command
 *   replay copies paramCount bytes from pParams, so the block survives
 *   re-recording.) The grid and block sizes are ignored.
 *
 * Images are VK_NVX_image_view_handle 64-bit handles (vkGetImageViewHandle64NVX).
 * Values keep their DLSS meaning; the driver maps them onto MetalFX.
 */

#ifndef KK_MFX_CHANNEL_H
#define KK_MFX_CHANNEL_H 1

#include <stddef.h>
#include <stdint.h>

#define KK_MFX_MODULE_MAGIC "KKMETALFX1"
#define KK_MFX_FUNCTION_UPSCALE "kk_mfx_upscale"
#define KK_MFX_FUNCTION_INTERPOLATE "kk_mfx_interpolate"
/* Generates a reactive mask (FidelityFX's GenerateReactiveMask). Drivers that
 * create this function also take version 3 upscale blocks, so a runtime
 * creates it first and keeps sending version 2 blocks, without a mask, where
 * that fails: older drivers refuse version 3. */
#define KK_MFX_FUNCTION_REACTIVE "kk_mfx_reactive"

#define KK_MFX_PARAMS_MAGIC 0x584D4B4Bu /* "KKMX" */
/* Version 2 appended max_render_width/height and sharpness, version 3 the
 * reactive mask. The driver also takes version 1 and 2 blocks (paramCount =
 * KK_MFX_PARAMS_V1_SIZE or KK_MFX_PARAMS_V2_SIZE). */
#define KK_MFX_PARAMS_VERSION 3u

/* DLSS feature-create flags (NVSDK_NGX_DLSS_Feature_Flags) plus reset */
enum kk_mfx_flags {
   KK_MFX_FLAG_IS_HDR = 1u << 0,
   KK_MFX_FLAG_MV_LOW_RES = 1u << 1,
   KK_MFX_FLAG_MV_JITTERED = 1u << 2,
   KK_MFX_FLAG_DEPTH_INVERTED = 1u << 3,
   KK_MFX_FLAG_DO_SHARPENING = 1u << 5,
   KK_MFX_FLAG_AUTO_EXPOSURE = 1u << 6,
   KK_MFX_FLAG_RESET = 1u << 31,
};

struct kk_mfx_upscale_params {
   uint32_t magic;   /* KK_MFX_PARAMS_MAGIC */
   uint32_t version; /* KK_MFX_PARAMS_VERSION */

   /* Image view handles; exposure may be 0 */
   uint64_t color;
   uint64_t depth;
   uint64_t motion;
   uint64_t output;
   uint64_t exposure;

   /* Render size this frame: the part of color, depth and motion that holds
    * it. With dynamic resolution it changes from frame to frame, up to
    * max_render_width/height. */
   uint32_t render_width;
   uint32_t render_height;
   /* Output size, written at output_x/y */
   uint32_t output_width;
   uint32_t output_height;
   uint32_t color_x, color_y;
   uint32_t depth_x, depth_y;
   uint32_t motion_x, motion_y;
   uint32_t output_x, output_y;

   /* DLSS Jitter.Offset: the offset applied to the projection, in render pixels */
   float jitter_x, jitter_y;
   /* DLSS MV.Scale: multiplies the motion texture into render pixels */
   float mv_scale_x, mv_scale_y;
   /* DLSS.Pre.Exposure (1 if unused) */
   float pre_exposure;

   uint32_t flags; /* enum kk_mfx_flags */

   /* Version 2 */
   /* The largest render size of the feature (DLSS create Width/Height).
    * Informational: the driver sizes a scaler for each render size. */
   uint32_t max_render_width;
   uint32_t max_render_height;
   /* Sharpening after the upscale, 0 (off) to 1 (DLSS Sharpness when the
    * DoSharpening flag is set) */
   float sharpness;

   /* Version 3 */
   /* Image view handle of the reactive mask, or 0: a single-channel image at
    * render size, read at reactive_x/y. 0 keeps the history, 1 favours this
    * frame's color (FFX reactive, DLSS Bias.Current.Color.Mask). */
   uint64_t reactive;
   uint32_t reactive_x, reactive_y;
};

#define KK_MFX_PARAMS_V1_SIZE offsetof(struct kk_mfx_upscale_params, max_render_width)
#define KK_MFX_PARAMS_V2_SIZE offsetof(struct kk_mfx_upscale_params, reactive)
/* The size of version 2's struct, which older runtimes send */
_Static_assert(KK_MFX_PARAMS_V2_SIZE == 136, "version 2 block size");

/* Reactive mask generation: where color differs from opaque (the frame before
 * transparent and alpha-blended content), the mask is high */
#define KK_MFX_REACTIVE_MAGIC 0x524D4B4Bu /* "KKMR" */
#define KK_MFX_REACTIVE_VERSION 1u

/* FFX_UPSCALE_AUTOREACTIVEFLAGS_* */
enum kk_mfx_reactive_flags {
   KK_MFX_REACTIVE_TONEMAP = 1u << 0,
   KK_MFX_REACTIVE_INVERSE_TONEMAP = 1u << 1,
   KK_MFX_REACTIVE_THRESHOLD = 1u << 2,
   KK_MFX_REACTIVE_COMPONENTS_MAX = 1u << 3,
};

struct kk_mfx_reactive_params {
   uint32_t magic;   /* KK_MFX_REACTIVE_MAGIC */
   uint32_t version; /* KK_MFX_REACTIVE_VERSION */

   /* Image view handles: opaque and color are read, output is written. The
    * top-left width x height pixels of each are used. */
   uint64_t opaque;
   uint64_t color;
   uint64_t output;
   uint32_t width, height;

   /* The mask is |color - opaque| (largest channel or length) times scale;
    * with KK_MFX_REACTIVE_THRESHOLD it is binary_value where that reaches
    * threshold and 0 elsewhere */
   float scale;
   float threshold;
   float binary_value;
   uint32_t flags; /* enum kk_mfx_reactive_flags */
};

/* Frame generation (DLSS-G): a frame between the previous color and this one */
#define KK_MFX_INTERPOLATE_MAGIC 0x494D4B4Bu /* "KKMI" */
#define KK_MFX_INTERPOLATE_VERSION 1u

enum kk_mfx_interpolate_flags {
   KK_MFX_INTERPOLATE_RESET = 1u << 0,
   KK_MFX_INTERPOLATE_DEPTH_INVERTED = 1u << 1,
   /* ui holds the UI on its own (color is HUD-less); otherwise the UI is
    * already in color */
   KK_MFX_INTERPOLATE_UI_SEPARATE = 1u << 2,
   /* Bits 3 to 6: flags of the fg-presenter branch's driver, which this one
    * doesn't implement (they're ignored, as by any driver without them) */
   /* color has the UI composited in and ui holds that same UI, premultiplied
    * (color = scene * (1 - ui.a) + ui.rgb): the driver takes the UI back out
    * of color first and interpolates the HUD-less result with ui separate.
    * Set it with KK_MFX_INTERPOLATE_UI_SEPARATE, which drivers without this
    * flag (or a failed pass) go by. */
   KK_MFX_INTERPOLATE_UI_UNCOMPOSITE = 1u << 3,
   /* ui marks where the UI is: the generated frame takes color (the real
    * frame) under it and a few pixels around it, so the HUD can't ghost.
    * After interpolation, so it goes with or without UI_UNCOMPOSITE. */
   KK_MFX_INTERPOLATE_UI_MASK = 1u << 4,
   /* ui marks where the UI is: motion there and within 16 UI pixels is
    * dropped, so what the UI left in color isn't moved out from under it */
   KK_MFX_INTERPOLATE_UI_STILL = 1u << 5,
   /* color (and prev_color) are linear while ui and the output are sRGB
    * encoded (a UNORM HUD-less target next to an sRGB swapchain): the driver
    * encodes color before interpolating */
   KK_MFX_INTERPOLATE_COLOR_LINEAR = 1u << 6,
   /* With UI_SEPARATE: color (and the outputs) hold PQ-encoded HDR10 while
    * ui is premultiplied sRGB-encoded UI meant to be shown at
    * KK_MFX_INTERPOLATE_UI_NITS(flags) nits (an HDR game's HUD-less color and
    * UI layer, DOOM: The Dark Ages with HDR on). The driver brings the UI to
    * PQ before MetalFX puts it over the generated frame, and output_real, if
    * set, gets color with that UI over it (the game's own composite, which
    * DLSS-G would take from the backbuffer) instead of a copy of color.
    * Drivers without it interpolate the HUD-less color with the UI as it is
    * and copy color to output_real (no UI on the real frames). */
   KK_MFX_INTERPOLATE_UI_PQ = 1u << 7,
};
/* The UI's brightness for KK_MFX_INTERPOLATE_UI_PQ, in nits, in bits 16..27
 * of flags (0: 203, the reference white of BT.2408) */
#define KK_MFX_INTERPOLATE_UI_NITS_SHIFT 16
#define KK_MFX_INTERPOLATE_UI_NITS_MASK (0xfffu << KK_MFX_INTERPOLATE_UI_NITS_SHIFT)
#define KK_MFX_INTERPOLATE_UI_NITS(flags)                                      \
   (((flags) & KK_MFX_INTERPOLATE_UI_NITS_MASK) >> KK_MFX_INTERPOLATE_UI_NITS_SHIFT)

struct kk_mfx_interpolate_params {
   uint32_t magic;   /* KK_MFX_INTERPOLATE_MAGIC */
   uint32_t version; /* KK_MFX_INTERPOLATE_VERSION */

   /* Image view handles. prev_color may be 0: the driver keeps a copy of
    * each frame's color for the next one. ui may be 0. output_real, if not 0,
    * receives a copy of color (DLSS-G's real-frame output). */
   uint64_t color;
   uint64_t prev_color;
   uint64_t depth;
   uint64_t motion;
   uint64_t ui;
   uint64_t output;
   uint64_t output_real;

   /* Color and output size; color is read at color_x/y, output written at
    * output_x/y */
   uint32_t width, height;
   uint32_t color_x, color_y;
   uint32_t output_x, output_y;
   /* Depth and motion size (the render size) */
   uint32_t input_width, input_height;

   /* Multiplies the motion texture into pixels of the depth/motion size;
    * vectors point from the current to the previous position */
   float mv_scale_x, mv_scale_y;
   /* Projection jitter, in render pixels */
   float jitter_x, jitter_y;
   /* Seconds between the previous frame and this one (0: unknown) */
   float delta_time;
   float near_plane, far_plane;
   /* Vertical field of view in radians, view width / height */
   float fov;
   float aspect_ratio;

   uint32_t flags; /* enum kk_mfx_interpolate_flags */
};

#endif /* KK_MFX_CHANNEL_H */
