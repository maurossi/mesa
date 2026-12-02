/* Copyright 2026 Valve Corporation
 * SPDX-License-Identifier: MIT
 */

/* This file contains compute pipeline compilation and compute dispatch logic for the shared
 * utility ac_nir_meta_cs_blit (ac_cs_blit_description and ac_cs_blit_dispatches), which is
 * a procedurally-generated compute shader performing image clears, copies, blits, and MSAA
 * resolves optimized for AMD GPUs.
 *
 * This and ac_nir_meta_cs_blit contain heuristics that reject this path if a draw-based path
 * is known to be faster. This should also not be used for clears when fast clears are possible.
 * HW and implementation limitations can also cause this path to be rejected.
 *
 * This handles:
 * - render-pass and dynamic-rendering attachment clears
 * - vkCmdClearAttachments
 * - vkCmdClearColorImage
 * - vkCmdClearDepthStencilImage
 * - vkCmdCopyImage2
 * - vkCmdBlitImage2
 * - render-pass and dynamic-rendering attachment resolves
 * - vkCmdResolveImage2
 * - GFX12 HiZ image clears
 *
 * TODO - general:
 * - vkCmdCopyBufferToImage2 / vkCmdCopyMemoryToImageKHR
 * - vkCmdCopyImageToBuffer2 / vkCmdCopyImageToMemoryKHR
 * - many internal meta paths also use images and would benefit from a faster compute version (MSRTSS
 *   upsampling, FMASK clears, FMASK expansion, indirect copy memory->image, gfx-only decompression passes)
 * - compare clear perf with comp-to-single, see if comp-to-single could be made faster by doing full cache
 *   line/sector overwrites
 * - use radv_describe_layout_transition?
 *
 * TODO - ac_nir_meta_cs_blit:
 * - investigate removing force_f2f16_rtz and disabling/removing dst_is_rgb5
 * - point-sampled copies with 1-channel formats (other formats should be reinterpreted to 1 channel when possible,
 *   though DCC might not compress well):
 *   - samples == 1 && lane_tile >= 2x2: use image_gather4_lz to load 2x2 pixels by a single VMEM
 *   - samples == 1 && lane_tile >= 4x1: use image_gather4h to load 4x1 pixels by a single VMEM (need ACO support)
 *   - samples >= 4 && gfx_level >= GFX10_3: use image_msaa_load to load 4 samples by a single VMEM
 * - NPOT images - whole subresource dst: if the physical tiles on the image boundary are only partially covered
 *   due to NPOT dimensions, write the whole tiles (ideally those would be 256B large) including the padding
 *   outside the image if aligning image dimensions to tiles doesn't mess up the mipmap tree layout. Writing whole
 *   256B blocks is more efficient on GFX10+, while GFX6-9 need only whole 64B blocks.
 *
 * TODO - decompression:
 * - DCC/Z/S/FMASK decompression via compute may already be faster than fixed-func decompression even with
 *   the current decompression shaders. We should measure their perf and always use them if they are faster.
 * - dst decompression would ideally only be done for partially overwritten tiles, and src decompression would
 *   ideally only be done for read tiles.
 * - If multiple regions reference the same levels/layers, decompression and metadata fixups can execute more
 *   than once for the same level/layer - skip redundant decompression.
 * - Execute decompression and fixups for all regions in parallel when possible.
 * - Copies don't have to decompress if the src or dst format is DCC-incompatible. The views could use
 *   only compatible formats and the shader could do format conversion or data reinterpretation with ALU
 *   (both must be bit-exact).
 * - see whether some limitations in radv_image_decompress_htile_on_image_stores could be relaxed
 *
 * Vulkan Notes:
 * - Overlapping dst regions have defined ordering: vkCmdClearAttachments
 *   - Overlaps including HTILE/DCC/CMASK overlaps between regions must be detected and synchronized.
 * - Overlapping dst regions have no defined ordering: vkCmdBlitImage2, vkCmdResolveImage2
 * - Out-of-bounds end points are not permitted for both src and dst.
 *
 * Below are implementation notes.
 *
 * MSAA color
 * ==========
 *
 * TC-incompatible CMASK with compressed and unexpanded FMASK (GFX6-10.3):
 * - Supported with limitations:
 *   - Only whole slices are copied.
 *   - The cs_blit shader copies only physical samples referenced by src FMASK (src FMASK is always
 *     decompressed).
 *   - Raw CMASK and FMASK data is copied from src to dst, which has a lot of limitations.
 *   - Clears are supported by writing only sample 0 and clearing CMASK to mean FMASK=0. Only whole
 *     slices are cleared. Ideally, don't use this and use the fast clear instead.
 * - TODO for full support (copies only):
 *   - dst: FMASK_DECOMPRESS is needed when the raw copy path isn't possible, then use the FMASK-optimized
 *     MSAA copy with FMASK image stores.
 *   - Optionally do FMASK_DECOMPRESS only on the tiles intersecting the dst region when it's more
 *     efficient (consider the FCE predicate). If the whole subresource is overwritten, don't decompress
 *     FMASK and only clear CMASK to uncompressed. The FCE predicate can be cleared only if all layers
 *     are overwritten.
 *
 * TC-compatible CMASK with unexpanded FMASK (GFX8-10.3):
 * - Supported with limitations:
 *   - Only whole slices are copied. FMASK image stores are used.
 *   - Raw CMASK data is copied from src to dst, which has a lot of limitations.
 * - TODO for full support:
 *   - dst: The FMASK-cleared-to-0 state in CMASK needs to be eliminated for the tiles that are only
 *     partially overwritten, and the corresponding CMASK nibble should be set to uncompressed for all
 *     tiles that intersect the dst region. Then just use FMASK image stores.
 *     - PAL indicates that FMASK image stores may eliminate the cleared state (gfx9Device.cpp:4999).
 *       This is unconfirmed and might not even be implemented in HW. Try image_atomic_add(0) with
 *       an FMASK descriptor (FMASK format, not integer) on GFX10.x and see what happens.
 *
 * Unexpanded FMASK (when CMASK is in a favorable state, GFX6-10.3):
 * - all CMASK limitations apply
 *
 * Expanded FMASK (GFX6-10.3):
 * - fully supported by ignoring FMASK and CMASK
 *
 * GFX11+ MSAA color clears/copies have full support, though fast clears are preferred for clears
 * when possible.
 *
 * Note that draw-based MSAA color copies as a fallback can be much slower than compute (as can be
 * seen on GFX10.3) since they are not FMASK-optimized and each FS invocation only writes 1 sample.
 * Full compute path support is desirable if faster MSAA color copies are important on GFX6-10.3.
 *
 * Depth/stencil
 * =============
 *
 * HTILE:
 * - Clears - suboptimal support with limitations:
 *   - Rejected on gfx queues since draw-based clears support Z compression and update the Z range in HTILE
 *     optimally.
 *   - On other queues when HW limitations don't prevent decompression, the image is decompressed (if needed)
 *     and then cleared without Z compression.
 *   - TODO: Compute clears to 1 Z plane are possible as an alternative to draw-based clears. (it would work
 *     like comp-to-single)
 * - Copies - supported with limitations:
 *   - src doesn't need decompression because it's always either TC-compatible or decompressed in advance
 *     by layout transitions.
 *   - MSAA Z/S copies are only supported on GFX11+ (GFX6-10.3 HW can't do MSAA Z/S image stores).
 *   - TC-incompatible HTILE (GFX6-11.7):
 *     - Fully supported. dst is decompressed for partially-covered regions, and the Z range is expanded to
 *       [0, 1] for the whole subresource.
 *   - TC-compatible HTILE (GFX8-11.7):
 *     - Only whole subresource copies are allowed on gfx queues because the Z range expansion would cause
 *       TC-compatible clear values to be inverted because the dst Z range for the whole subresource is
 *       expanded to [0, 1]. (if this was fixed, dst would be decompressed for partial regions only if image
 *       stores don't decompress HTILE, and the dst Z range would only be expanded for covered tiles).
 *
 * HiZ (GFX12):
 * - Z clears are supported only for whole subresources. The HiZ image is cleared to [round_down_to_unorm16(x),
 *   round_up_to_unorm16(x)] where x is the depth clear value.
 * - Z copies are fully supported. The dst HiZ range is expanded to [0, 1] for the whole subresource.
 *   - TODO: The HiZ range could be resummarized by the cs_blit shader to keep it tight.
 *
 * Non-physical DCC (GFX8-11.7)
 * ============================
 *
 * - If image stores can't handle DCC (always on GFX8-9, though GFX10-11.7 also have constraints but
 *   those should be easy to meet), the dst subresource is decompressed if the dst region is partial.
 *   If the dst region is full, only dst DCC is cleared.
 * - If the src view format is incompatible with the original image format (GFX8-10.3), src is always
 *   decompressed. Same for dst except that decompression is skipped and only DCC is cleared if the dst
 *   region is full.
 */

#include "ac_nir_meta.h"
#include "radv_formats.h"
#include "radv_meta.h"
#include "radv_sampler.h"
#include "radv_sdma.h"
#include "vk_shader_module.h"

#define ZS_ASPECT_BITS (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)

static const char *
aspect_to_str(VkImageAspectFlagBits aspect)
{
   if (aspect == ZS_ASPECT_BITS)
      return "DEPTH_BIT | STENCIL_BIT";

   return vk_ImageAspectFlagBits_to_str(aspect) + 16; /* Ignore VK_IMAGE_ASPECT_. */
}

static void
print_info(const struct radv_device *device, const struct radv_meta_cs_blit_info *info)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const struct radv_instance *instance = radv_physical_device_instance(pdev);

   if (!RADV_DEBUG(instance, BLIT))
      return;

   FILE *f = stdout;

   fprintf(f, "radv_meta_cs_blit:\n");
   fprintf(
      f,
      "  dst_image = {obj = 0x%" PRIxPTR ", type = %u, extent = %ux%ux%u, layers = %u, mips = %u, samples = %u}, %s}\n",
      (uintptr_t)info->dst_image, info->dst_image->vk.image_type, info->dst_image->vk.extent.width,
      info->dst_image->vk.extent.height, info->dst_image->vk.extent.depth, info->dst_image->vk.array_layers,
      info->dst_image->vk.mip_levels, info->dst_image->vk.samples, vk_Format_to_str(info->dst_image->vk.format) + 10);
   fprintf(f, "  dst_layout = %s\n", vk_ImageLayout_to_str(info->dst_layout) + 16);
   fprintf(f, "  dst_stencil_layout = %s\n", vk_ImageLayout_to_str(info->dst_stencil_layout) + 16);

   if (info->src_image) {
      fprintf(f,
              "  src_image = {obj = 0x%" PRIxPTR
              ", type = %u, extent = %ux%ux%u, layers = %u, mips = %u, samples = %u}, %s}\n",
              (uintptr_t)info->src_image, info->src_image->vk.image_type, info->src_image->vk.extent.width,
              info->src_image->vk.extent.height, info->src_image->vk.extent.depth, info->src_image->vk.array_layers,
              info->src_image->vk.mip_levels, info->src_image->vk.samples,
              vk_Format_to_str(info->src_image->vk.format) + 10);
      fprintf(f, "  src_layout = %s\n", vk_ImageLayout_to_str(info->src_layout) + 16);
      fprintf(f, "  src_stencil_layout = %s\n", vk_ImageLayout_to_str(info->src_stencil_layout) + 16);
   }

   if (info->resolve_mode)
      fprintf(f, "  resolve_mode = %s\n", vk_ResolveModeFlagBits_to_str(info->resolve_mode));
   if (info->stencil_resolve_mode)
      fprintf(f, "  stencil_resolve_mode = %s\n", vk_ResolveModeFlagBits_to_str(info->stencil_resolve_mode));

   if (info->linear_filter)
      fprintf(f, "  linear_filter = %u\n", info->linear_filter);
   if (info->check_dcc_format_compatibility)
      fprintf(f, "  check_dcc_format_compatibility = %u\n", info->check_dcc_format_compatibility);

   for (unsigned r = 0; r < info->num_regions; r++) {
      const struct radv_meta_cs_blit_region *region = &info->regions[r];

      fprintf(f, "      region[%u]:\n", r);
      fprintf(f, "      dst_aspect = %s (plane = %u)\n", aspect_to_str(region->dst_aspect),
              radv_plane_from_aspect(region->dst_aspect));
      fprintf(f, "      dst_format = %s\n", vk_Format_to_str(region->dst_format) + 10);
      fprintf(f, "      dst_level = %u\n", region->dst_level);

      if (info->src_image) {
         fprintf(f, "      src_aspect = %s (plane = %u)\n", aspect_to_str(region->src_aspect),
                 radv_plane_from_aspect(region->src_aspect));
         fprintf(f, "      src_format = %s\n", vk_Format_to_str(region->src_format) + 10);
         fprintf(f, "      src_level = %u\n", region->src_level);
      }

      fprintf(f, "      dst_offset = (%i, %i, %i)\n", region->dst_offset.x, region->dst_offset.y, region->dst_offset.z);
      fprintf(f, "      dst_extent = (%i, %i, %i)\n", region->dst_extent.x, region->dst_extent.y, region->dst_extent.z);

      if (info->src_image) {
         fprintf(f, "      src_offset = (%i, %i, %i)\n", region->src_offset.x, region->src_offset.y,
                 region->src_offset.z);
         fprintf(f, "      src_extent = (%i, %i, %i)\n", region->src_extent.x, region->src_extent.y,
                 region->src_extent.z);
      }
   }

   if (!info->src_image) {
      fprintf(f, "  clear_value.color.float32 = (%f, %f, %f, %f)\n", info->clear_value->color.float32[0],
              info->clear_value->color.float32[1], info->clear_value->color.float32[2],
              info->clear_value->color.float32[3]);
      fprintf(f, "  clear_value.color.raw = (0x%08x, 0x%08x, 0x%08x, 0x%08x)\n", info->clear_value->color.uint32[0],
              info->clear_value->color.uint32[1], info->clear_value->color.uint32[2],
              info->clear_value->color.uint32[3]);
   }
}

static void
print_view_info(const struct radv_device *device, const char *name, const struct radv_meta_cs_blit_info *info,
                const struct radv_meta_cs_blit_region *region, const struct radv_image_view *iview,
                bool is_storage_image)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const struct radv_instance *instance = radv_physical_device_instance(pdev);

   if (!RADV_DEBUG(instance, BLIT))
      return;

   FILE *f = stdout;
   const unsigned r = region - info->regions;

   fprintf(f, "  region[%u].%s_view = {plane_id = %u, format = %s, levels = %u..%u, layers = %u..%u}\n", r, name,
           iview->plane_id, vk_Format_to_str(iview->vk.format) + 10, iview->vk.base_mip_level,
           iview->vk.base_mip_level + iview->vk.level_count - 1, iview->vk.base_array_layer,
           iview->vk.base_array_layer + iview->vk.layer_count - 1);

   fprintf(f, "    descriptor = {");
   for (unsigned i = 0; i < 8; i++) {
      const uint32_t *desc =
         is_storage_image ? iview->storage_descriptor.plane_descriptors[0] : iview->descriptor.plane_descriptors[0];

      fprintf(f, "%s0x%08x", i ? ", " : "", desc[i]);
   }
   fprintf(f, "}\n");

   const struct radv_image *image = iview->image;
   const struct radeon_surf *surf = &image->planes[iview->plane_id].surface;
   ac_surface_print_info(f, &pdev->info, surf);

   if (pdev->info.gfx_level <= GFX8) {
      const struct legacy_surf_level *level =
         iview->vk.aspects & VK_IMAGE_ASPECT_STENCIL_BIT ? surf->u.legacy.zs.stencil_level : surf->u.legacy.level;

      fprintf(f, "    level pitch = {");
      for (unsigned l = 0; l < image->vk.mip_levels; l++)
         fprintf(f, "%s%u", l ? ", " : "", level[l].nblk_x);
      fprintf(f, "}\n");
   }
}

static bool
region_flips(const struct radv_meta_cs_blit_region *region)
{
   return region->src_extent.x < 0 || region->src_extent.y < 0 || region->src_extent.z < 0;
}

static bool
region_is_scaled(const struct radv_meta_cs_blit_region *region)
{
   return region->dst_extent.x != abs(region->src_extent.x) || region->dst_extent.y != abs(region->src_extent.y) ||
          region->dst_extent.z != abs(region->src_extent.z);
}

static bool
is_region_partial_subresource(const struct radv_image *image, unsigned level, const VkOffset3D *offset,
                              const VkOffset3D *extent)
{
   const bool is_3d = image->vk.image_type == VK_IMAGE_TYPE_3D;
   const VkOffset3D mip_extent = {
      u_minify(image->vk.extent.width, level),
      u_minify(image->vk.extent.height, level),
      is_3d ? u_minify(image->vk.extent.depth, level) : 1,
   };

   return offset->x || offset->y || (is_3d && offset->z) || extent->x != mip_extent.x || extent->y != mip_extent.y ||
          (is_3d && extent->z != mip_extent.z);
}

static bool
dst_fmask_is_noop(const struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);

   return radv_layout_fmask_compression(device, info->dst_image, info->dst_layout,
                                        radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf)) ==
          RADV_FMASK_COMPRESSION_NONE;
}

static bool
can_clear_cmask(const struct radv_image *image, const VkOffset3D *offset, const VkOffset3D *extent)
{
   if (!radv_image_has_cmask(image))
      return false;

   const unsigned cmask_slices_per_group = image->planes[0].surface.cmask_slices_per_group;

   /* Some images have a CMASK layout where CMASK is divided into groups of slices where CMASK elements from
    * different slices within the group are interleaved. We can only clear/copy whole groups of such slices.
    */
   if (offset->z % cmask_slices_per_group ||
       (offset->z + extent->z != image->vk.array_layers && (offset->z + extent->z) % cmask_slices_per_group))
      return false;

   /* The region must be a whole subresource copy. */
   if (is_region_partial_subresource(image, 0, offset, extent))
      return false;

   return true;
}

static bool
dst_use_fmask_stores(const struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);

   /* Only copies use FMASK stores. */
   if (!info->src_image)
      return false;

   /* Only SRC layouts can have decompressed FMASK. */
   assert(radv_layout_fmask_compression(device, info->dst_image, info->dst_layout,
                                        radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf)) !=
          RADV_FMASK_COMPRESSION_PARTIAL);

   /* If FMASK is uncompressed and expanded, FMASK is identity and no stores should execute.
    * The shader can write FMASK directly only if it's TC-compatible (which means it can be only cleared or
    * decompressed) or it's decompressed (which it never is for DST layouts).
    */
   return !dst_fmask_is_noop(cmd_buffer, info) && radv_image_is_tc_compat_cmask(info->dst_image);
}

static bool
can_use_fmask_copy(const struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);

   /* Source/destination images must have FMASK. */
   if (!radv_image_has_fmask(info->src_image) || !radv_image_has_fmask(info->dst_image))
      return false;

   /* Source/destination images must have identical TC-compat mode. */
   if (radv_image_is_tc_compat_cmask(info->src_image) != radv_image_is_tc_compat_cmask(info->dst_image))
      return false;

   /* Source/destination images must have identical sizes. */
   if (info->src_image->vk.extent.width != info->dst_image->vk.extent.width ||
       info->src_image->vk.extent.height != info->dst_image->vk.extent.height)
      return false;

   /* Source/destination images must have identical swizzle. FMASK also affects CMASK addressing
    * except TC-incompatible CMASK on GFX6-8.
    */
   if ((pdev->info.gfx_level >= GFX9 ||
        (pdev->info.gfx_level == GFX8 && radv_image_is_tc_compat_cmask(info->dst_image)) ||
        !dst_use_fmask_stores(cmd_buffer, info)) &&
       info->src_image->planes[0].surface.fmask_tile_swizzle != info->dst_image->planes[0].surface.fmask_tile_swizzle)
      return false;

   if (pdev->info.gfx_level >= GFX9) {
      if (info->src_image->planes[0].surface.u.gfx9.color.fmask_swizzle_mode !=
          info->dst_image->planes[0].surface.u.gfx9.color.fmask_swizzle_mode)
         return false;
   } else {
      /* Even though TC-incompatible CMASK addressing is independent of FMASK tiling on GFX6-8,
       * we always copy FMASK using buffer copies in that case.
       */
      if (info->src_image->planes[0].surface.u.legacy.color.fmask.tiling_index !=
          info->dst_image->planes[0].surface.u.legacy.color.fmask.tiling_index)
         return false;
   }

   /* Check compatibility of CMASK layouts. */
   if (info->dst_image->planes[0].surface.cmask_slices_per_group !=
       info->src_image->planes[0].surface.cmask_slices_per_group)
      return false;

   for (unsigned r = 0; r < info->num_regions; r++) {
      const struct radv_meta_cs_blit_region *region = &info->regions[r];

      if (region_flips(region) || region_is_scaled(region))
         return false;

      /* The CMASK clear limitations are a subset of the CMASK copy limitations. */
      if (!can_clear_cmask(info->src_image, &region->src_offset, &region->src_extent) ||
          !can_clear_cmask(info->dst_image, &region->dst_offset, &region->dst_extent))
         return false;

      /* The tile order is different between layers (CMASK and FMASK element addresses are affected by
       * Z coordinate bits), so we can only copy CMASK between images if the layer index doesn't change.
       */
      if (region->src_offset.z != region->dst_offset.z)
         return false;
   }

   return true;
}

static bool
can_copy_msaa_color(const struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   assert(info->src_image && info->src_image->vk.samples > 1 &&
          info->src_image->vk.samples == info->dst_image->vk.samples);

   /* If FMASK is uncompressed and expanded or missing, we don't need to use FMASK image stores. */
   if (dst_fmask_is_noop(cmd_buffer, info))
      return true;

   return can_use_fmask_copy(cmd_buffer, info);
}

/* Return whether the shader should copy only the samples referenced by FMASK.
 * The shader or the metadata fixup must copy FMASK.
 */
static bool
copy_physical_samples(const struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   return info->src_image && radv_image_has_fmask(info->dst_image) && !dst_fmask_is_noop(cmd_buffer, info);
}

/* When FMASK is present, we clear only sample 0 of the image and then clear CMASK to indicate
 * that FMASK is 0, which effectively clears all samples to the same value.
 */
static bool
msaa_color_clear_sample0_only(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);

   /* Color clears only. */
   if (info->src_image)
      return false;

   const enum radv_fmask_compression fmask_comp = radv_layout_fmask_compression(
      device, info->dst_image, info->dst_layout, radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf));
   /* Assume that FMASK compression is never partial. If it was, we would have to clear FMASK
    * instead of CMASK.
    */
   assert(fmask_comp != RADV_FMASK_COMPRESSION_PARTIAL);

   /* Only FULL and PARTIAL compression can use FMASK. This only handles FULL. */
   if (fmask_comp != RADV_FMASK_COMPRESSION_FULL)
      return false;

   assert(radv_image_has_cmask(info->dst_image)); /* FMASK should always have CMASK. */

   /* See if CMASK can be cleared. */
   for (unsigned r = 0; r < info->num_regions; r++) {
      if (!can_clear_cmask(info->dst_image, &info->regions[r].dst_offset, &info->regions[r].dst_extent))
         return false;
   }

   return true;
}

struct radv_cs_blit_layout_key {
   enum radv_meta_object_key_type type;
   bool format_is_96bit;
   bool is_clear;
   bool dst_store_fmask;
   bool src_is_sampled_image;
   bool src_is_combined_image_sampler;
   unsigned num_user_data;
};

static bool
use_linear_filter(const struct radv_meta_cs_blit_info *info, const struct radv_meta_cs_blit_region *region)
{
   return info->linear_filter && region_is_scaled(region);
}

static VkResult
get_cs_blit_pipeline_layout(struct radv_device *device, const ac_cs_blit_dispatches *dispatches,
                            VkPipelineLayout *layout_out, bool use_linear_filter)
{
   struct radv_cs_blit_layout_key key;

   for (unsigned i = 1; i < dispatches->num_dispatches; i++) {
      assert(dispatches->dispatches[0].shader_key.format_is_96bit ==
             dispatches->dispatches[i].shader_key.format_is_96bit);
      assert(dispatches->dispatches[0].shader_key.is_clear == dispatches->dispatches[i].shader_key.is_clear);
      assert(dispatches->dispatches[0].shader_key.dst_store_fmask ==
             dispatches->dispatches[i].shader_key.dst_store_fmask);
      assert(dispatches->dispatches[0].shader_key.src_is_sampler ==
             dispatches->dispatches[i].shader_key.src_is_sampler);
      assert(dispatches->dispatches[0].num_user_data_terms == dispatches->dispatches[i].num_user_data_terms);
   }

   memset(&key, 0, sizeof(key));
   key.type = RADV_META_OBJECT_KEY_COMMON_CS_BLIT;
   key.format_is_96bit = dispatches->dispatches[0].shader_key.format_is_96bit;
   key.is_clear = dispatches->dispatches[0].shader_key.is_clear;
   key.dst_store_fmask = dispatches->dispatches[0].shader_key.dst_store_fmask;
   key.src_is_sampled_image = dispatches->dispatches[0].shader_key.src_is_sampler;
   key.src_is_combined_image_sampler = key.src_is_sampled_image && use_linear_filter;
   key.num_user_data = dispatches->dispatches[0].num_user_data_terms;

   VkDescriptorSetLayoutBinding bindings[3];
   const unsigned num_bindings = 1 + !key.is_clear + key.dst_store_fmask;

   if (key.format_is_96bit) {
      for (unsigned i = 0; i < num_bindings; i++) {
         bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
         };
      }
   } else {
      for (unsigned i = 0; i < num_bindings; i++) {
         const bool is_sampler = i == 0 && !key.is_clear && key.src_is_sampled_image;
         const bool is_combined_image_sampler = is_sampler && key.src_is_combined_image_sampler;

         bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = is_combined_image_sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                              : is_sampler              ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                        : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
         };
      }
   }

   const VkDescriptorSetLayoutCreateInfo desc_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT,
      .bindingCount = num_bindings,
      .pBindings = bindings,
   };

   const VkPushConstantRange pc_range = {
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      .size = key.num_user_data * 4,
   };

   return vk_meta_get_pipeline_layout(&device->vk, &device->meta_state.device, &desc_info, &pc_range, &key, sizeof(key),
                                      layout_out);
}

struct radv_cs_blit_pipeline_key {
   enum radv_meta_object_key_type type;
   ac_cs_blit_key shader_key;
};

static VkResult
get_cs_blit_pipeline(struct radv_device *device, const ac_cs_blit_key *shader_key, const ac_cs_blit_options *options,
                     VkPipelineLayout layout, VkPipeline *pipeline_out)
{
   struct radv_cs_blit_pipeline_key key;
   VkResult result;

   memset(&key, 0, sizeof(key));
   key.type = RADV_META_OBJECT_KEY_COMMON_CS_BLIT;
   key.shader_key = *shader_key;

   VkPipeline pipeline_from_cache = vk_meta_lookup_pipeline(&device->meta_state.device, &key, sizeof(key));
   if (pipeline_from_cache != VK_NULL_HANDLE) {
      *pipeline_out = pipeline_from_cache;
      return VK_SUCCESS;
   }

   nir_shader *cs = ac_create_blit_cs(options, shader_key);

   const VkPipelineShaderStageCreateInfo stage_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      .module = vk_shader_module_handle_from_nir(cs),
      .pName = "main",
      .pSpecializationInfo = NULL,
   };

   const VkComputePipelineCreateInfo pipeline_info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = stage_info,
      .flags = 0,
      .layout = layout,
   };

   result = vk_meta_create_compute_pipeline(&device->vk, &device->meta_state.device, &pipeline_info, &key, sizeof(key),
                                            pipeline_out);
#if 0
   if (result == VK_SUCCESS)
      account_variant_mem_usage(device, *pipeline_out);
#endif

   ralloc_free(cs);
   return result;
}

#define RADV_IMAGE_ASPECT_GFX12_HIZ 0x40000000

static void
create_iview(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image, VkFormat format, unsigned level,
             VkImageAspectFlagBits aspect_mask, VkImageLayout layout, VkImageUsageFlags2KHR usage, bool is_src,
             bool disable_compression, bool fmask_as_storage_image, bool nbc_workaround, unsigned base_layer,
             bool gfx103_mall_non_temporal, struct radv_image_view *iview)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const unsigned queue_mask = radv_image_queue_family_mask(image, cmd_buffer->qf);
   const bool dcc_compressed =
      pdev->info.gfx_level >= GFX12 || radv_layout_dcc_compressed(device, image, level, layout, queue_mask);
   bool enable_compression = false;

   if (is_src && usage == VK_IMAGE_USAGE_2_STORAGE_BIT_KHR) {
      if (vk_format_is_depth_or_stencil(image->vk.format)) {
         enable_compression |= radv_image_is_tc_compat_htile(image);
      } else {
         enable_compression |= !disable_compression && dcc_compressed;
      }
   }

   if (!vk_format_is_depth_or_stencil(image->vk.format))
      disable_compression |= !dcc_compressed;

   const VkImageViewUsage2CreateInfoKHR iview_usage_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_2_CREATE_INFO_KHR,
      .usage = usage,
   };

   if (aspect_mask == RADV_IMAGE_ASPECT_GFX12_HIZ) {
      radv_hiz_image_view_init(
         iview, device,
         &(VkImageViewCreateInfo){
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
            .image = radv_image_to_handle(image),
            .viewType = radv_meta_get_view_type(image, false),
            .format = image->vk.format,
            .subresourceRange =
               {
                  .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
                  .baseMipLevel = level,
                  .levelCount = 1,
                  .baseArrayLayer = 0,
                  .layerCount = image->vk.image_type == VK_IMAGE_TYPE_3D ? 1 : VK_REMAINING_ARRAY_LAYERS,
               },
         });
      return;
   }

   radv_image_view_init(
      iview, device,
      &(VkImageViewCreateInfo){
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .pNext = &iview_usage_info,
         .flags = VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA,
         .image = radv_image_to_handle(image),
         .viewType = radv_meta_get_view_type(image, false),
         .format = is_src ? format : vk_format_no_srgb(format),
         .subresourceRange =
            {
               .aspectMask = aspect_mask,
               .baseMipLevel = level,
               .levelCount = 1,
               .baseArrayLayer = nbc_workaround ? base_layer : 0,
               .layerCount = nbc_workaround                             ? 1
                             : image->vk.image_type == VK_IMAGE_TYPE_3D ? 1
                                                                        : VK_REMAINING_ARRAY_LAYERS,
            },
      },
      &(struct radv_image_view_extra_create_info){
         .disable_compression = disable_compression,
         .enable_compression = enable_compression,
         .fmask_as_storage_image = fmask_as_storage_image,
         .gfx6_bc_1d_workaround = !is_src && pdev->info.gfx_level == GFX6 && image->vk.image_type == VK_IMAGE_TYPE_1D &&
                                  vk_format_is_block_compressed(image->vk.format),
         .gfx103_mall_non_temporal = gfx103_mall_non_temporal,
      });
}

struct radv_cs_blit_region_flags {
   bool disable_src_dcc;
   bool disable_dst_dcc;
};

static void
meta_fixup_dst_metadata(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info,
                        const struct radv_meta_cs_blit_region *region, bool before)
{
   /* Execute common decompression and metadata fixups for all regions. */
   const bool dst_is_3d = info->dst_image->vk.image_type == VK_IMAGE_TYPE_3D;
   const VkImageSubresourceLayers dst_subresource = {
      .aspectMask = region->dst_aspect,
      .mipLevel = region->dst_level,
      .baseArrayLayer = dst_is_3d ? 0 : region->dst_offset.z,
      .layerCount = dst_is_3d ? 1 : region->dst_extent.z,
   };
   const VkOffset3D dst_offset = {
      region->dst_offset.x,
      region->dst_offset.y,
      dst_is_3d ? region->dst_offset.z : 0,
   };
   const VkExtent3D dst_extent = {
      region->dst_extent.x,
      region->dst_extent.y,
      dst_is_3d ? region->dst_extent.z : 1,
   };

   radv_meta_fixup_dst_metadata(
      cmd_buffer, info->dst_image, info->dst_layout, info->dst_stencil_layout, &dst_subresource, &dst_offset,
      &dst_extent, info->check_dcc_format_compatibility ? region->dst_format : info->dst_image->vk.format, before);
}

static bool
dst_zs_needs_render_decompression(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);

   /* Only TC-incompatible Z/S may need draw-based decompression. TC-compatible HTILE and DCC can always decompress
    * via compute.
    */
   if (!radv_image_has_htile(info->dst_image) || radv_image_is_tc_compat_htile(info->dst_image))
      return false;

   /* Since this function affects whether compute or draws should be used, we must always return the same answer
    * for each piece of memory if the caller requires it.
    */
   if (info->dst_needs_metadata_consistent_codepath &&
       radv_layout_is_htile_compressed(device, info->dst_image, 0, info->dst_layout,
                                       radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf)))
      return true;

   for (unsigned r = 0; r < info->num_regions; r++) {
      const struct radv_meta_cs_blit_region *region = &info->regions[r];

      /* Full regions don't need decompression since the subresource is fully overwritten and HTILE is just
       * cleared to uncompressed if needed.
       */
      if (!is_region_partial_subresource(info->dst_image, region->dst_level, &region->dst_offset, &region->dst_extent))
         continue;

      if ((region->dst_aspect & VK_IMAGE_ASPECT_DEPTH_BIT &&
           radv_layout_is_htile_compressed(device, info->dst_image, region->dst_level, info->dst_layout,
                                           radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf))) ||
          (region->dst_aspect & VK_IMAGE_ASPECT_STENCIL_BIT &&
           radv_layout_is_htile_compressed(device, info->dst_image, region->dst_level, info->dst_stencil_layout,
                                           radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf))))
         return true;
   }

   return false;
}

static VkFormat
get_format_for_aspect(struct radv_image *image, VkFormat format, VkImageAspectFlagBits aspect)
{
   /* This is needed for color<->Z/S copies. */
   if (vk_format_is_depth_or_stencil(image->vk.format)) {
      if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT)
         return vk_format_depth_only(image->vk.format);

      if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT)
         return vk_format_stencil_only(image->vk.format);

      UNREACHABLE("invalid aspect");
   }

   if (format == VK_FORMAT_R64_UINT || format == VK_FORMAT_R64_SINT || format == VK_FORMAT_R64_SFLOAT)
      return VK_FORMAT_R32G32_UINT;

   return format;
}

static void
get_formats_aspects_surfaces(const struct radv_meta_cs_blit_info *info, const struct radv_meta_cs_blit_region *region,
                             VkImageAspectFlags dst_aspect, VkImageAspectFlags *out_src_aspect,
                             VkFormat *out_dst_format, VkFormat *out_src_format, ac_cs_blit_description *blit)
{
   /* Handle resolving. */
   if (info->src_image && blit->src.num_samples > 1 && blit->dst.num_samples == 1) {
      VkResolveModeFlagBits resolve_mode =
         dst_aspect == VK_IMAGE_ASPECT_STENCIL_BIT ? info->stencil_resolve_mode : info->resolve_mode;

      blit->sample0_only = false;
      blit->resolve_min_mode = false;
      blit->resolve_max_mode = false;

      switch (resolve_mode) {
      case VK_RESOLVE_MODE_SAMPLE_ZERO_BIT:
         blit->sample0_only = true;
         break;
      case VK_RESOLVE_MODE_AVERAGE_BIT:
         break;
      case VK_RESOLVE_MODE_MIN_BIT:
         blit->resolve_min_mode = true;
         break;
      case VK_RESOLVE_MODE_MAX_BIT:
         blit->resolve_max_mode = true;
         break;
      case VK_RESOLVE_MODE_NONE:
         UNREACHABLE("VK_RESOLVE_MODE_NONE should have been eliminated out by the caller");
      default:
         UNREACHABLE("invalid resolve mode");
      }
   }

   if (info->src_image)
      blit->src_is_sampler = blit->src_has_non_identity_fmask || use_linear_filter(info, region);

   /* Determine formats and src aspect. */
   const VkFormat dst_format = get_format_for_aspect(info->dst_image, region->dst_format, dst_aspect);
   VkFormat src_format = VK_FORMAT_UNDEFINED;
   VkImageAspectFlagBits src_aspect = 0;

   blit->dst.surf = &info->dst_image->planes[radv_plane_from_aspect(dst_aspect)].surface;
   blit->dst.format = radv_format_to_pipe_format(dst_format);
   blit->linear_filter = use_linear_filter(info, region);

   if (out_dst_format)
      *out_dst_format = dst_format;

   if (info->src_image) {
      src_aspect = region->src_aspect;

      /* Z/S-to-Z/S operations select the source aspect corresponding to the destination aspect being processed.
       * Color<->Z/S copies retain the explicitly specified source aspect.
       */
      if (vk_format_is_depth_or_stencil(info->src_image->vk.format) && dst_aspect & ZS_ASPECT_BITS)
         src_aspect = dst_aspect;

      src_format = get_format_for_aspect(info->src_image, region->src_format, src_aspect);

      blit->src.surf = &info->src_image->planes[radv_plane_from_aspect(src_aspect)].surface;
      blit->src.format = radv_format_to_pipe_format(src_format);
   } else {
      blit->src.surf = NULL;
      blit->src.format = PIPE_FORMAT_NONE;
   }

   if (out_src_aspect)
      *out_src_aspect = src_aspect;
   if (out_src_format)
      *out_src_format = src_format;
}

static void
execute_cs_blit(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info,
                const ac_cs_blit_options *options, ac_cs_blit_description *blit,
                const struct radv_meta_cs_blit_region *region, const struct radv_cs_blit_region_flags *flags,
                VkFormat src_format, VkFormat dst_format, VkImageAspectFlagBits src_aspect,
                VkImageAspectFlagBits dst_aspect, bool src_nbc_workaround, bool dst_nbc_workaround)
{
   struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   VkPipelineLayout layout;
   VkPipeline pipeline;
   VkResult result;

   ac_cs_blit_dispatches dispatches;

   blit->dst.level = region->dst_level;
   blit->dst.box.x = region->dst_offset.x;
   blit->dst.box.y = region->dst_offset.y;
   blit->dst.box.z = dst_nbc_workaround ? 0 : region->dst_offset.z;
   blit->dst.box.width = region->dst_extent.x;
   blit->dst.box.height = region->dst_extent.y;
   blit->dst.box.depth = region->dst_extent.z;

   blit->src.level = region->src_level;
   blit->src.box.x = region->src_offset.x;
   blit->src.box.y = region->src_offset.y;
   blit->src.box.z = src_nbc_workaround ? 0 : region->src_offset.z;
   blit->src.box.width = region->src_extent.x;
   blit->src.box.height = region->src_extent.y;
   blit->src.box.depth = region->src_extent.z;

   /* 96-bit elements are in dword units. */
   if (blit->format_is_96bit) {
      blit->dst.box.x *= 3;
      blit->dst.box.width *= 3;

      blit->src.box.x *= 3;
      blit->src.box.width *= 3;
   }

   ac_prepare_compute_blit(options, blit, &dispatches);

   result = get_cs_blit_pipeline_layout(device, &dispatches, &layout, use_linear_filter(info, region));
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd_buffer->vk, result);
      return;
   }

   /* Prepare image view descriptors. */
   enum { MAX_BINDINGS = 3 };
   const bool format_is_96bit = dispatches.dispatches[0].shader_key.format_is_96bit;
   const int src_binding = info->src_image ? 0 : -1;
   const int dst_binding = info->src_image ? 1 : 0;
   const int dst_fmask_binding = dispatches.dispatches[0].shader_key.dst_store_fmask ? dst_binding + 1 : -1;
   const int num_desc = MAX2(dst_binding, dst_fmask_binding) + 1;
   struct radv_image *images[MAX_BINDINGS] = {0};
   struct radv_image_view iviews[MAX_BINDINGS];
   struct radv_sampler sampler;
   VkDescriptorAddressInfoEXT desc_buf_info[MAX_BINDINGS];
   VkDescriptorImageInfo desc_img_info[MAX_BINDINGS];
   VkDescriptorGetInfoEXT desc_info[MAX_BINDINGS];

   images[dst_binding] = info->dst_image;
   if (src_binding >= 0)
      images[src_binding] = info->src_image;
   if (dst_fmask_binding >= 0)
      images[dst_fmask_binding] = info->dst_image;

   if (format_is_96bit) {
      for (unsigned i = 0; i < num_desc; i++) {
         assert(images[i]->plane_count == 1);

         desc_buf_info[i] = (VkDescriptorAddressInfoEXT){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
            .address = images[i]->bindings[0].addr,
            .range = 4, /* unused by the shader */
         };

         desc_info[i] = (VkDescriptorGetInfoEXT){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
            .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .data.pStorageBuffer = &desc_buf_info[i],
         };

         radv_cs_add_buffer(device->ws, cmd_buffer->cs->b, images[i]->bindings[0].bo);
      }
   } else {
      for (int i = 0; i < num_desc; i++) {
         const bool is_src = i == src_binding;
         const bool is_sampler = is_src && dispatches.dispatches[0].shader_key.src_is_sampler;
         const bool is_combined_image_sampler = is_src && use_linear_filter(info, region);

         assert(!is_combined_image_sampler || is_sampler);

         if (is_src) {
            create_iview(cmd_buffer, info->src_image, src_format, region->src_level, src_aspect,
                         src_aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? info->src_stencil_layout : info->src_layout,
                         is_sampler ? VK_IMAGE_USAGE_2_SAMPLED_BIT_KHR : VK_IMAGE_USAGE_2_STORAGE_BIT_KHR, is_src,
                         flags->disable_src_dcc, false, src_nbc_workaround, region->src_offset.z, false, &iviews[i]);

            if (is_combined_image_sampler) {
               radv_sampler_init(device, &sampler,
                                 &(VkSamplerCreateInfo){
                                    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                    .magFilter = info->linear_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                    .minFilter = info->linear_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                    .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                    .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                    .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                    .unnormalizedCoordinates = true,
                                 });
            }
         } else {
            create_iview(cmd_buffer, info->dst_image, dst_format, region->dst_level, dst_aspect,
                         dst_aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? info->dst_stencil_layout : info->dst_layout,
                         VK_IMAGE_USAGE_2_STORAGE_BIT_KHR, is_src, flags->disable_dst_dcc, i == dst_fmask_binding,
                         dst_nbc_workaround, region->dst_offset.z, dispatches.dispatches[0].shader_key.dst_non_temporal,
                         &iviews[i]);
         }

         print_view_info(device, is_src ? "src" : "dst", info, region, &iviews[i], !is_sampler);

         desc_img_info[i] = (VkDescriptorImageInfo){
            .sampler = is_combined_image_sampler ? radv_sampler_to_handle(&sampler) : VK_NULL_HANDLE,
            .imageView = radv_image_view_to_handle(&iviews[i]),
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         };

         desc_info[i] = (VkDescriptorGetInfoEXT){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
            .type = is_combined_image_sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                    : is_sampler              ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .data.pStorageImage = &desc_img_info[i],
         };
      }
   }

   radv_meta_bind_descriptors(cmd_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, layout, num_desc, desc_info);

   for (unsigned i = 0; i < dispatches.num_dispatches; i++) {
      ac_cs_blit_dispatch *dispatch = &dispatches.dispatches[i];

      /* If 2 consecutive dispatches use the same shader, reuse the pipeline. */
      if (i == 0 || memcmp(&dispatches.dispatches[i - 1].shader_key, &dispatch->shader_key, sizeof(ac_cs_blit_key))) {
         result = get_cs_blit_pipeline(device, &dispatch->shader_key, options, layout, &pipeline);
         if (result != VK_SUCCESS) {
            vk_command_buffer_set_error(&cmd_buffer->vk, result);
            return;
         }

         radv_meta_bind_compute_pipeline(cmd_buffer, pipeline);
      }

      radv_meta_push_constants(cmd_buffer, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, dispatch->num_user_data_terms * 4,
                               dispatch->user_data);

      struct radv_dispatch_info disp = {
         .unaligned = 1,
      };

      for (unsigned j = 0; j < 3; j++) {
         disp.blocks[j] = dispatch->num_invocations[j];
         disp.variable_block_size[j] = dispatch->wg_size[j];
      }

      radv_compute_dispatch(cmd_buffer, &disp);
   }

   if (!format_is_96bit) {
      for (unsigned i = 0; i < num_desc; i++)
         radv_image_view_finish(&iviews[i]);
   }

   if (use_linear_filter(info, region))
      radv_sampler_finish(device, &sampler);
}

static bool
dst_has_gfx12_hiz_image(const struct radv_physical_device *pdev, const struct radv_meta_cs_blit_info *info,
                        const struct radv_meta_cs_blit_region *region)
{
   return pdev->info.gfx_level == GFX12 && region->dst_aspect & VK_IMAGE_ASPECT_DEPTH_BIT &&
          radv_image_has_hiz(info->dst_image);
}

static ac_cs_blit_options
get_ac_options(const struct radv_cmd_buffer *cmd_buffer)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const struct radv_instance *instance = radv_physical_device_instance(pdev);

   return (ac_cs_blit_options){
      .nir_options = NULL,
      .info = &pdev->info,
      .use_aco = !pdev->use_llvm,
      .print_key = RADV_DEBUG(instance, DUMP_META_SHADERS),
      .is_compute_queue = cmd_buffer->qf != RADV_QUEUE_GENERAL,
   };
}

/* If "explicit_clear_value" is NULL, the Z clear value is float and comes from info->clear_value. */
void
radv_meta_cs_clear_gfx12_hiz(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info,
                             const struct radv_meta_cs_blit_region *region, const uint32_t *explicit_clear_value)
{
   /* Only attachment clears can set partial regions and those always fall back to draws. */
   assert(!is_region_partial_subresource(info->dst_image, region->dst_level, &region->dst_offset, &region->dst_extent));

   const struct radeon_surf *surf = &info->dst_image->planes[0].surface;
   const unsigned base_width = surf->u.gfx9.zs.hiz.width_in_tiles;
   const unsigned base_height = surf->u.gfx9.zs.hiz.height_in_tiles;
   const ac_cs_blit_options options = get_ac_options(cmd_buffer);
   uint32_t clear_value;

   if (explicit_clear_value) {
      clear_value = *explicit_clear_value;
   } else {
      const uint32_t value = lroundf(CLAMP(info->clear_value->depthStencil.depth * 0xffff, 0, 0xffff));
      clear_value = value | (value << 16);
   }

   const struct radeon_surf hiz_surf = {
      /* Only fill the minimum required by ac_nir_meta_cs_blit. */
      .bpe = 4,
      .is_linear = surf->u.gfx9.zs.hiz.swizzle_mode == 0,
      .block256B_extent = surf->u.gfx9.zs.hiz.block256B_extent,
   };
   ac_cs_blit_description blit = {
      .dst =
         {
            .surf = &hiz_surf,
            .dim = info->dst_image->vk.image_type + 1,
            .is_array = info->dst_image->vk.array_layers > 1,
            .width0 = base_width,
            .height0 = base_height,
            .depth0 = info->dst_image->vk.extent.depth,
            .num_samples = info->dst_image->vk.samples,
            .format = PIPE_FORMAT_R32_UINT,
         },
      .clear_color.ui[0] = clear_value,
   };
   const struct radv_meta_cs_blit_region hiz_region = {
      /* Only fill the minimum required by execute_cs_blit. */
      .dst_level = region->dst_level,
      .dst_offset =
         {
            0,
            0,
            region->dst_offset.z,
         },
      .dst_extent =
         {
            u_minify(base_width, region->dst_level),
            u_minify(base_height, region->dst_level),
            region->dst_extent.z,
         },
   };
   const struct radv_cs_blit_region_flags flags = {0};

   execute_cs_blit(cmd_buffer, info, &options, &blit, &hiz_region, &flags, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, 0,
                   RADV_IMAGE_ASPECT_GFX12_HIZ, false, false);
}

static void
transition_images_before(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info,
                         const struct radv_meta_cs_blit_region *region, struct radv_cs_blit_region_flags *flags)
{
   /* All srcs are always TC-compatible or decompressed during layout transitions (with the exception of
    * incompatible DCC formats for src), so most of this function is for dst.
    */
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);

   meta_fixup_dst_metadata(cmd_buffer, info, region, true);

   flags->disable_src_dcc = false;
   flags->disable_dst_dcc = false;

   bool src_sign_reinterpret = false;
   bool dst_sign_reinterpret = false;

   /* DCC decompression of dst due to incompatible formats is already done by radv_meta_fixup_dst_metadata. */
   if (info->check_dcc_format_compatibility &&
       radv_layout_dcc_compressed(device, info->dst_image, region->dst_level, info->dst_layout,
                                  radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf)) &&
       (!radv_dcc_formats_compatible(pdev->info.gfx_level, radv_get_aspect_format(info->dst_image, region->dst_aspect),
                                     region->dst_format, &dst_sign_reinterpret) ||
        dst_sign_reinterpret))
      flags->disable_dst_dcc = true;

   /* Decompress DCC of src if formats are incompatible.
    * Note: We don't do src and dst decompression in parallel because src and dst may alias.
    */
   if (info->src_image && info->check_dcc_format_compatibility &&
       radv_layout_dcc_compressed(device, info->src_image, region->src_level, info->src_layout,
                                  radv_image_queue_family_mask(info->src_image, cmd_buffer->qf)) &&
       (!radv_dcc_formats_compatible(pdev->info.gfx_level, radv_get_aspect_format(info->src_image, region->src_aspect),
                                     region->src_format, &src_sign_reinterpret) ||
        src_sign_reinterpret)) {
      const bool src_is_3d = info->src_image->vk.image_type == VK_IMAGE_TYPE_3D;

      VkImageSubresourceRange src_range = {
         .aspectMask = region->src_aspect,
         .baseMipLevel = region->src_level,
         .levelCount = 1,
         .baseArrayLayer = src_is_3d ? 0 : region->src_offset.z,
         .layerCount = src_is_3d ? 1 : region->src_extent.z,
      };

      /* Negative Z extents can always occur. */
      if (!src_is_3d && region->src_extent.z < 0) {
         src_range.baseArrayLayer = region->src_offset.z + region->src_extent.z;
         src_range.layerCount = -region->src_extent.z;
      }

      if (cmd_buffer->qf == RADV_QUEUE_TRANSFER) {
         radv_transfer_decompress_dcc(cmd_buffer, info->src_image, &src_range);
      } else {
         radv_decompress_dcc(cmd_buffer, info->src_image, &src_range);
      }

      flags->disable_src_dcc = true;
   }
}

static void
finalize_and_fixup_metadata(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info,
                            const struct radv_meta_cs_blit_region *region)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);

   /* Clear CMASK after MSAA color clears if needed. */
   if (!info->src_image && !dst_fmask_is_noop(cmd_buffer, info)) {
      VkImageSubresourceRange range = {
         .aspectMask = region->dst_aspect,
         .baseMipLevel = 0,
         .levelCount = 1,
         .baseArrayLayer = region->dst_offset.z,
         .layerCount = region->dst_extent.z,
      };

      enum ac_barrier_flags cmask_flush_bits =
         radv_clear_cmask(cmd_buffer, info->dst_image, &range, CMASK_MSAA_FMASK_CLEAR_0_COLOR_EXPANDED);

      if (info->extra_post_flush_flags)
         *info->extra_post_flush_flags |= cmask_flush_bits;
   }

   meta_fixup_dst_metadata(cmd_buffer, info, region, false);

   if (info->src_image && radv_image_has_fmask(info->dst_image) && !dst_fmask_is_noop(cmd_buffer, info)) {
      /* If FMASK stores are not used, we must copy both CMASK and FMASK after the shader.
       *
       * Note: src CMASK can never be CMASK_MSAA_FMASK_CLEAR_0_COLOR_CLEAR_REG because SRC layouts
       * always have their CMASK fast clear eliminated.
       */
      const bool copy_fmask = !dst_use_fmask_stores(cmd_buffer, info);
      VkAddressCopyFlagsKHR src_copy_flags = 0, dst_copy_flags = 0;

      /* dst_fmask_is_noop excludes NONE, and PARTIAL is only possible with SRC layouts. */
      assert(radv_layout_fmask_compression(device, info->dst_image, info->dst_layout,
                                           radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf)) ==
             RADV_FMASK_COMPRESSION_FULL);

      if (info->src_image->bindings[0].bo)
         src_copy_flags |= radv_get_copy_flags_from_bo(info->src_image->bindings[0].bo);
      if (info->dst_image->bindings[0].bo)
         dst_copy_flags |= radv_get_copy_flags_from_bo(info->dst_image->bindings[0].bo);

      if (copy_fmask) {
         /* Copy FMASK. */
         assert(info->src_image->planes[0].surface.fmask_slice_size ==
                info->dst_image->planes[0].surface.fmask_slice_size);

         uint64_t size = info->src_image->planes[0].surface.fmask_slice_size * region->dst_extent.z;
         uint64_t src_va = info->src_image->bindings[0].addr + info->src_image->planes[0].surface.fmask_offset +
                           info->src_image->planes[0].surface.fmask_slice_size * region->src_offset.z;
         uint64_t dst_va = info->dst_image->bindings[0].addr + info->dst_image->planes[0].surface.fmask_offset +
                           info->dst_image->planes[0].surface.fmask_slice_size * region->dst_offset.z;

         radv_copy_memory(cmd_buffer, src_va, dst_va, size, src_copy_flags, dst_copy_flags);
      }

      /* Copy CMASK. */
      if (pdev->info.gfx_level <= GFX8) {
         /* This also applies to CMASK because CMASK addressing is derived from FMASK. */
         assert(info->src_image->planes[0].surface.u.legacy.color.fmask.pitch_in_pixels ==
                info->dst_image->planes[0].surface.u.legacy.color.fmask.pitch_in_pixels);
         assert(info->src_image->planes[0].surface.fmask_slice_size ==
                info->dst_image->planes[0].surface.fmask_slice_size);
      }

      assert(info->src_image->planes[0].surface.cmask_slice_size ==
             info->dst_image->planes[0].surface.cmask_slice_size);
      assert(info->src_image->planes[0].surface.cmask_slices_per_group ==
             info->dst_image->planes[0].surface.cmask_slices_per_group);

      uint64_t src_cmask_offset, src_cmask_size, dst_cmask_offset, dst_cmask_size;
      radv_image_get_cmask_clear_copy_buffer_range(info->src_image, region->src_offset.z, region->dst_extent.z,
                                                   &src_cmask_offset, &src_cmask_size);
      radv_image_get_cmask_clear_copy_buffer_range(info->dst_image, region->dst_offset.z, region->dst_extent.z,
                                                   &dst_cmask_offset, &dst_cmask_size);

      /* If one size is padded (which can be overestimated), while the other isn't, use the smaller size. */
      uint64_t size = MIN2(src_cmask_size, dst_cmask_size);
      uint64_t src_va = info->src_image->bindings[0].addr + src_cmask_offset;
      uint64_t dst_va = info->dst_image->bindings[0].addr + dst_cmask_offset;

      radv_copy_memory(cmd_buffer, src_va, dst_va, size, src_copy_flags, dst_copy_flags);
   }
}

static bool
get_reduced_dst_needs_metadata_consistent_codepath(struct radv_cmd_buffer *cmd_buffer,
                                                   const struct radv_meta_cs_blit_info *info)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const struct radv_image *dst_image = info->dst_image;
   const unsigned dst_queue_mask = radv_image_queue_family_mask(dst_image, cmd_buffer->qf);

   assert(!info->is_attachment_clear || !info->dst_needs_metadata_consistent_codepath);

   /* GFX12 doesn't have non-coherent compression metadata between shaders and CB/DB. */
   if (pdev->info.gfx_level >= GFX12)
      return false;

   return info->dst_needs_metadata_consistent_codepath &&
          (radv_image_has_htile(dst_image) /*TODO: can we use the layout*/ ||
           radv_layout_dcc_compressed(device, dst_image, 0, info->dst_layout, dst_queue_mask) ||
           (radv_image_has_cmask(dst_image) &&
            radv_layout_fmask_compression(device, dst_image, info->dst_layout, dst_queue_mask) !=
               RADV_FMASK_COMPRESSION_NONE));
}

struct blit_perf_info {
   uint64_t conservative_mem_footprint;
   uint64_t real_mem_footprint;
   uint64_t last_level_cache_size;
   unsigned dst_bpe_mask;
   unsigned max_layers;
   unsigned num_regions;
   bool dst_has_linear_or_3d_tiling;
};

static void
get_blit_perf_info(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info,
                   ac_cs_blit_description *blit, bool dst_needs_metadata_consistent_codepath,
                   struct blit_perf_info *out)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const struct radv_image *dst_image = info->dst_image;
   const bool is_clear = !info->src_image;

   memset(out, 0, sizeof(*out));

   /* Gather blit_perf_info. */
   for (unsigned r = 0; r < info->num_regions; r++) {
      const struct radv_meta_cs_blit_region *region = &info->regions[r];

      /* This is only needed to get radeon_surf. */
      get_formats_aspects_surfaces(info, region, BITFIELD_BIT(ffs(region->dst_aspect) - 1), NULL, NULL, NULL, blit);

      const unsigned dst_bpe_main = region->dst_aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT ? blit->dst.surf->bpe : 0;
      const unsigned dst_bpe_stencil = region->dst_aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : 0;
      const unsigned src_bpe_sum = is_clear
                                      ? 0
                                      : (region->src_aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT ? blit->src.surf->bpe : 0) +
                                           (region->src_aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : 0);

      out->real_mem_footprint += (uint64_t)region->dst_extent.x * region->dst_extent.y * region->dst_extent.z *
                                 (dst_bpe_main + dst_bpe_stencil) * dst_image->vk.samples;

      if (!is_clear) {
         out->real_mem_footprint += (uint64_t)abs(region->src_extent.x) * abs(region->src_extent.y) *
                                    abs(region->src_extent.z) * src_bpe_sum * info->src_image->vk.samples;
      }

      out->dst_bpe_mask |= dst_bpe_main | dst_bpe_stencil;
      out->max_layers = MAX2(out->max_layers, region->dst_extent.z);
      out->dst_has_linear_or_3d_tiling |= blit->dst.surf->is_linear || blit->dst.surf->block256B_extent.depth > 1;
   }

   out->conservative_mem_footprint = out->real_mem_footprint;
   out->num_regions = info->num_regions;

   if (dst_needs_metadata_consistent_codepath) {
      /* Codepath selection must be the same for all commands touching the same subresource.
       *
       * This only considers plane 0 because we can't make different decisions for different planes because
       * callers process either all regions (aspects) with compute or all regions with draws.
       */
      const unsigned main_bpe =
         dst_image->vk.aspects & ~VK_IMAGE_ASPECT_STENCIL_BIT ? dst_image->planes[0].surface.bpe : 0;
      const unsigned stencil_bpe = dst_image->vk.aspects & VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : 0;

      out->conservative_mem_footprint = 0;

      /* Conservatively count only level 0, expecting only level 0 to be cleared/copied/resolved.
       * We can't use radeon_surf::surf_size because that can have large padding for tiling.
       */
      const uint64_t num_samples =
         (uint64_t)dst_image->vk.extent.width * dst_image->vk.extent.height *
         (dst_image->vk.image_type == VK_IMAGE_TYPE_3D ? dst_image->vk.extent.depth : dst_image->vk.array_layers) *
         dst_image->vk.samples;

      /* We can't add the source image because it can be different for each command, so double the size
       * as if the source image was the same size as the destination. This only impacts transfer ops.
       */
      out->conservative_mem_footprint += num_samples * (main_bpe + stencil_bpe) * 2;

      out->dst_bpe_mask |= main_bpe | stencil_bpe;
      out->max_layers = MAX2(dst_image->vk.array_layers, dst_image->vk.extent.depth);
      out->num_regions = 1;
      out->dst_has_linear_or_3d_tiling |=
         dst_image->planes[0].surface.is_linear || dst_image->planes[0].surface.block256B_extent.depth > 1;
   }

   out->last_level_cache_size =
      pdev->info.l3_cache_size_mb ? (uint64_t)pdev->info.l3_cache_size_mb << 20 : pdev->info.l2_cache_size;

   assert(out->last_level_cache_size);
}

static bool
is_compute_faster(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info,
                  const struct blit_perf_info *perf_info, bool dst_needs_metadata_consistent_codepath)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const struct radv_image *dst_image = info->dst_image;
   const unsigned dst_queue_mask = radv_image_queue_family_mask(dst_image, cmd_buffer->qf);
   /* We can't select different codepaths for clears, copies, and resolves if the caller always expects the same
    * codepath. Assume everything is a copy in that case, which seems to work best.
    */
   const bool is_clear = !dst_needs_metadata_consistent_codepath && !info->src_image;
   const bool is_resolve = !dst_needs_metadata_consistent_codepath && !is_clear && info->src_image->vk.samples > 1 &&
                           dst_image->vk.samples == 1;
   const uint64_t mem_footprint = perf_info->conservative_mem_footprint;
   const uint64_t cache_size = perf_info->last_level_cache_size;
   const unsigned dst_bpe_mask = perf_info->dst_bpe_mask;

   /* HTILE has many cases where it can be faster with compute, but it can also be slower if some region-specific
    * factors are ignored. Compute is faster in more cases than not, so let's use it.
    */
   if (dst_needs_metadata_consistent_codepath) {
      assert(info->dst_layout == info->dst_stencil_layout);

      if (radv_layout_is_htile_compressed(device, dst_image, 0, info->dst_layout, dst_queue_mask))
         return true;
   }

   /* Linear and 3D-tiled destinations are always faster with compute. */
   if (perf_info->dst_has_linear_or_3d_tiling)
      return true;

   if (perf_info->num_regions * (is_resolve ? 1 : perf_info->max_layers) >= 16 && mem_footprint < cache_size / 4)
      return true;

   /* Z/S decompression is slow for dst, but it only hurts resolves. */
   if (is_resolve && dst_zs_needs_render_decompression(cmd_buffer, info))
      return false;

   /* The following heuristics are based on a spreadsheet generated by gpu-ratemeter scripts.
    *
    * How the get the XLSX file:
    * - Open "umr --gui" and set the profile_peak power profile in the Power tab.
    * - Run gpu-ratemeter/radv_run_imgbw_codepaths.py --output-dir $dir -- \
    *          -llc-size=$(max(last level cache size, 1M)) -exec-size=$(if slow chip, set 64-128M, else remove)
    * - Run gpu-ratemeter/radv_merge_imgbw_csv.py $dir file.xlsx
    * - Open the file e.g. in Google Sheets. (it doesn't display correctly in LibreOffice)
    *
    * Interpreting the results is very nuanced. There are several runtime variables that affect performance that
    * we can't predict in the driver:
    * - cache state (i.e. do we get cache hits or cache misses)
    * - compression level (MSAA, DCC, Z/S)
    * - whether clears are followed by draws (attachment clear performance is always measured with draws after clears)
    *
    * Different cache state, compression levels, and presence of draws can produce completely different results and
    * it may look like it's impossible to select the codepath optimally because both draws and compute can be faster
    * in different combinations of those runtime variables.
    */
   if (pdev->info.gfx_level >= GFX12) {
      /* Verified: Navi48
       * Most clears and resolves and all copies use compute.
       */
      if (is_resolve) {
         if (mem_footprint > cache_size &&
             ((dst_bpe_mask == 2 && info->src_image->vk.samples == 8) ||
              (dst_bpe_mask == 4 && info->src_image->vk.samples >= 4) || dst_bpe_mask & (8 | 16)))
            return false;
      } else if (is_clear && perf_info->max_layers <= 8) {
         /* Small draw-based clears are faster, but only if there are normal draws after them.
          * This only applies to attachment clears, not image clears.
          */
         if (info->is_attachment_clear) {
            if ((dst_bpe_mask & 1 && mem_footprint < 512 * 1024) || (dst_bpe_mask & 2 && mem_footprint < 1024 * 1024) ||
                (dst_bpe_mask & 4 && mem_footprint < 8 * 1024 * 1024) ||
                (dst_bpe_mask & 8 &&
                 (mem_footprint < 8 * 1024 * 1024 || (mem_footprint < cache_size && dst_image->vk.samples == 8))) ||
                (dst_bpe_mask & 16 &&
                 (mem_footprint < 8 * 1024 * 1024 || (mem_footprint < cache_size && dst_image->vk.samples >= 4))))
               return false;
         } else {
            if (mem_footprint > cache_size && (dst_bpe_mask == 4 || (dst_bpe_mask == 8 && dst_image->vk.samples >= 2) ||
                                               (dst_bpe_mask == 16 && dst_image->vk.samples >= 4)))
               return false;
         }
      }
   } else if (pdev->info.gfx_level >= GFX11) {
      /* Verified: Navi33
       * Most clears use draws, while almost all resolves and copies use compute.
       */
      if (is_clear) {
         if (info->is_attachment_clear) {
            if (!(dst_bpe_mask == 1 && dst_image->vk.samples == 1))
               return false;
         } else {
            if (mem_footprint > 256 * 1024 && !(dst_bpe_mask & 1 && dst_image->vk.samples <= 2) &&
                !(dst_bpe_mask & (2 | 16) && dst_image->vk.samples == 1))
               return false;
         }
      }
   } else if (pdev->info.gfx_level >= GFX10) {
      /* Verified: Navi23, Raphael */
      /* TODO: MSAA copies aren't measured because can_use_fmask_copy almost never succeeds. */
      if (is_clear) {
         if (info->is_attachment_clear)
            return false;

         if (!(dst_bpe_mask == 1) && !(dst_bpe_mask == 2 && mem_footprint < 256 * 1024) &&
             !(dst_bpe_mask & (4 | 8 | 16) && mem_footprint < 2 * 1024 * 1024))
            return false;
      }
   } else {
      /* TODO: add heuristics for GFX6-9 */
      return false;
   }

   return true;
}

static bool
use_dst_non_temporal(const struct radv_physical_device *pdev, const struct radv_meta_cs_blit_info *info,
                     const struct blit_perf_info *perf_info)
{
   const bool is_resolve = info->src_image && info->src_image->vk.samples > 1 && info->dst_image->vk.samples == 1;
   const bool is_copy = info->src_image && !is_resolve;

   /* Determine whether the destination should use non-temporal access. */
   if (pdev->info.gfx_level >= GFX10) {
      /* dst_non_temporal=true can be 2x faster if dst is uncached. We can't predict that, so this is only
       * a heuristic.
       *
       * Verified: Navi23, Raphael, Navi33, Navi48
       */
      if (is_resolve)
         return perf_info->real_mem_footprint >= perf_info->last_level_cache_size / 4;

      if (is_copy)
         return perf_info->real_mem_footprint >= perf_info->last_level_cache_size / 2;
   } else {
      /* TODO: add dst_non_temporal heuristics */
   }

   return false;
}

/* False is returned if a rendering-based operation should be used instead. */
bool
radv_meta_cs_blit_execute(struct radv_cmd_buffer *cmd_buffer, const struct radv_meta_cs_blit_info *info)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const bool fail_if_slow = cmd_buffer->qf == RADV_QUEUE_GENERAL &&
                             pdev->drirc.performance.image_meta_path != RADV_IMAGE_META_PATH_COMPUTE &&
                             pdev->drirc.performance.image_meta_path != RADV_IMAGE_META_PATH_FAST_CLEAR_ELSE_COMPUTE &&
                             radv_image_is_renderable(info->dst_image);
   const bool dst_needs_metadata_consistent_codepath =
      get_reduced_dst_needs_metadata_consistent_codepath(cmd_buffer, info);

   /* Use the fragment shader path if requested. */
   if ((pdev->drirc.performance.image_meta_path == RADV_IMAGE_META_PATH_FRAGMENT ||
        pdev->drirc.performance.image_meta_path == RADV_IMAGE_META_PATH_FAST_CLEAR_ELSE_FRAGMENT) &&
       cmd_buffer->qf == RADV_QUEUE_GENERAL && radv_image_is_renderable(info->dst_image))
      return false;

   /* Z/S: Clears should use draw-based fast or slow clears on GFX6-11.7 to get Z/S compression and
    * update Z range metadata. Copies via the shader Z export don't compress, so those can use compute.
    *
    * Unfortunately, transfer ops can't take the optimal path for Z/S clears because of
    * dst_needs_metadata_consistent_codepath.
    *
    * GFX12 is the only exception because its image stores can both compress Z and we write the HiZ image
    * directly through a separate storage image.
    */
   if (fail_if_slow && pdev->info.gfx_level <= GFX11_7 && !dst_needs_metadata_consistent_codepath && !info->src_image &&
       vk_format_is_depth_or_stencil(info->dst_image->vk.format))
      return false;

   /* MSAA Z/S: Image stores are not supported by the HW on GFX6-10.3. (according to PAL)
    * Note that Vulkan doesn't allow MSAA Z/S images on compute queues, so we must be on a gfx queue.
    */
   if (pdev->info.gfx_level <= GFX10_3 && info->dst_image->vk.samples > 1 &&
       vk_format_is_depth_or_stencil(info->dst_image->vk.format))
      return false;

   for (unsigned r = 0; r < info->num_regions; r++) {
      const struct radv_meta_cs_blit_region *region = &info->regions[r];

      /* The following assertions prevent ac_nir_meta_cs_blit from malfunctioning. */
      /* This is a VK requirement. */
      assert(region->dst_offset.x >= 0 && region->dst_offset.y >= 0 && region->dst_offset.z >= 0);

      /* Negative dst extents should be lowered by the caller.
       * Zeros should be rejected by the caller as no-ops.
       */
      assert(region->dst_extent.x > 0 && region->dst_extent.y > 0 && region->dst_extent.z > 0);

      /* This is a VK requirement. */
      assert(!info->src_image || (region->src_offset.x >= 0 && region->src_offset.y >= 0 && region->src_offset.z >= 0));

      const bool has_cmask_fast_clear =
         radv_image_has_cmask(info->dst_image) && info->dst_image->vk.samples == 1 &&
         radv_layout_can_fast_clear(device, info->dst_image, region->dst_level, info->dst_layout,
                                    radv_image_queue_family_mask(info->dst_image, cmd_buffer->qf));

      /* If the dst can be fast-cleared using CMASK, fall back to a draw-based clear because executing the fast
       * clear elimination pass would be slower.
       */
      if (cmd_buffer->qf == RADV_QUEUE_GENERAL && has_cmask_fast_clear)
         return false;
      else
         assert(!has_cmask_fast_clear);

      if (cmd_buffer->qf == RADV_QUEUE_GENERAL &&
          is_region_partial_subresource(info->dst_image, region->dst_level, &region->dst_offset, &region->dst_extent)) {
         /* GFX12: The HiZ image is cleared by the cs_blit shader for full subresource clears. For partial
          * clears, we use draws, which update HiZ optimally.
          * TODO: use compute for partial clears too
          */
         if (dst_has_gfx12_hiz_image(pdev, info, region) && !info->src_image)
            return false;
      }
   }

   /* Everything after this point expects validated regions and aspects. */

   /* Z/S: We can't do render-based decompression inside a render pass. */
   if (cmd_buffer->state.render.active && dst_zs_needs_render_decompression(cmd_buffer, info))
      return false;

   if (!dst_fmask_is_noop(cmd_buffer, info)) {
      /* Unfortunately, dst_needs_metadata_consistent_codepath completely rejects all FMASK-optimized compute clears
       * and copies. If we can't use compute in one case, we can't use compute in all cases. That's not too bad
       * because:
       * - FMASK-optimized compute copies are often rejected by can_use_fmask_copy
       * - MSAA clears are better done as fast clears.
       */
      if (dst_needs_metadata_consistent_codepath)
         return false;

      /* MSAA color copy: This succeeds only when dst FMASK is already expanded or when the FMASK/CMASK copy
       * is possible.
       */
      if (info->src_image && info->src_image->vk.samples > 1 && info->dst_image->vk.samples > 1 &&
          !can_copy_msaa_color(cmd_buffer, info))
         return false;

      /* MSAA color clear: Not possible if FMASK/CMASK are enabled and CMASK can't be cleared. */
      if (!info->src_image) {
         for (unsigned r = 0; r < info->num_regions; r++) {
            if (!can_clear_cmask(info->dst_image, &info->regions[r].dst_offset, &info->regions[r].dst_extent))
               return false;
         }
      }
   }

   /* Prepare ac_cs_blit_* structures. */
   const bool src_uses_fmask =
      info->src_image && radv_layout_fmask_compression(device, info->src_image, info->src_layout,
                                                       radv_image_queue_family_mask(info->src_image, cmd_buffer->qf)) !=
                            RADV_FMASK_COMPRESSION_NONE;
   VkImageType dst_image_type = info->dst_image->vk.image_type;

   /* GFX6: Image stores into integer views of BC 1D images don't work.
    * Changing the view type to 2D for the descriptor and passing Y=0 into image stores makes it work.
    */
   if (pdev->info.gfx_level == GFX6 && dst_image_type == VK_IMAGE_TYPE_1D &&
       vk_format_is_block_compressed(info->dst_image->vk.format))
      dst_image_type = VK_IMAGE_TYPE_2D;

   const ac_cs_blit_options options = get_ac_options(cmd_buffer);

   ac_cs_blit_description blit = {
      .dst =
         {
            .dim = dst_image_type + 1,
            .is_array = info->dst_image->vk.array_layers > 1,
            .width0 = info->dst_image->vk.extent.width,
            .height0 = info->dst_image->vk.extent.height,
            .depth0 = info->dst_image->vk.extent.depth,
            .num_samples = info->dst_image->vk.samples,
         },
      .src =
         {
            .dim = info->src_image ? info->src_image->vk.image_type + 1 : 0,
            .is_array = info->src_image && info->src_image->vk.array_layers > 1,
            .width0 = info->src_image ? info->src_image->vk.extent.width : 0,
            .height0 = info->src_image ? info->src_image->vk.extent.height : 0,
            .depth0 = info->src_image ? info->src_image->vk.extent.depth : 0,
            .num_samples = info->src_image ? info->src_image->vk.samples : 0,
         },
      .src_has_non_identity_fmask = src_uses_fmask,
      .copy_physical_samples = copy_physical_samples(cmd_buffer, info),
      .dst_store_fmask = dst_use_fmask_stores(cmd_buffer, info),
      .sample0_only = msaa_color_clear_sample0_only(cmd_buffer, info),
      .format_is_96bit = vk_format_is_96bit(info->dst_image->vk.format),
      /* force_f2f16_rtz decreases perf by up to 13% for MSAA resolves due to forcing FP32 loads and ALU.
       * This FP16 RTZ quantization is actually a reduction in precision and Vulkan doesn't require it.
       */
   };

   /* 96-bit elements are in dword units. */
   if (blit.format_is_96bit) {
      blit.dst.width0 *= 3;
      blit.src.width0 *= 3;
   }

   /* Apply heuristics. */
   struct blit_perf_info perf_info;
   get_blit_perf_info(cmd_buffer, info, &blit, dst_needs_metadata_consistent_codepath, &perf_info);

   if (fail_if_slow && !is_compute_faster(cmd_buffer, info, &perf_info, dst_needs_metadata_consistent_codepath)) {
      assert(cmd_buffer->qf == RADV_QUEUE_GENERAL);
      return false;
   }

   blit.dst_non_temporal = use_dst_non_temporal(pdev, info, &perf_info);

   /* Prepare for execution. */
   STACK_ARRAY(struct radv_cs_blit_region_flags, flags, info->num_regions);
   if (!flags) {
      vk_command_buffer_set_error(&cmd_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return true;
   }

   print_info(device, info);

   if (info->barrier_before)
      info->barrier_before(info->barrier_before_params);

   /* Prepare image compression before dispatches if needed. */
   for (unsigned r = 0; r < info->num_regions; r++)
      transition_images_before(cmd_buffer, info, &info->regions[r], &flags[r]);

   /* Execute dispatches for all regions and aspects in parallel. */
   for (unsigned r = 0; r < info->num_regions; r++) {
      const struct radv_meta_cs_blit_region *region = &info->regions[r];

      u_foreach_bit (dst_aspect_index, region->dst_aspect) {
         /* Get formats and src aspect. */
         VkFormat dst_format, src_format;
         VkImageAspectFlags src_aspect;

         get_formats_aspects_surfaces(info, region, 1 << dst_aspect_index, &src_aspect, &dst_format, &src_format,
                                      &blit);

         /* Set the clear value for the aspect. */
         if (info->clear_value) {
            if (dst_format == VK_FORMAT_S8_UINT) {
               blit.clear_color.ui[0] = info->clear_value->depthStencil.stencil & 0xff;
            } else {
               assert(!vk_format_has_stencil(dst_format));
               memcpy(&blit.clear_color, info->clear_value, sizeof(*info->clear_value));
            }
         }

         /* Non-block-compressed "level >= 1" views of block-compressed formats must use single-layer copies
          * on GFX10+. See ac_surf_nbc_view.
          */
         const bool src_nbc_workaround = pdev->info.gfx_level >= GFX10 && info->src_image && region->src_level > 0 &&
                                         info->src_image->vk.image_type != VK_IMAGE_TYPE_3D &&
                                         vk_format_is_block_compressed(info->src_image->vk.format) &&
                                         !vk_format_is_block_compressed(src_format);
         const bool dst_nbc_workaround = pdev->info.gfx_level >= GFX10 && region->dst_level > 0 &&
                                         info->dst_image->vk.image_type != VK_IMAGE_TYPE_3D &&
                                         vk_format_is_block_compressed(info->dst_image->vk.format) &&
                                         !vk_format_is_block_compressed(dst_format);

         if (src_nbc_workaround || dst_nbc_workaround) {
            const unsigned num_layers = region->dst_extent.z;

            /* No Z scaling/flipping. */
            assert(region->dst_extent.z == region->src_extent.z);

            for (unsigned layer = 0; layer < num_layers; layer++) {
               struct radv_meta_cs_blit_region layer_region = *region;
               layer_region.src_offset.z += layer;
               layer_region.dst_offset.z += layer;
               layer_region.src_extent.z = layer_region.dst_extent.z = 1;

               execute_cs_blit(cmd_buffer, info, &options, &blit, &layer_region, &flags[r], src_format, dst_format,
                               src_aspect, 1 << dst_aspect_index, src_nbc_workaround, dst_nbc_workaround);
            }
         } else {
            /* Regular operation. */
            execute_cs_blit(cmd_buffer, info, &options, &blit, region, &flags[r], src_format, dst_format, src_aspect,
                            1 << dst_aspect_index, false, false);
         }
      }
   }

   /* Fix up image compression after dispatches if needed. */
   for (unsigned r = 0; r < info->num_regions; r++) {
      const struct radv_meta_cs_blit_region *region = &info->regions[r];

      /* GFX12: Clear the HiZ image to the clear value. */
      if (!info->src_image && dst_has_gfx12_hiz_image(pdev, info, region)) {
         radv_meta_cs_clear_gfx12_hiz(cmd_buffer, info, region, NULL);
         continue;
      }

      finalize_and_fixup_metadata(cmd_buffer, info, region);
   }

   STACK_ARRAY_FINISH(flags);
   return true;
}
