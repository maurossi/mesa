/*
 * Copyright 2010 Jerome Glisse <glisse@freedesktop.org>
 * Copyright 2015-2021 Advanced Micro Devices, Inc.
 * Copyright 2023 Valve Corporation
 * All Rights Reserved.
 *
 * SPDX-License-Identifier: MIT
 */

#include "radv_sdma.h"
#include "meta/radv_meta.h"
#include "util/macros.h"
#include "radv_cs.h"
#include "radv_formats.h"
#include "radv_tracepoints.h"

#include "ac_cmdbuf_sdma.h"

struct radv_sdma_chunked_copy_info {
   unsigned extent_horizontal_blocks;
   unsigned extent_vertical_blocks;
   unsigned aligned_row_pitch;
   unsigned num_rows_per_copy;
};

ALWAYS_INLINE static uint32_t
radv_sdma_surf_type_from_aspect_mask(const VkImageAspectFlags aspectMask)
{
   if (aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)
      return 1;
   else if (aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT)
      return 2;

   return 0;
}

static struct radv_sdma_chunked_copy_info
radv_sdma_get_chunked_copy_info(const struct radv_device *const device, const struct ac_sdma_surf *const img,
                                const VkExtent3D extent)
{
   const uint32_t blk_h = util_format_get_blockheight(img->img_format);
   const unsigned extent_horizontal_blocks = extent.width;
   const unsigned extent_vertical_blocks = extent.height;
   const unsigned aligned_row_pitch = align(extent_horizontal_blocks, 4);
   const unsigned aligned_row_bytes = aligned_row_pitch * img->bpp;

   /* Assume that we can always copy at least one full row at a time. */
   const unsigned max_num_rows_per_copy =
      MIN2(RADV_SDMA_TRANSFER_TEMP_BYTES / aligned_row_bytes, extent.height * blk_h);
   assert(max_num_rows_per_copy);

   /* Ensure that the number of rows copied at a time is a power of two. */
   const unsigned num_rows_per_copy = MAX2(1, util_next_power_of_two(max_num_rows_per_copy + 1) / 2);

   const struct radv_sdma_chunked_copy_info r = {
      .extent_horizontal_blocks = extent_horizontal_blocks,
      .extent_vertical_blocks = extent_vertical_blocks,
      .aligned_row_pitch = aligned_row_pitch,
      .num_rows_per_copy = num_rows_per_copy,
   };

   return r;
}

static uint32_t
radv_sdma_get_bpe(const struct radv_image *const image, const VkImageSubresourceLayers *subresource)
{
   VkFormat format = vk_format_get_aspect_format(image->vk.format, subresource->aspectMask);

   if (vk_format_is_96bit(format))
      format = radv_meta_get_96bit_channel_format(format);

   return vk_format_get_blocksize(format);
}

struct ac_sdma_surf
radv_sdma_get_buf_surf(const struct radv_image *const image, const VkDeviceMemoryImageCopyKHR *const region)
{
   const struct vk_image_buffer_layout layout = vk_image_memory_copy_layout(&image->vk, region);

   assert(util_bitcount(region->imageSubresource.aspectMask) == 1);

   const uint32_t texel_scale = radv_sdma_get_texel_scale(image);
   const unsigned pitch = (layout.row_stride_B / layout.element_size_B) * texel_scale;
   const unsigned slice_pitch = layout.image_stride_B / layout.element_size_B;

   const uint32_t bpe = radv_sdma_get_bpe(image, &region->imageSubresource);

   const struct ac_sdma_surf info = {
      .va = region->addressRange.address,
      .pitch = pitch,
      .slice_pitch = slice_pitch,
      .bpp = bpe,
   };

   return info;
}

struct ac_sdma_surf
radv_sdma_get_surf(struct radv_cmd_buffer *cmd_buffer, const struct radv_image *const image, VkImageLayout image_layout,
                   const VkImageSubresourceLayers subresource, const VkOffset3D offset)
{
   assert(util_bitcount(subresource.aspectMask) == 1);

   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const unsigned plane_idx = radv_plane_from_aspect(subresource.aspectMask);
   const unsigned binding_idx = image->disjoint ? plane_idx : 0;
   const struct radeon_surf *const surf = &image->planes[plane_idx].surface;
   const struct radv_image_binding *binding = &image->bindings[binding_idx];
   const uint64_t va = binding->addr;
   const uint32_t bpe = radv_sdma_get_bpe(image, &subresource);
   const uint32_t blk_w = vk_format_get_blockwidth(image->vk.format);
   const VkFormat aspect_format = vk_format_get_aspect_format(image->vk.format, subresource.aspectMask);
   const uint32_t first_level = subresource.mipLevel;
   const uint32_t texel_scale = radv_sdma_get_texel_scale(image);
   const bool is_stencil = subresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT;
   const struct legacy_surf_level *legacy_level = NULL;

   if (pdev->info.gfx_level < GFX9)
      legacy_level = ac_surface_get_legacy_level(surf, first_level, is_stencil);

   struct ac_sdma_surf info = {
      .surf = surf,
      .img_format = radv_format_to_pipe_format(image->vk.format),
      .format = radv_format_to_pipe_format(aspect_format),
      .is_color = vk_format_is_color(aspect_format),
      .extent =
         {
            .width = vk_format_get_plane_width(image->vk.format, plane_idx, image->vk.extent.width),
            .height = vk_format_get_plane_height(image->vk.format, plane_idx, image->vk.extent.height),
         },
      .bpp = bpe,
      .first_level = first_level,
      .num_levels = image->vk.mip_levels,
      .is_stencil = is_stencil,
   };

   info.offset.x = offset.x * texel_scale;
   info.offset.y = offset.y;
   info.offset.z = image->vk.image_type == VK_IMAGE_TYPE_3D ? offset.z : subresource.baseArrayLayer;

   const VkExtent3D img_extent = {
      .width = vk_format_get_plane_width(image->vk.format, plane_idx, image->vk.extent.width),
      .height = vk_format_get_plane_height(image->vk.format, plane_idx, image->vk.extent.height),
   };

   const VkExtent3D img_extent_el = vk_image_extent_to_elements(&image->vk, img_extent);

   info.extent.width = img_extent_el.width;
   info.extent.height = img_extent_el.height;
   info.extent.depth = image->vk.image_type == VK_IMAGE_TYPE_3D ? image->vk.extent.depth : image->vk.array_layers;

   uint64_t surf_offset = 0;

   if (pdev->info.gfx_level >= GFX9) {
      if (is_stencil)
         surf_offset = surf->u.gfx9.zs.stencil_offset;
      else
         surf_offset = surf->u.gfx9.surf_offset;
   } else {
      surf_offset = (uint64_t)legacy_level->offset_256B * 256;
   }

   if (surf->is_linear) {
      info.va = va + surf_offset;

      if (pdev->info.gfx_level >= GFX9) {
         info.va += surf->u.gfx9.offset[first_level];
         info.pitch = surf->u.gfx9.pitch[first_level] / blk_w;
         info.slice_pitch = surf->u.gfx9.surf_slice_size / bpe;
      } else {
         info.pitch = legacy_level->nblk_x * texel_scale;
         info.slice_pitch = legacy_level->slice_size_dw * 4 / bpe;
      }
   } else {
      const uint32_t queue_mask = radv_image_queue_family_mask(image, cmd_buffer->qf);
      const bool htile_compressed =
         radv_layout_is_htile_compressed(device, image, subresource.mipLevel, image_layout, queue_mask);
      const bool dcc_compressed =
         radv_layout_dcc_compressed(device, image, subresource.mipLevel, image_layout, queue_mask);

      /* 1D resources should be linear. */
      if (pdev->info.gfx_level >= GFX9)
         assert(surf->u.gfx9.resource_type != RADEON_RESOURCE_1D);

      info.va = va + surf_offset;

      if (pdev->info.gfx_level >= GFX9 || surf->u.legacy.level[first_level].mode == RADEON_SURF_MODE_2D)
         info.va |= surf->tile_swizzle << 8;

      if (dcc_compressed || htile_compressed) {
         assert(pdev->info.sdma_supports_compression && pdev->info.gfx_level < GFX12);

         info.is_compressed = true;
         info.meta_va = va + surf->meta_offset;
         info.surf_type = radv_sdma_surf_type_from_aspect_mask(subresource.aspectMask);
         info.htile_enabled = htile_compressed;
      }
   }

   if (pdev->info.gfx_level >= GFX12)
      info.is_compressed = binding->bo && binding->bo->gfx12_allow_dcc;

   return info;
}

static void
radv_sdma_emit_nop(const struct radv_device *device, struct radv_cmd_stream *cs)
{
   radeon_check_space(device->ws, cs->b, 1);
   ac_emit_sdma_nop(cs->b);
}

void
radv_sdma_copy_memory(const struct radv_device *device, struct radv_cmd_stream *cs, uint64_t src_va, uint64_t dst_va,
                      uint64_t size)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   while (size > 0) {
      radeon_check_space(device->ws, cs->b, 8);
      uint64_t bytes_written = ac_emit_sdma_copy_linear(cs->b, pdev->info.sdma_ip_version, src_va, dst_va, size, false);

      size -= bytes_written;
      src_va += bytes_written;
      dst_va += bytes_written;
   }
}

void
radv_sdma_fill_memory(const struct radv_device *device, struct radv_cmd_stream *cs, uint64_t va, uint64_t size,
                      const uint32_t value)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   while (size > 0) {
      radeon_check_space(device->ws, cs->b, 5);
      uint64_t bytes_written = ac_emit_sdma_constant_fill(cs->b, pdev->info.sdma_ip_version, va, size, value);

      size -= bytes_written;
      va += bytes_written;
   }
}

static void
radv_sdma_emit_copy_linear_sub_window(const struct radv_device *device, struct radv_cmd_stream *cs,
                                      const struct ac_sdma_surf *const src, const struct ac_sdma_surf *const dst,
                                      const VkExtent3D extent)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   radeon_check_space(device->ws, cs->b, 13);
   ac_emit_sdma_copy_linear_sub_window(cs->b, pdev->info.sdma_ip_version, src, dst, extent.width, extent.height,
                                       extent.depth);
}

static void
radv_sdma_emit_copy_tiled_sub_window(const struct radv_device *device, struct radv_cmd_stream *cs,
                                     const struct ac_sdma_surf *const tiled, const struct ac_sdma_surf *const linear,
                                     const VkExtent3D extent, const bool detile)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   radeon_check_space(device->ws, cs->b, 17);
   ac_emit_sdma_copy_tiled_sub_window(cs->b, &pdev->info, linear, tiled, detile, extent.width, extent.height,
                                      extent.depth, false);
}

static void
radv_sdma_emit_copy_t2t_sub_window(const struct radv_device *device, struct radv_cmd_stream *cs,
                                   const struct ac_sdma_surf *const src, const struct ac_sdma_surf *const dst,
                                   const VkExtent3D extent)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   radeon_check_space(device->ws, cs->b, 18);
   ac_emit_sdma_copy_t2t_sub_window(cs->b, &pdev->info, src, dst, extent.width, extent.height, extent.depth);
}

static void
radv_sdma_copy_buffer_image_split(const struct radv_device *device, struct radv_cmd_stream *cs,
                                  const struct ac_sdma_surf *buf, const struct ac_sdma_surf *img,
                                  const VkExtent3D extent, bool to_image)
{
   const struct radv_physical_device *const pdev = radv_device_physical(device);
   const uint32_t max_extent = ac_sdma_max_img_extent(pdev->info.sdma_ip_version);
   const uint32_t first_part = util_next_power_of_two(max_extent) / 2;
   VkExtent3D e = extent;
   struct ac_sdma_surf b = *buf;
   struct ac_sdma_surf i = *img;

   if (extent.width > max_extent) {
      e.width = first_part;
      radv_sdma_copy_buffer_image(device, cs, &b, &i, e, to_image);

      const uint32_t second_part = extent.width - first_part;
      e.width = second_part;
      b.offset.x += first_part;
      i.offset.x += first_part;
      radv_sdma_copy_buffer_image(device, cs, &b, &i, e, to_image);

      return;
   }

   if (extent.height > max_extent) {
      e.height = first_part;
      radv_sdma_copy_buffer_image(device, cs, &b, &i, e, to_image);

      const uint32_t second_part = extent.height - first_part;
      e.height = second_part;
      b.offset.y += first_part;
      i.offset.y += first_part;
      radv_sdma_copy_buffer_image(device, cs, &b, &i, e, to_image);
   }
}

void
radv_sdma_copy_buffer_image(const struct radv_device *device, struct radv_cmd_stream *cs,
                            const struct ac_sdma_surf *buf, const struct ac_sdma_surf *img, const VkExtent3D extent,
                            bool to_image)
{
   const struct radv_physical_device *const pdev = radv_device_physical(device);
   const uint32_t max_extent = ac_sdma_max_img_extent(pdev->info.sdma_ip_version);

   if (extent.width > max_extent || extent.height > max_extent) {
      radv_sdma_copy_buffer_image_split(device, cs, buf, img, extent, to_image);
      return;
   }

   if (img->surf->is_linear) {
      if (to_image)
         radv_sdma_emit_copy_linear_sub_window(device, cs, buf, img, extent);
      else
         radv_sdma_emit_copy_linear_sub_window(device, cs, img, buf, extent);
   } else {
      radv_sdma_emit_copy_tiled_sub_window(device, cs, img, buf, extent, !to_image);
   }
}

static void
radv_sdma_single_copy_buffer_image_unaligned(const struct radv_device *device, struct radv_cmd_stream *cs,
                                             const struct ac_sdma_surf *buf, const struct ac_sdma_surf *img_in,
                                             const VkExtent3D base_extent, const uint64_t temp_bo_va, bool to_image)
{
   const struct radv_physical_device *const pdev = radv_device_physical(device);

   bool copy_from_dst = false;
   uint32_t x_diff = 0;
   struct ac_sdma_surf img = *img_in;
   VkExtent3D extent = base_extent;
   extent.depth = 1;

   /* SDMA v2-v3:
    * Align image offset and copy extent to dwords,
    * which is required by the HW, otherwise SDMA can hang.
    *
    * For image to buffer copies, this just means that a wider chunk
    * of the image is copied to the temporary buffer and then we
    * only copy the necessary parts using linear copy.
    *
    * For buffer to image copies, this means that we need to copy
    * a wider chunk from the temporary buffer to the destination image.
    * To make that work, we need to first copy part of the
    * destination image to the temporary buffer.
    */
   if (pdev->info.sdma_ip_version < SDMA_4_0) {
      /* Align the offset down to dwords */
      uint32_t adjusted_x = ((img.offset.x * img.bpp) & 0xfffffffc) / img.bpp;
      assert(adjusted_x <= img.offset.x);
      x_diff = img.offset.x - adjusted_x;

      /* Align the width up to dwords, taking into account the adjusted offset. */
      uint32_t adjusted_width = align((extent.width + x_diff) * img.bpp, 4) / img.bpp;
      assert(adjusted_width >= extent.width);

      if (to_image)
         copy_from_dst = adjusted_x != img.offset.x || adjusted_width != extent.width;

      img.offset.x = adjusted_x;
      extent.width = adjusted_width;
   }

   const struct radv_sdma_chunked_copy_info info = radv_sdma_get_chunked_copy_info(device, &img, extent);
   struct ac_sdma_surf tmp = {
      .surf = img.surf,
      .va = temp_bo_va,
      .format = img.format,
      .bpp = img.bpp,
      .pitch = info.aligned_row_pitch,
      .slice_pitch = info.aligned_row_pitch * info.extent_vertical_blocks,
   };

   for (unsigned slice = 0; slice < base_extent.depth; ++slice) {
      for (unsigned row = 0; row < info.extent_vertical_blocks; row += info.num_rows_per_copy) {
         const unsigned rows = MIN2(info.extent_vertical_blocks - row, info.num_rows_per_copy);

         img.offset.y = img_in->offset.y + row;
         img.offset.z = img_in->offset.z + slice;
         extent.height = rows;
         tmp.slice_pitch = tmp.pitch * rows;

         if (copy_from_dst) {
            /* This workaround is necessary to dword-align some copy operations.
             * 1 bytes per pixel - need 4 pixels to dword-align
             * 2 bytes per pixel - need 2 pixels to dword-align
             * 4 bytes per pixel (or more) - not needed (every pixel is dword aligned)
             */
            const uint32_t pixels_from_dst = img.bpp == 1 ? 4 : 2;

            if (extent.width <= pixels_from_dst * 2) {
               /* Image is small, just copy the whole thing. */
               radv_sdma_copy_buffer_image(device, cs, &tmp, &img, extent, false);
            } else {
               /* We aligned the left edge (X offset) to make the copy possible.
                * Need to copy a few pixels from the left edge of the destination image.
                */
               if (img.offset.x != img_in->offset.x) {
                  VkExtent3D left_extent = extent;
                  left_extent.width = pixels_from_dst;
                  radv_sdma_copy_buffer_image(device, cs, &tmp, &img, left_extent, false);
               }

               /* We aligned the right edge (X offset + width) to make the copy possible.
                * Need to copy a few pixels from the right edge of the destination image.
                */
               if ((img.offset.x + extent.width) != (img_in->offset.x + base_extent.width)) {
                  struct ac_sdma_surf right_img = img;
                  struct ac_sdma_surf right_tmp = tmp;
                  VkExtent3D right_extent = extent;
                  right_extent.width = pixels_from_dst;
                  right_img.offset.x += extent.width - right_extent.width;
                  right_tmp.va += (extent.width - right_extent.width) * img.bpp;
                  radv_sdma_copy_buffer_image(device, cs, &right_tmp, &right_img, right_extent, false);
               }
            }

            /* Wait for the copies to finish. */
            radv_sdma_emit_nop(device, cs);
         }

         if (!to_image) {
            /* Copy the rows from the image to the temporary buffer. */
            radv_sdma_copy_buffer_image(device, cs, &tmp, &img, extent, false);

            /* Wait for the copy to finish. */
            radv_sdma_emit_nop(device, cs);
         }

         /* buffer to image: copy each row from source buffer to temporary buffer.
          * image to buffer: copy each row from temporary buffer to destination buffer.
          */
         for (unsigned r = 0; r < rows; ++r) {
            const uint64_t buf_va = buf->va + slice * buf->slice_pitch * img.bpp + (row + r) * buf->pitch * img.bpp;
            const uint64_t tmp_va = tmp.va + (r * info.aligned_row_pitch + x_diff) * img.bpp;
            radv_sdma_copy_memory(device, cs, to_image ? buf_va : tmp_va, to_image ? tmp_va : buf_va,
                                  base_extent.width * img.bpp);
         }

         /* Wait for the copy to finish. */
         radv_sdma_emit_nop(device, cs);

         if (to_image) {
            /* Copy the rows from the temporary buffer to the destination image. */
            radv_sdma_copy_buffer_image(device, cs, &tmp, &img, extent, true);

            /* Wait for the copy to finish. */
            radv_sdma_emit_nop(device, cs);
         }
      }
   }
}

void
radv_sdma_copy_buffer_image_unaligned(const struct radv_device *device, struct radv_cmd_stream *cs,
                                      const struct ac_sdma_surf *buf, const struct ac_sdma_surf *img,
                                      const VkExtent3D extent, const uint64_t temp_bo_va, bool to_image)
{
   const struct radv_physical_device *const pdev = radv_device_physical(device);

   if (pdev->info.sdma_ip_version >= SDMA_4_0) {
      radv_sdma_single_copy_buffer_image_unaligned(device, cs, buf, img, extent, temp_bo_va, to_image);
      return;
   }

   /* SDMA v3.x and older have restrictions on image offset and extent alignment.
    * Instead of applying the full unaligned buffer copy workaround which
    * causes us to copy the image twice, we can try to align the image
    * so that we can perform the bulk of the copy on a properly aligned image
    * and only apply the workaround near the left and right edges.
    * This way, we minimize the perf loss caused by the misalignment.
    */
   const uint32_t pixel_alignment = MAX2(8 * img->bpp, 16) / img->bpp;
   struct ac_sdma_surf aligned_img = *img;
   struct ac_sdma_surf aligned_buf = *buf;
   VkExtent3D aligned_extent = extent;

   aligned_img.offset.x = align(img->offset.x, pixel_alignment);
   aligned_extent.width -= aligned_img.offset.x - img->offset.x;
   aligned_extent.width = align(aligned_extent.width, pixel_alignment) - pixel_alignment;
   aligned_buf.va = buf->va + (aligned_img.offset.x - img->offset.x) * img->bpp;

   if (extent.width <= pixel_alignment * 2 || !aligned_extent.width ||
       ac_sdma_use_unaligned_buffer_image_copy(&pdev->info, &aligned_buf, &aligned_img, aligned_extent.width,
                                               aligned_extent.height, aligned_extent.depth)) {
      radv_sdma_single_copy_buffer_image_unaligned(device, cs, buf, img, extent, temp_bo_va, to_image);
      return;
   }

   /* Use aligned copy for the bulk of the image. */
   radv_sdma_copy_buffer_image(device, cs, &aligned_buf, &aligned_img, aligned_extent, to_image);

   /* Use unaligned copy workaround for the left edge. */
   VkExtent3D left_extent = extent;
   left_extent.width = aligned_img.offset.x - img->offset.x;

   if (left_extent.width)
      radv_sdma_single_copy_buffer_image_unaligned(device, cs, buf, img, left_extent, temp_bo_va, to_image);

   /* Use unaligned copy workaround for the right edge. */
   VkExtent3D right_extent = extent;
   right_extent.width = img->offset.x + extent.width - aligned_img.offset.x - aligned_extent.width;
   struct ac_sdma_surf right_buf = *buf;
   right_buf.va = buf->va + (extent.width - right_extent.width) * img->bpp;
   struct ac_sdma_surf right_img = *img;
   right_img.offset.x = img->offset.x + extent.width - right_extent.width;

   if (right_extent.width)
      radv_sdma_single_copy_buffer_image_unaligned(device, cs, &right_buf, &right_img, right_extent, temp_bo_va,
                                                   to_image);
}

static void
radv_sdma_copy_image_split(const struct radv_device *device, struct radv_cmd_stream *cs, const struct ac_sdma_surf *src,
                           const struct ac_sdma_surf *dst, const VkExtent3D extent)
{
   const struct radv_physical_device *const pdev = radv_device_physical(device);
   const uint32_t max_extent = ac_sdma_max_img_extent(pdev->info.sdma_ip_version);
   const uint32_t first_part = util_next_power_of_two(max_extent) / 2;
   VkExtent3D e = extent;
   struct ac_sdma_surf s = *src;
   struct ac_sdma_surf d = *dst;

   if (extent.width > max_extent) {
      e.width = first_part;
      radv_sdma_copy_image(device, cs, &s, &d, e);

      const uint32_t second_part = extent.width - first_part;
      e.width = second_part;
      s.offset.x += first_part;
      d.offset.x += first_part;
      radv_sdma_copy_image(device, cs, &s, &d, e);

      return;
   }

   if (extent.height > max_extent) {
      e.height = first_part;
      radv_sdma_copy_image(device, cs, &s, &d, e);

      const uint32_t second_part = extent.height - first_part;
      e.height = second_part;
      s.offset.y += first_part;
      d.offset.y += first_part;
      radv_sdma_copy_image(device, cs, &s, &d, e);
   }
}

void
radv_sdma_copy_image(const struct radv_device *device, struct radv_cmd_stream *cs, const struct ac_sdma_surf *src,
                     const struct ac_sdma_surf *dst, const VkExtent3D extent)
{
   const struct radv_physical_device *const pdev = radv_device_physical(device);
   const uint32_t max_extent = ac_sdma_max_img_extent(pdev->info.sdma_ip_version);

   if (extent.width > max_extent || extent.height > max_extent) {
      radv_sdma_copy_image_split(device, cs, src, dst, extent);
      return;
   }

   if (src->surf->is_linear) {
      if (dst->surf->is_linear) {
         radv_sdma_emit_copy_linear_sub_window(device, cs, src, dst, extent);
      } else {
         radv_sdma_emit_copy_tiled_sub_window(device, cs, dst, src, extent, false);
      }
   } else {
      if (dst->surf->is_linear) {
         radv_sdma_emit_copy_tiled_sub_window(device, cs, src, dst, extent, true);
      } else {
         radv_sdma_emit_copy_t2t_sub_window(device, cs, src, dst, extent);
      }
   }
}

void
radv_sdma_copy_image_t2t_scanline(const struct radv_device *device, struct radv_cmd_stream *cs,
                                  const struct ac_sdma_surf *src, const struct ac_sdma_surf *dst,
                                  const VkExtent3D extent, const uint64_t temp_bo_va)
{
   const struct radv_physical_device *const pdev = radv_device_physical(device);
   const struct radv_sdma_chunked_copy_info info = radv_sdma_get_chunked_copy_info(device, src, extent);
   const uint64_t temp_bufimg_va = temp_bo_va + RADV_SDMA_TRANSFER_TEMP_BYTES;
   struct ac_sdma_surf t2l_src = *src;
   struct ac_sdma_surf t2l_dst = {
      .surf = src->surf,
      .va = temp_bo_va,
      .format = src->format,
      .bpp = src->bpp,
      .is_compressed = src->is_compressed,
      .pitch = info.aligned_row_pitch,
   };
   struct ac_sdma_surf l2t_dst = *dst;
   struct ac_sdma_surf l2t_src = {
      .surf = dst->surf,
      .va = temp_bo_va,
      .format = dst->format,
      .bpp = dst->bpp,
      .is_compressed = dst->is_compressed,
      .pitch = info.aligned_row_pitch,
   };

   for (unsigned slice = 0; slice < extent.depth; ++slice) {
      for (unsigned row = 0; row < info.extent_vertical_blocks; row += info.num_rows_per_copy) {
         const unsigned rows = MIN2(info.extent_vertical_blocks - row, info.num_rows_per_copy);

         const VkExtent3D new_extent = {
            .width = info.extent_horizontal_blocks,
            .height = rows,
            .depth = 1,
         };

         t2l_src.offset.y = src->offset.y + row;
         t2l_src.offset.z = src->offset.z + slice;
         t2l_dst.slice_pitch = t2l_dst.pitch * rows;

         if (!ac_sdma_use_unaligned_buffer_image_copy(&pdev->info, &t2l_dst, &t2l_src, new_extent.width,
                                                      new_extent.height, new_extent.depth))
            radv_sdma_copy_buffer_image(device, cs, &t2l_dst, &t2l_src, new_extent, false);
         else
            radv_sdma_copy_buffer_image_unaligned(device, cs, &t2l_dst, &t2l_src, new_extent, temp_bufimg_va, false);
         radv_sdma_emit_nop(device, cs);

         l2t_dst.offset.y = dst->offset.y + row;
         l2t_dst.offset.z = dst->offset.z + slice;
         l2t_src.slice_pitch = l2t_src.pitch * rows;

         if (!ac_sdma_use_unaligned_buffer_image_copy(&pdev->info, &l2t_src, &l2t_dst, new_extent.width,
                                                      new_extent.height, new_extent.depth))
            radv_sdma_copy_buffer_image(device, cs, &l2t_src, &l2t_dst, new_extent, true);
         else
            radv_sdma_copy_buffer_image_unaligned(device, cs, &l2t_src, &l2t_dst, new_extent, temp_bufimg_va, true);
         radv_sdma_emit_nop(device, cs);
      }
   }
}

bool
radv_sdma_supports_image(const struct radv_cmd_buffer *cmd_buffer, const struct radv_image *image,
                         VkImageLayout image_layout, const VkImageSubresourceLayers *subresource, bool to_image)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const uint32_t queue_mask = radv_image_queue_family_mask(image, cmd_buffer->qf);

   /* Fallback to compute when SDMA doesn't support compression to avoid disabling DCC/HTILE for
    * concurrent images. Only GFX9 and older, Navi10 and GFX1013 are affected.
    */
   if (!pdev->info.sdma_supports_compression &&
       (radv_layout_dcc_compressed(device, image, subresource->mipLevel, image_layout, queue_mask) ||
        radv_layout_is_htile_compressed(device, image, subresource->mipLevel, image_layout, queue_mask)))
      return false;

   /* Only GFX11 can write the uncompressed DWORD to HTILE for depth-only or stencil-only and
    * without MSAA. Otherwise, fallback to compute.
    */
   if (pdev->info.gfx_level < GFX12 && to_image &&
       radv_layout_is_htile_compressed(device, image, subresource->mipLevel, image_layout, queue_mask) &&
       !radv_image_decompress_htile_on_image_stores(device, image))
      return false;

   /* GFX10.3 has an issue with the E5B9G9R9 format when DCC is enabled on SDMA, it seems to leave
    * stale data. Fallback to compute to workaround it.
    */
   if (pdev->info.gfx_level == GFX10_3 && image->vk.format == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 &&
       radv_layout_dcc_compressed(device, image, subresource->mipLevel, image_layout, queue_mask))
      return false;

   if (radv_is_format_emulated(pdev, image->vk.format))
      return to_image ? false : true;

   if (!pdev->info.sdma_supports_sparse && (image->vk.create_flags & VK_IMAGE_CREATE_2_SPARSE_RESIDENCY_BIT_KHR))
      return false;

   if (image->vk.samples != VK_SAMPLE_COUNT_1_BIT)
      return false;

   return true;
}

void
radv_sdma_clear_hiz(const struct radv_device *device, struct radv_cmd_stream *cs, struct radv_image *image,
                    const VkImageSubresourceRange *range, uint32_t value)
{
   const struct gfx12_hiz_layout *hiz = &image->planes[0].surface.u.gfx9.zs.hiz;
   const uint32_t level_count = vk_image_subresource_level_count(&image->vk, range);
   const uint32_t layer_count = vk_image_subresource_layer_count(&image->vk, range);
   const uint32_t last_level = range->baseMipLevel + level_count - 1;
   const uint64_t clear_offset = hiz->mip_levels[range->baseMipLevel].offset;
   const uint64_t clear_end = hiz->mip_levels[last_level].offset + hiz->mip_levels[last_level].size;

   radv_cs_add_buffer(device->ws, cs->b, image->bindings[0].bo);

   for (uint32_t layer = 0; layer < layer_count; layer++) {
      const uint64_t va = image->bindings[0].addr + hiz->offset +
                          (uint64_t)(range->baseArrayLayer + layer) * hiz->slice_size + clear_offset;

      radv_sdma_fill_memory(device, cs, va, clear_end - clear_offset, value);
   }
}

void
radv_sdma_wait_mem(const struct radv_device *device, struct radv_cmd_stream *cs, uint32_t op, uint64_t va, uint32_t ref)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   ASSERTED unsigned cdw_max = radeon_check_space(device->ws, cs->b, 7);

   ac_emit_sdma_wait_mem(cs->b, pdev->info.sdma_ip_version, op, va, ref, 0xffffffff);

   assert(cs->b->cdw <= cdw_max);
}

static void
radv_sdma_write_data_head(const struct radv_device *device, struct radv_cmd_stream *cs, uint64_t va, uint32_t count)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   ac_emit_sdma_write_data_head(cs->b, pdev->info.sdma_ip_version, va, count);
}

void
radv_sdma_write_data(const struct radv_device *device, struct radv_cmd_stream *cs, uint64_t va, uint32_t count,
                     const uint32_t *dwords)
{
   ASSERTED const unsigned cdw_end = radeon_check_space(device->ws, cs->b, 4 + count);

   radv_sdma_write_data_head(device, cs, va, count);

   radeon_begin(cs);
   radeon_emit_array(dwords, count);
   radeon_end();

   assert(cs->b->cdw == cdw_end);
}

void
radv_sdma_write_fence(const struct radv_device *device, struct radv_cmd_stream *cs, uint64_t va, uint32_t value)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   ASSERTED unsigned cdw_max = radeon_check_space(device->ws, cs->b, 5);

   ac_emit_sdma_fence(cs->b, pdev->info.sdma_ip_version, va, value);

   assert(cs->b->cdw <= cdw_max);
}

void
radv_sdma_write_timestamp(const struct radv_device *device, struct radv_cmd_stream *cs, uint32_t num_queries,
                          uint64_t va, uint32_t stride)
{
   const struct radv_physical_device *pdev = radv_device_physical(device);

   if (pdev->drirc.debug.flush_before_timestamp_write)
      radv_sdma_emit_nop(device, cs);

   ASSERTED unsigned cdw_max = radeon_check_space(device->ws, cs->b, num_queries * 3);

   for (unsigned i = 0; i < num_queries; ++i) {
      ac_emit_sdma_write_timestamp(cs->b, pdev->info.sdma_ip_version, va);
      va += stride;
   }

   assert(cs->b->cdw <= cdw_max);
}

void
radv_sdma_update_dcc_metadata(const struct radv_device *device, struct radv_cmd_stream *cs, struct radv_image *image,
                              const VkImageSubresourceRange *range, bool value)
{
   if (image->dcc_pred_offset == 0)
      return;

   const uint64_t pred_val = value;
   const uint64_t va = radv_image_get_dcc_pred_va(image, range->baseMipLevel);
   const uint32_t level_count = vk_image_subresource_level_count(&image->vk, range);

   assert(radv_dcc_enabled(image, range->baseMipLevel));

   ASSERTED const unsigned cdw_end = radeon_check_space(device->ws, cs->b, 4 + 2 * level_count);

   radv_sdma_write_data_head(device, cs, va, 2 * level_count);

   radeon_begin(cs);
   for (uint32_t l = 0; l < level_count; l++) {
      radeon_emit(pred_val);
      radeon_emit(pred_val >> 32);
   }
   radeon_end();

   assert(cs->b->cdw == cdw_end);
}

void
radv_sdma_clear_dcc(const struct radv_device *device, struct radv_cmd_stream *cs, struct radv_image *image,
                    const VkImageSubresourceRange *range, uint32_t value)
{
   const uint32_t level_count = vk_image_subresource_level_count(&image->vk, range);
   const uint32_t layer_count = vk_image_subresource_layer_count(&image->vk, range);

   radv_cs_add_buffer(device->ws, cs->b, image->bindings[0].bo);

   for (uint32_t l = 0; l < level_count; l++) {
      uint64_t dcc_offset, dcc_size;

      radv_image_get_dcc_clear_range(device, image, range->baseMipLevel + l, range->baseArrayLayer, layer_count,
                                     &dcc_offset, &dcc_size);

      /* Do not clear this level if it can't be compressed. */
      if (!dcc_size)
         continue;

      radv_sdma_fill_memory(device, cs, image->bindings[0].addr + dcc_offset, dcc_size, value);
   }
}

static void
radv_transfer_init_color_image_metadata(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                                        VkImageLayout src_layout, VkImageLayout dst_layout, unsigned src_queue_mask,
                                        unsigned dst_queue_mask, const VkImageSubresourceRange *range)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const uint32_t layer_count = vk_image_subresource_layer_count(&image->vk, range);
   const uint32_t level_count = vk_image_subresource_level_count(&image->vk, range);
   struct radv_cmd_stream *cs = cmd_buffer->cs;
   struct radv_barrier_data barrier = {0};

   barrier.layout_transitions.init_mask_ram = 1;
   radv_describe_layout_transition(cmd_buffer, &barrier);

   radv_cs_add_buffer(device->ws, cs->b, image->bindings[0].bo);

   if (radv_image_has_cmask(image)) {
      const uint32_t cmask_initial_value = radv_get_cmask_initial_value(image);
      uint64_t cmask_offset, cmask_size;

      radv_image_get_cmask_clear_copy_buffer_range(image, range->baseArrayLayer, layer_count, &cmask_offset,
                                                   &cmask_size);

      radv_sdma_fill_memory(device, cs, image->bindings[0].addr + cmask_offset, cmask_size, cmask_initial_value);
   }

   if (radv_image_has_fmask(image)) {
      const uint32_t fmask_initial_value = radv_get_fmask_initial_value(image);
      uint64_t fmask_offset, fmask_size;

      radv_image_get_fmask_clear_range(image, range->baseArrayLayer, layer_count, &fmask_offset, &fmask_size);

      radv_sdma_fill_memory(device, cs, image->bindings[0].addr + fmask_offset, fmask_size, fmask_initial_value);
   }

   const struct radv_color_metadata_init init =
      radv_image_get_color_metadata_init(device, image, src_layout, dst_layout, dst_queue_mask, range);

   if (init.dcc) {
      uint32_t dcc_fixup_offset = 0;

      radv_sdma_clear_dcc(device, cs, image, range, init.dcc_value);

      if (radv_image_need_dcc_fixup(device, image, &dcc_fixup_offset)) {
         radv_sdma_fill_memory(device, cs,
                               image->bindings[0].addr + image->planes[0].surface.meta_offset + dcc_fixup_offset,
                               image->planes[0].surface.meta_size - dcc_fixup_offset, 0xffffffff);
      }

      if (radv_image_has_display_dcc(image)) {
         radv_sdma_fill_memory(device, cs, image->bindings[0].addr + image->planes[0].surface.display_dcc_offset,
                               image->planes[0].surface.u.gfx9.color.display_dcc_size, init.dcc_value);
      }
   }

   if (init.clear_metadata) {
      if (image->fce_pred_offset) {
         const uint64_t va = radv_image_get_fce_pred_va(image, range->baseMipLevel);

         radv_sdma_fill_memory(device, cs, va, 8 * level_count, 0);
      }

      if (radv_image_has_clear_value(image)) {
         const uint64_t va = radv_image_get_fast_clear_va(image, range->baseMipLevel);

         radv_sdma_fill_memory(device, cs, va, 8 * level_count, 0);
      }
   }

   if (init.dcc_metadata)
      radv_sdma_update_dcc_metadata(device, cs, image, range, init.dcc_value != DCC_UNCOMPRESSED);
}

void
radv_transfer_clear_htile(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                          const VkImageSubresourceRange *range, uint32_t value,
                          enum radv_meta_htile_preserve_flags flags)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const uint32_t level_count = vk_image_subresource_level_count(&image->vk, range);
   const uint32_t layer_count = vk_image_subresource_layer_count(&image->vk, range);
   struct radv_cmd_stream *cs = cmd_buffer->cs;

   if (radv_htile_clear_needs_rmw(cmd_buffer, image, range, flags)) {
      /* Fallback to compute because RMW HTILE clear on SDMA isn't possible. */
      if (!radv_meta_gang_compute_begin(cmd_buffer))
         return;

      cmd_buffer->state.flush_bits |= radv_clear_htile_rmw(cmd_buffer, image, range, value, flags);

      radv_meta_gang_compute_end(cmd_buffer);
      return;
   }

   radv_cs_add_buffer(device->ws, cs->b, image->bindings[0].bo);

   if (level_count != image->vk.mip_levels) {
      for (uint32_t layer = 0; layer < layer_count; layer++) {
         for (uint32_t l = 0; l < level_count; l++) {
            const uint32_t level = range->baseMipLevel + l;
            uint64_t htile_offset, htile_size;

            radv_image_get_htile_clear_range(device, image, false, level, range->baseArrayLayer + layer, 1,
                                             &htile_offset, &htile_size);

            /* Do not clear this level if HTILE is disabled for it. */
            if (!htile_size)
               continue;

            radv_sdma_fill_memory(device, cs, image->bindings[0].addr + htile_offset, htile_size, value);
         }
      }
   } else {
      uint64_t htile_offset, htile_size;

      radv_image_get_htile_clear_range(device, image, true, 0, range->baseArrayLayer, layer_count, &htile_offset,
                                       &htile_size);

      radv_sdma_fill_memory(device, cs, image->bindings[0].addr + htile_offset, htile_size, value);
   }
}

static void
radv_sdma_init_ds_clear_metadata(const struct radv_device *device, struct radv_cmd_stream *cs, struct radv_image *image,
                                 const VkImageSubresourceRange *range)
{
   const uint32_t level_count = vk_image_subresource_level_count(&image->vk, range);

   if (range->aspectMask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
      const uint64_t va = radv_get_ds_clear_value_va(image, range->baseMipLevel);

      radv_sdma_fill_memory(device, cs, va, 8 * level_count, 0);
   } else {
      const uint32_t offset = range->aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT ? 4 : 0;

      for (uint32_t l = 0; l < level_count; l++) {
         const uint64_t va = radv_get_ds_clear_value_va(image, range->baseMipLevel + l);
         radv_sdma_fill_memory(device, cs, va + offset, 4, 0);
      }
   }
}

static void
radv_transfer_init_depth_image_metadata(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                                        VkImageLayout src_layout, const VkImageSubresourceRange *range)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const uint32_t level_count = vk_image_subresource_level_count(&image->vk, range);
   const bool all_layers =
      range->baseArrayLayer == 0 && vk_image_subresource_layer_count(&image->vk, range) == image->vk.array_layers;
   struct radv_cmd_stream *cs = cmd_buffer->cs;
   struct radv_barrier_data barrier = {0};

   barrier.layout_transitions.init_mask_ram = 1;
   radv_describe_layout_transition(cmd_buffer, &barrier);

   radv_cs_add_buffer(device->ws, cs->b, image->bindings[0].bo);

   if (pdev->info.gfx_level >= GFX12) {
      const uint32_t hiz_initial_value = radv_gfx12_get_hiz_initial_value();

      assert(radv_image_has_hiz(image));

      radv_sdma_clear_hiz(device, cs, image, range, hiz_initial_value);

      if (radv_image_has_hiz_metadata(image)) {
         if (all_layers || src_layout != VK_IMAGE_LAYOUT_ZERO_INITIALIZED_EXT) {
            const uint64_t va = radv_get_hiz_metadata_va(image, range->baseMipLevel);

            radv_sdma_fill_memory(device, cs, va, 4 * level_count, all_layers);
         }
      }
   } else {
      const enum radv_meta_htile_preserve_flags preserve_flags = all_layers ? 0 : RADV_HTILE_DYNAMIC_ZRANGE_PRECISION;

      assert(radv_htile_enabled(image, range->baseMipLevel));

      radv_transfer_clear_htile(cmd_buffer, image, range, radv_get_htile_initial_value(device, image), preserve_flags);

      if (all_layers && src_layout != VK_IMAGE_LAYOUT_ZERO_INITIALIZED_EXT) {
         radv_sdma_init_ds_clear_metadata(device, cs, image, range);

         if (radv_tc_compat_htile_enabled(image, range->baseMipLevel) &&
             (range->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) &&
             radv_image_has_tc_compat_zrange_metadata(device, image)) {
            const uint64_t va = radv_get_tc_compat_zrange_va(image, range->baseMipLevel);

            radv_sdma_fill_memory(device, cs, va, 4 * level_count, 0);
         }
      }
   }
}

void
radv_transfer_decompress_depth_stencil(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                                       const VkImageSubresourceRange *range)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);

   /* Fallback to compute because HTILE decompression on SDMA isn't possible. */
   if (!radv_meta_gang_compute_begin(cmd_buffer))
      return;

   radv_decompress_depth_stencil(cmd_buffer, image, range, NULL);

   /* Wait on SDMA for the ACE decompression to finish before clearing HTILE metadata. */
   radv_meta_gang_compute_end(cmd_buffer);

   if (!radv_meta_decompress_needs_htile_clear(device, image, range->aspectMask, false))
      return;

   radv_transfer_clear_htile(cmd_buffer, image, range, radv_get_htile_initial_value(device, image),
                             RADV_HTILE_DYNAMIC_ZRANGE_PRECISION);
}

static void
radv_transfer_handle_depth_image_transition(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                                            const struct radv_image_transition *t, VkImageLayout src_layout,
                                            const VkImageSubresourceRange *range)
{
   if (t->init) {
      radv_transfer_init_depth_image_metadata(cmd_buffer, image, src_layout, range);
      return;
   }

   if (t->ds.htile_decompress)
      radv_transfer_decompress_depth_stencil(cmd_buffer, image, range);
}

static void
radv_transfer_retile_dcc(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image)
{
   /* Fallback to compute because retiling DCC on SDMA isn't possible. */
   if (!radv_meta_gang_compute_begin(cmd_buffer))
      return;

   radv_retile_dcc(cmd_buffer, image);

   radv_meta_gang_compute_end(cmd_buffer);
}

void
radv_transfer_decompress_dcc(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                             const VkImageSubresourceRange *range)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);

   /* Fallback to compute because DCC decompression on SDMA isn't possible. */
   if (!radv_meta_gang_compute_begin(cmd_buffer))
      return;

   radv_decompress_dcc(cmd_buffer, image, range);

   /* Wait on SDMA for the ACE decompression to finish before clearing DCC metadata. */
   radv_meta_gang_compute_end(cmd_buffer);

   radv_sdma_clear_dcc(device, cmd_buffer->cs, image, range, DCC_UNCOMPRESSED);
   radv_sdma_update_dcc_metadata(device, cmd_buffer->cs, image, range, false);
}

static void
radv_transfer_handle_color_image_transition(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                                            const struct radv_image_transition *t, VkImageLayout src_layout,
                                            VkImageLayout dst_layout, unsigned src_queue_mask, unsigned dst_queue_mask,
                                            const VkImageSubresourceRange *range)
{
   if (t->init) {
      radv_transfer_init_color_image_metadata(cmd_buffer, image, src_layout, dst_layout, src_queue_mask, dst_queue_mask,
                                              range);
      return;
   }

   /* FCE, FMASK decompress and FMASK color expand are graphics/compute only. DCC decompression and retiling aren't
    * possible on SDMA, they use the ACE gang.
    */
   if (t->color.dcc_decompress)
      radv_transfer_decompress_dcc(cmd_buffer, image, range);

   if (t->color.dcc_retile)
      radv_transfer_retile_dcc(cmd_buffer, image);
}

static void
radv_transfer_handle_image_transition(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                                      VkImageLayout src_layout, VkImageLayout dst_layout, uint32_t src_family_index,
                                      uint32_t dst_family_index, const VkImageSubresourceRange *range)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const enum radv_queue_family src_qf = vk_queue_to_radv(pdev, src_family_index);
   const enum radv_queue_family dst_qf = vk_queue_to_radv(pdev, dst_family_index);

   assert(cmd_buffer->qf == RADV_QUEUE_TRANSFER);

   if (image->exclusive && src_family_index != dst_family_index) {
      /* This is an acquire or a release operation and there will be a corresponding release/acquire. Ownership
       * transfers with graphics/compute are done on the other queue because it's more flexible.
       */
      assert(src_qf == cmd_buffer->qf || dst_qf == cmd_buffer->qf);

      if (src_qf == RADV_QUEUE_GENERAL || dst_qf == RADV_QUEUE_GENERAL || src_qf == RADV_QUEUE_COMPUTE ||
          dst_qf == RADV_QUEUE_COMPUTE)
         return;
   }

   const unsigned src_queue_mask = radv_transition_queue_family_mask(cmd_buffer, image, src_qf);
   const unsigned dst_queue_mask = radv_transition_queue_family_mask(cmd_buffer, image, dst_qf);

   if (src_layout == dst_layout && src_queue_mask == dst_queue_mask)
      return;

   const struct radv_image_transition t =
      radv_get_image_transition(device, image, src_layout, dst_layout, src_queue_mask, dst_queue_mask, range);

   radv_utrace_begin_image_transition(cmd_buffer);

   if (image->vk.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) {
      radv_transfer_handle_depth_image_transition(cmd_buffer, image, &t, src_layout, range);
   } else {
      radv_transfer_handle_color_image_transition(cmd_buffer, image, &t, src_layout, dst_layout, src_queue_mask,
                                                  dst_queue_mask, range);
   }

   radv_utrace_end_image_transition(cmd_buffer);
}

static void
radv_transfer_handle_image_transition_separate(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                                               VkImageLayout src_layout, VkImageLayout dst_layout,
                                               VkImageLayout src_stencil_layout, VkImageLayout dst_stencil_layout,
                                               uint32_t src_family_index, uint32_t dst_family_index,
                                               const VkImageSubresourceRange *range)
{
   struct radv_aspect_transition aspects[2];
   const uint32_t count =
      radv_split_image_transition(range, src_layout, dst_layout, src_stencil_layout, dst_stencil_layout, aspects);

   for (uint32_t i = 0; i < count; i++) {
      radv_transfer_handle_image_transition(cmd_buffer, image, aspects[i].src_layout, aspects[i].dst_layout,
                                            src_family_index, dst_family_index, &aspects[i].range);
   }
}

void
radv_transfer_barrier(struct radv_cmd_buffer *cmd_buffer, uint32_t dep_count, const VkDependencyInfo *dep_infos,
                      enum rgp_barrier_reason reason)
{
   const struct radv_device *device = radv_cmd_buffer_device(cmd_buffer);

   assert(cmd_buffer->qf == RADV_QUEUE_TRANSFER);

   radv_describe_barrier_start(cmd_buffer, reason);

   const struct radv_barrier_info info = radv_get_barrier_info(cmd_buffer, dep_count, dep_infos);

   cmd_buffer->state.flush_bits |= info.src_flush_bits;

   radv_gang_barrier(cmd_buffer, info.src_stage_mask, 0);

   bool inside_meta_op = cmd_buffer->state.meta.inside_meta_op;
   if (!inside_meta_op)
      radv_meta_begin(cmd_buffer);

   for (uint32_t dep_idx = 0; dep_idx < dep_count; dep_idx++) {
      const VkDependencyInfo *dep_info = &dep_infos[dep_idx];

      for (uint32_t i = 0; i < dep_info->imageMemoryBarrierCount; i++) {
         const VkImageMemoryBarrier2 *barrier = &dep_info->pImageMemoryBarriers[i];
         VK_FROM_HANDLE(radv_image, image, barrier->image);
         const struct radv_image_barrier_layouts l = radv_get_image_barrier_layouts(barrier);

         radv_transfer_handle_image_transition_separate(cmd_buffer, image, l.src_layout, l.dst_layout,
                                                        l.src_stencil_layout, l.dst_stencil_layout, l.src_qf_index,
                                                        l.dst_qf_index, &barrier->subresourceRange);
      }
   }

   if (!inside_meta_op)
      radv_meta_end(cmd_buffer);

   radv_gang_barrier(cmd_buffer, 0, info.dst_stage_mask);

   /* Wait for all pending work on ACE if necessary. */
   if (cmd_buffer->gang.cs && radv_flush_gang_follower_semaphore(cmd_buffer))
      radv_wait_gang_follower(cmd_buffer);

   /* SDMA NOP packet waits for all pending SDMA operations to complete.  Note that GFX9+ is
    * supposed to have RAW dependency tracking, but it's buggy so we can't rely on it for now.
    */
   radv_sdma_emit_nop(device, cmd_buffer->cs);

   cmd_buffer->state.flush_bits |= info.dst_flush_bits;

   radv_describe_barrier_end(cmd_buffer);
}
