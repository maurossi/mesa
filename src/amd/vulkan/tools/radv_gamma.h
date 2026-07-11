/*
 * Copyright © 2026 Valve Corporation
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>
#include <stdlib.h>

#include "util/bitscan.h"

enum radv_gamma_chunk_type {
   radv_gamma_chunk_type_trace_info,
   radv_gamma_chunk_type_ray_history,
};

#define RADV_GAMMA_CHUNK_TYPE(type) (GAMMA_CHUNK_TYPE_DRIVER_BIT | radv_gamma_chunk_type_##type)

#pragma pack(push, 1)

struct radv_gamma_trace_info {
   uint64_t bvh8 : 1;
   uint64_t padding : 63;
};

struct radv_gamma_ray_history_header {
   uint64_t dispatch_count;
};

enum radv_gamma_dispatch_type {
   radv_gamma_dispatch_type_trace_rays,
   radv_gamma_dispatch_type_trace_rays_indirect,
   radv_gamma_dispatch_type_trace_rays_indirect2,
};

struct radv_gamma_dispatch_info {
   enum radv_gamma_dispatch_type type;
   uint32_t dimensions[3];
};

struct radv_ray_history_header {
   uint32_t offset;
   uint32_t wave_id;
   uint32_t dispatch_index;
   uint32_t submit_base_index;
};

enum radv_packed_token_type {
   radv_packed_token_trace_ray,
   radv_packed_token_iteration,
   radv_packed_token_accel_struct,
   radv_packed_token_trace_ray_hit,
   radv_packed_token_trace_ray_miss,
};

struct radv_packed_token_header {
   uint32_t dispatch_index : 16;
   uint32_t token_type : 4;
   uint32_t divergent_mask : 12;
   uint32_t wave_identifier : 31;
   uint32_t wave64 : 1;
};

struct radv_packed_trace_ray_token {
   uint32_t launch_index;

   uint32_t accel_struct_lo;
   uint32_t accel_struct_hi : 16;

   uint32_t flags : 16;

   uint32_t sbt_offset : 4;
   uint32_t sbt_stride : 4;
   uint32_t miss_index : 16;
   uint32_t cull_mask : 8;

   float origin[3];
   float tmin;
   float direction[3];
   float tmax;
};

struct radv_packed_trace_ray_end_token {
   uint32_t iteration_count : 16;
   uint32_t instance_count : 16;

   uint32_t ahit_count : 16;
   uint32_t isec_count : 16;

   uint32_t primitive_id;
   uint32_t geometry_id;

   uint32_t instance_id : 24;
   uint32_t hit_kind : 8;

   float t;
};

struct radv_packed_iteration_token {
   uint32_t node_id;
};

struct radv_packed_accel_struct_token {
   uint64_t accel_struct;
};

#pragma pack(pop)

struct radv_ray_history_parser {
   const struct radv_packed_token_header **wave_id_map;
};

static inline void
radv_ray_history_parser_init(struct radv_ray_history_parser *parser, const struct radv_ray_history_header *header)
{
   parser->wave_id_map = (const struct radv_packed_token_header **)calloc(
      header->wave_id, sizeof(const struct radv_packed_token_header *));
}

static inline void
radv_ray_history_parser_finish(struct radv_ray_history_parser *parser)
{
   free(parser->wave_id_map);
}

static inline uint64_t
radv_ray_history_token_get_exec_mask(const struct radv_packed_token_header *header)
{
   const uint32_t *data = (const uint32_t *)(header + 1);
   uint64_t exec_mask = data[0];
   if (header->wave64)
      exec_mask |= ((uint64_t)data[1] << 32);
   return exec_mask;
}

static inline uint32_t
radv_ray_history_token_get_launch_index(const struct radv_ray_history_parser *parser,
                                        const struct radv_packed_token_header *header, uint32_t invocation)
{
   const struct radv_packed_token_header *trace_ray_header = parser->wave_id_map[header->wave_identifier];
   static_assert(offsetof(struct radv_packed_trace_ray_token, launch_index) == 0, "");
   const uint32_t *data = (const uint32_t *)(trace_ray_header + 1);
   uint64_t exec_mask = data[0];
   if (trace_ray_header->wave64)
      exec_mask |= ((uint64_t)data[1] << 32);
   uint32_t packed_index = util_bitcount64(exec_mask & BITFIELD64_MASK(invocation));
   return data[packed_index + (trace_ray_header->wave64 ? 2 : 1)] & BITFIELD_MASK(31);
}

static inline uint32_t
radv_ray_history_token_get_invocation(const struct radv_ray_history_parser *parser,
                                      const struct radv_packed_token_header *header, uint32_t launch_index)
{
   const struct radv_packed_token_header *trace_ray_header = parser->wave_id_map[header->wave_identifier];
   const uint32_t *data = (const uint32_t *)(trace_ray_header + 1);
   uint64_t exec_mask = data[0];
   if (trace_ray_header->wave64)
      exec_mask |= ((uint64_t)data[1] << 32);

   data += (trace_ray_header->wave64 ? 2 : 1);

   uint32_t i = 0;
   u_foreach_bit64 (invocation, exec_mask) {
      if (data[i++] == launch_index)
         return invocation;
   }

   UNREACHABLE("Invalid ray history token");
}

static inline uint32_t
radv_ray_history_token_get_data_dword_count(enum radv_packed_token_type type)
{
   switch (type) {
   case radv_packed_token_trace_ray:
      return sizeof(struct radv_packed_trace_ray_token) / sizeof(uint32_t);
   case radv_packed_token_iteration:
      return sizeof(struct radv_packed_iteration_token) / sizeof(uint32_t);
   case radv_packed_token_accel_struct:
      return sizeof(struct radv_packed_accel_struct_token) / sizeof(uint32_t);
   case radv_packed_token_trace_ray_hit:
      return sizeof(struct radv_packed_trace_ray_end_token) / sizeof(uint32_t);
   case radv_packed_token_trace_ray_miss:
      return offsetof(struct radv_packed_trace_ray_end_token, primitive_id) / sizeof(uint32_t);
   }

   return 0;
}

static inline uint32_t
radv_ray_history_token_get_stride(const struct radv_packed_token_header *header, uint64_t exec_mask)
{
   uint32_t stride = sizeof(struct radv_packed_token_header) + sizeof(uint32_t);
   if (header->wave64)
      stride += sizeof(uint32_t);

   uint32_t divergent_dword_count = util_bitcount(header->divergent_mask);
   stride += divergent_dword_count * util_bitcount64(exec_mask) * sizeof(uint32_t);

   uint32_t dword_count = radv_ray_history_token_get_data_dword_count((enum radv_packed_token_type)header->token_type);
   stride += (dword_count - divergent_dword_count) * sizeof(uint32_t);

   return stride;
}

static inline void
radv_ray_history_token_get_data(const struct radv_packed_token_header *header, uint32_t invocation, void *data)
{
   const uint32_t *src_dwords = (const uint32_t *)(header + 1);

   uint64_t exec_mask = src_dwords[0];
   if (header->wave64)
      exec_mask |= ((uint64_t)src_dwords[1] << 32);
   uint32_t invocation_count = util_bitcount64(exec_mask);
   uint32_t packed_index = util_bitcount64(exec_mask & BITFIELD64_MASK(invocation));

   src_dwords += (header->wave64 ? 2 : 1);

   uint32_t *out_dwords = (uint32_t *)data;

   uint32_t dword_count = radv_ray_history_token_get_data_dword_count((enum radv_packed_token_type)header->token_type);
   for (uint32_t i = 0; i < dword_count; i++) {
      if (header->divergent_mask & BITFIELD_BIT(i)) {
         out_dwords[i] = src_dwords[packed_index];
         src_dwords += invocation_count;
      } else {
         out_dwords[i] = src_dwords[0];
         src_dwords++;
      }
   }
}

static inline uint64_t
radv_packed_trace_ray_token_get_accel_struct_addr(const struct radv_packed_trace_ray_token *token)
{
   uint64_t accel_struct_addr = ((uint64_t)token->accel_struct_hi << 32) | token->accel_struct_lo;
   /* Sign extend the address from 48 to 64 bits. */
   if (accel_struct_addr & BITFIELD64_BIT(47))
      accel_struct_addr |= BITFIELD64_RANGE(48, 16);
   return accel_struct_addr;
}
