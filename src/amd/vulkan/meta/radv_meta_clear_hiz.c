/*
 * Copyright © 2025 Valve Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#include "nir/radv_meta_nir.h"
#include "radv_entrypoints.h"
#include "radv_meta.h"

static void
radv_compute_clear_hiz(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                       const VkImageSubresourceRange *range, uint32_t value)
{
   const struct radv_meta_cs_blit_info info = {
      /* Other fields are unused by HiZ clears. */
      .dst_image = image,
   };

   struct radv_meta_cs_blit_region region = {
      .dst_offset.z = range->baseArrayLayer,
      .dst_extent.z = vk_image_subresource_layer_count(&image->vk, range),
   };

   for (uint32_t l = 0; l < vk_image_subresource_level_count(&image->vk, range); l++) {
      /* Other fields are unused by HiZ clears. */
      region.dst_level = range->baseMipLevel + l;

      /* This must be the full extent of the Z image, not the HiZ image. */
      region.dst_extent.x = u_minify(image->vk.extent.width, region.dst_level);
      region.dst_extent.y = u_minify(image->vk.extent.height, region.dst_level);

      radv_meta_cs_clear_gfx12_hiz(cmd_buffer, &info, &region, &value);
   }
}

uint32_t
radv_clear_hiz(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image, const VkImageSubresourceRange *range,
               uint32_t value)
{
   assert(cmd_buffer->qf == RADV_QUEUE_GENERAL || cmd_buffer->qf == RADV_QUEUE_COMPUTE);

   radv_compute_clear_hiz(cmd_buffer, image, range, value);

   return AC_BARRIER_SYNC_CS | radv_src_access_flush(cmd_buffer, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                                     VK_ACCESS_2_SHADER_WRITE_BIT, 0, image, range);
}

void
radv_expand_hiz_range(struct radv_cmd_buffer *cmd_buffer, struct radv_image *image,
                      const VkImageSubresourceRange *subresourceRange)
{
   struct radv_barrier_data barrier = {0};

   barrier.layout_transitions.htile_hiz_range_expand = 1;
   radv_describe_layout_transition(cmd_buffer, &barrier);

   cmd_buffer->state.flush_bits |=
      radv_clear_hiz(cmd_buffer, image, subresourceRange, radv_gfx12_get_hiz_initial_value());
}
