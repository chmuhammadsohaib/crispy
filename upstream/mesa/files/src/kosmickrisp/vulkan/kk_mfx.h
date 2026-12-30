/*
 * SPDX-License-Identifier: MIT
 */

#ifndef KK_MFX_H
#define KK_MFX_H 1

#include "kk_private.h"

#include "util/list.h"
#include "util/simple_mtx.h"

#include "kosmickrisp/bridge/mtl_types.h"

struct kk_cmd_buffer;
struct kk_device;
struct kk_image;
struct kk_image_view;
struct kk_mfx_upscale_params;
struct kk_mfx_interpolate_params;
struct kk_mfx_reactive_params;
struct kk_mfx_interpolator;

#define KK_MFX_MAX_REFUSED_FORMATS 8
#define KK_MFX_MAX_UNWRITTEN_MASKS 8
/* clear, splat, classify, tiles, fix, dilate */
#define KK_MFX_FG_PASSES 6

enum kk_mfx_sanitize_mode {
   KK_MFX_SANITIZE_OFF,
   /* NaN and Inf as 0 */
   KK_MFX_SANITIZE_ZERO,
   /* Inf clamped, NaN pixels from their neighbours (the default) */
   KK_MFX_SANITIZE_NEIGHBOURS,
};

/* MetalFX temporal scalers, one per (formats, sizes, flags), kept for the
 * device's lifetime. See kk_mfx.c. */
struct kk_mfx_state {
   simple_mtx_t mutex;
   /* Most recently used first, at most KK_MFX_MAX_SCALERS (kk_mfx.c) */
   struct list_head scalers;
   uint32_t scaler_count;
   /* Evicted scalers waiting until no recorded work can still use them */
   struct list_head retired;
   uint64_t upscale_count;
   uint32_t created_count;
   /* Sharpening pipelines per strength step and output offset */
   struct list_head sharpeners;
   /* Binds the sharpening pass's two textures */
   mtl_argument_table *texture_table;
   /* Reactive mask generation: built on first use (false: it failed) */
   bool reactive_tried;
   mtl_compute_pipeline_state *reactive_pipeline;
   mtl_argument_table *reactive_table;
   /* Upscale input sanitizing (KK_MFX_SANITIZE): built on first use */
   enum kk_mfx_sanitize_mode sanitize_mode;
   /* KK_MFX_DIRECT_OUTPUT=1: MetalFX writes an upscale that isn't sharpened
    * straight into the app's image when that image can take it */
   bool direct_output;
   bool direct_output_reported;
   /* KK_MFX_CTL=<file>: a measuring aid, the two settings above and
    * KK_MERGE_PASSES re-read from that file ("sanitize=0|1 direct=0|1
    * merge=0|1") every 64 upscales */
   const char *ctl_path;
   bool sanitize_tried;
   mtl_compute_pipeline_state *sanitize_pipeline;
   mtl_argument_table *sanitize_table;
   /* Reactive mask formats MetalFX refused; such masks are left out */
   uint32_t reactive_refused[KK_MFX_MAX_REFUSED_FORMATS];
   uint32_t reactive_refused_count;
   /* The usage MetalFX needs on a reactive mask, once a scaler with one exists
    * (0: not known yet) */
   uint32_t reactive_usage;
   /* Images whose last reactive mask generation failed, so they hold stale
    * data: left out of upscales until a generation writes them. Oldest first;
    * images leave the list when generated into or destroyed. */
   const struct kk_image *reactive_unwritten[KK_MFX_MAX_UNWRITTEN_MASKS];
   uint32_t reactive_unwritten_count;
   /* The last upscale's scaler and output texture, to reset history when a
    * render size change switches scalers */
   struct kk_mfx_scaler *last_scaler;
   mtl_texture *last_output;
   /* Frame generation fix-ups (kk_mfx_fg_*): pipelines per depth texture
    * kind (0: a depth format, 1: a color format), built on first use */
   bool fg_tried[2];
   /* Which disocclusion fix-up kinds were logged (1: into the output image,
    * 2: into a copy) */
   unsigned fg_logged;
   mtl_compute_pipeline_state *fg_pipelines[2][KK_MFX_FG_PASSES];
   mtl_argument_table *fg_table;
   /* KK_MFX_INTERPOLATE_UI_PQ: the UI-to-PQ and real frame pass, built on
    * first use */
   bool ui_pq_tried;
   mtl_compute_pipeline_state *ui_pq_pipeline;
   mtl_argument_table *ui_pq_table;
   /* Frame generation: one interpolator, recreated when its inputs change */
   struct kk_mfx_interpolator *interpolator;
   /* Interpolators replaced while recorded work may still use them */
   struct list_head retired_interpolators;
   /* Live channel modules (VkCuModuleNVX); everything above goes with the last */
   uint32_t modules;
   /* When a command buffer with an interpolation was last submitted
    * (os_time_get_nano, 0: never): KK_FG_PRESENTER=auto engages the presenter
    * while frames are being generated. Atomic. */
   uint64_t last_interpolate_ns;
};

void kk_mfx_init(struct kk_device *dev);
void kk_mfx_finish(struct kk_device *dev);
void kk_mfx_module_created(struct kk_device *dev);
void kk_mfx_module_destroyed(struct kk_device *dev);

/* An image is going away: it leaves the reactive mask bookkeeping */
void kk_mfx_image_destroyed(struct kk_device *dev,
                            const struct kk_image *image);

/* Resolves a VK_NVX_image_view_handle 64-bit handle, NULL if it isn't one of
 * this device's image views */
struct kk_image_view *kk_mfx_view_from_handle(struct kk_device *dev,
                                              uint64_t handle);

/* Records a MetalFX upscale (the kk_mfx_channel.h launch) */
void kk_mfx_cmd_upscale(struct kk_cmd_buffer *cmd,
                        const struct kk_mfx_upscale_params *params);

/* Records a reactive mask generation (the kk_mfx_channel.h launch) */
void kk_mfx_cmd_reactive(struct kk_cmd_buffer *cmd,
                         const struct kk_mfx_reactive_params *params);

/* Records a MetalFX frame interpolation (the kk_mfx_channel.h launch) */
void kk_mfx_cmd_interpolate(struct kk_cmd_buffer *cmd,
                            const struct kk_mfx_interpolate_params *params);

/* KK_MFX_CTL: re-reads the control file now and then (kk_queue_submit) */
void kk_mfx_ctl_poll(struct kk_device *dev);

#endif /* KK_MFX_H */
