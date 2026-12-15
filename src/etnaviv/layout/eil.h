/*
 * Copyright © 2026 Daniel Lang
 * Copyright © 2026 Igalia S.L.
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include "common/etna_core_info.h"
#include "hw/common_3d.xml.h"
#include "util/format/u_format.h"

#ifdef __cplusplus
extern "C" {
#endif

enum ENUM_PACKED eil_emulation {
   EIL_EMU_NONE,
   EIL_EMU_DEPTH32F,
   EIL_EMU_128BIT,
};

static_assert(sizeof(enum eil_emulation) == sizeof(uint8_t), "enum eil_emulation must be packed");

struct eil_format {
   enum pipe_format emulated; /* enum pipe_format the HW really sees */
   enum eil_emulation emulation;
   uint8_t vtx; /* FE_DATA_TYPE_* */
   enum etna_feature vtx_gate;
   uint8_t tex; /* TEXTURE_FORMAT_* */
   enum etna_feature tex_gate;
   uint8_t pe; /* PE_FORMAT_* */
   enum etna_feature pe_gate;
   uint8_t zs; /* VIVS_PE_DEPTH_CONFIG_DEPTH_FORMAT_* */
   enum etna_feature zs_gate;
   uint8_t ts; /* COMPRESSION_FORMAT_* */
   uint8_t rs; /* RS_FORMAT_ */
   enum etna_feature rs_gate;
   uint8_t blt; /* BLT_FORMAT_ */

   bool has_vtx    : 1;
   bool has_tex    : 1;
   bool has_pe     : 1;
   bool has_zs     : 1;
   bool has_ts     : 1;
   bool has_rs     : 1;
   bool has_blt    : 1;
   bool vtx_gated  : 1;
   bool tex_ext    : 1; /* TEXTURE_FORMAT_EXT_* space */
   bool tex_astc   : 1; /* TEXTURE_FORMAT_ASTC_* space */
   bool tex_gated  : 1;
   bool pe_rb_swap : 1;
   bool pe_gated   : 1;
   bool zs_gated   : 1;
   bool rs_gated   : 1;
};

extern const struct eil_format eil_format_table[PIPE_FORMAT_COUNT];

static inline const struct eil_format *
eil_get_format_entry(enum pipe_format fmt)
{
   assert(fmt >= 0 && fmt < PIPE_FORMAT_COUNT);
   return &eil_format_table[fmt];
}

static inline bool
eil_format_is_emulated_z32f(enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->emulation == EIL_EMU_DEPTH32F;
}

static inline bool
eil_format_is_emulated_128bit(enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->emulation == EIL_EMU_128BIT;
}

/*
 * If a format can't be handled by hardware directly,
 * the pipe_format used in emulation is returned.
 * Otherwise fmt is returned unmodified.
 */
static inline enum pipe_format
eil_format_emulated(enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->emulation != EIL_EMU_NONE ? f->emulated : fmt;
}

static inline bool
eil_gate_ok(const struct etna_core_info *info, bool gated, enum etna_feature gate)
{
   return !gated || etna_core_has_feature(info, gate);
}

static inline bool
eil_format_supports_sampling(const struct etna_core_info *info, enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->has_tex && eil_gate_ok(info, f->tex_gated, f->tex_gate);
}

static inline bool
eil_format_supports_vertex_fetch(const struct etna_core_info *info, enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->has_vtx && eil_gate_ok(info, f->vtx_gated, f->vtx_gate);
}

static inline bool
eil_format_supports_rendering(const struct etna_core_info *info, enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->has_pe && eil_gate_ok(info, f->pe_gated, f->pe_gate);
}

static inline bool
eil_format_supports_depth_stencil(const struct etna_core_info *info, enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->has_zs && eil_gate_ok(info, f->zs_gated, f->zs_gate);
}

static inline bool
eil_format_supports_rs(const struct etna_core_info *info, enum pipe_format fmt)
{
   const struct eil_format *f = eil_get_format_entry(fmt);
   return f->has_rs && eil_gate_ok(info, f->rs_gated, f->rs_gate);
}

#define EIL_MAX_MIP_LEVELS 14

#define EIL_TILING_BIT_TILE  (1 << 0)
#define EIL_TILING_BIT_SUPER (1 << 1)
#define EIL_TILING_BIT_MULTI (1 << 2)

enum eil_tiling {
   EIL_TILING_LINEAR = 0,
   EIL_TILING_TILED = EIL_TILING_BIT_TILE,
   EIL_TILING_SUPER_TILED = EIL_TILING_BIT_TILE | EIL_TILING_BIT_SUPER,
   EIL_TILING_MULTI_TILED = EIL_TILING_BIT_TILE | EIL_TILING_BIT_MULTI,
   EIL_TILING_MULTI_SUPER_TILED = EIL_TILING_BIT_TILE | EIL_TILING_BIT_SUPER | EIL_TILING_BIT_MULTI,
};

enum eil_usage {
   EIL_USAGE_RENDER_TARGET = (1 << 0),
   EIL_USAGE_DEPTH_STENCIL = (1 << 1),
   EIL_USAGE_SAMPLED = (1 << 2),
   EIL_USAGE_SCANOUT = (1 << 3),
   EIL_USAGE_LINEAR = (1 << 4),
   EIL_USAGE_BLENDABLE = (1 << 5),
};

struct eil_layout_init_info {
   uint32_t width_px;
   uint32_t height_px;
   uint32_t depth_px;
   uint32_t array_size;
   uint8_t levels;
   uint8_t samples;
   enum pipe_format format;
   enum eil_usage usage;
   enum eil_tiling tiling;

   /* An import is laid out in its own format, also if EIL emulates it. */
   bool is_import;

   /* Stride of level 0 of an imported image */
   uint32_t row_stride_B;
};

struct eil_layout {
   uint8_t halign; /* TEXTURE_HALIGN_* */

   uint64_t size_B;

   uint64_t level_offsets_B[EIL_MAX_MIP_LEVELS];

   /* Size of one depth slice of a level, with all array layers */
   uint64_t level_sizes_B[EIL_MAX_MIP_LEVELS];

   /* Distance between two array layers of a level. For an emulated 128 bit
    * format it covers one of the two 64 bit halves.
    */
   uint64_t layer_strides_B[EIL_MAX_MIP_LEVELS];

   uint32_t row_strides_B[EIL_MAX_MIP_LEVELS];

   uint32_t padded_widths_sa[EIL_MAX_MIP_LEVELS];
   uint32_t padded_heights_sa[EIL_MAX_MIP_LEVELS];
};

static inline bool
eil_format_hw_tileable(const struct etna_core_info *info, enum pipe_format format)
{
   if (etna_core_has_feature(info, ETNA_FEATURE_BLT_ENGINE))
      return true;

   /* RS can only tile 16bpp or 32bpp formats */
   const unsigned blocksize = util_format_get_blocksize(format);

   return blocksize == 2 || blocksize == 4;
}

static inline bool
eil_pe_multitiled(const struct etna_core_info *info)
{
   return info->gpu.pixel_pipes > 1 && !etna_core_has_feature(info, ETNA_FEATURE_SINGLE_BUFFER);
}

enum eil_tiling eil_select_tiling(const struct etna_core_info *info, enum pipe_format format,
                                  unsigned samples, enum eil_usage usage);

uint64_t eil_select_modifier(const struct etna_core_info *info, enum pipe_format format,
                             const uint64_t *modifiers, unsigned count, bool shared_ts);

bool eil_layout_init(const struct etna_core_info *info, struct eil_layout *layout,
                     const struct eil_layout_init_info *init);

struct eil_ts_layout_init_info {
   enum eil_tiling tiling;
   uint8_t samples;

   /* Of level 0 of the image */
   uint32_t row_stride_B;
   uint64_t layer_stride_B;

   /* A modifier with tile status fixes the mode */
   uint64_t modifier;

   bool compression;
};

struct eil_ts_layout {
   uint64_t size_B;
   uint8_t mode; /* TS_MODE_* */
};

static inline unsigned
eil_ts_bits_per_tile(const struct etna_core_info *info)
{
   if (!etna_core_has_feature(info, ETNA_FEATURE_2BITPERTILE) ||
       etna_core_has_feature(info, ETNA_FEATURE_CACHE128B256BPERLINE))
      return 4;

   return 2;
}

/* Size in bytes of the image data that one tile status entry covers. */
static inline unsigned
eil_ts_tile_size_B(const struct etna_core_info *info, uint8_t ts_mode /* TS_MODE_* */, bool is_msaa)
{
   if (!etna_core_has_feature(info, ETNA_FEATURE_CACHE128B256BPERLINE)) {
      if (etna_core_has_feature(info, ETNA_FEATURE_SMALL_MSAA) && is_msaa)
         return 256;
      return 64;
   }

   if (ts_mode == TS_MODE_256B)
      return 256;

   return 128;
}

void eil_ts_layout_init(const struct etna_core_info *info, struct eil_ts_layout *ts,
                        const struct eil_ts_layout_init_info *init);

#ifdef __cplusplus
}
#endif
