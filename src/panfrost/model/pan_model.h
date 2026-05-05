/*
 * Copyright (C) 2019 Collabora, Ltd.
 * Copyright (C) 2026 Arm Ltd.
 * SPDX-License-Identifier: MIT
 */

#ifndef PAN_MODEL_H
#define PAN_MODEL_H

#include <stdbool.h>
#include <stdint.h>

#include "util/macros.h"

/** Implementation-defined tiler features */
struct pan_tiler_features {
   /** Number of bytes per tiler bin */
   unsigned bin_size;

   /** Maximum number of levels that may be simultaneously enabled.
    * Invariant: bitcount(hierarchy_mask) <= max_levels */
   unsigned max_levels;
};

#define PAN_ID32_ARCH_MAJOR(x)    (((x) & BITFIELD_RANGE(28, 4)) >> 28)
#define PAN_ID32_ARCH_MINOR(x)    (((x) & BITFIELD_RANGE(24, 4)) >> 24)
#define PAN_ID32_ARCH_REV(x)      (((x) & BITFIELD_RANGE(20, 4)) >> 20)
#define PAN_ID32_PRODUCT_MAJOR(x) (((x) & BITFIELD_RANGE(16, 4)) >> 16)

#define PAN_ID32_VERSION_MAJOR(x)  (((x) & BITFIELD_RANGE(12, 4)) >> 12)
#define PAN_ID32_VERSION_MINOR(x)  (((x) & BITFIELD_RANGE(4, 8)) >> 4)
#define PAN_ID32_VERSION_STATUS(x) ((x) & BITFIELD_RANGE(0, 4))

#define PAN_ID64_32BIT_ARCH_MAJOR_COMPAT 0xFull
#define PAN_ID64_ARCH_MAJOR(x)     (((x) & BITFIELD64_RANGE(56, 8)) >> 56)
#define PAN_ID64_ARCH_MINOR(x)     (((x) & BITFIELD64_RANGE(48, 8)) >> 48)
#define PAN_ID64_ARCH_REV(x)       (((x) & BITFIELD64_RANGE(40, 8)) >> 40)
#define PAN_ID64_PRODUCT_MAJOR(x)  (((x) & BITFIELD64_RANGE(32, 8)) >> 32)
#define PAN_ID64_VERSION_MAJOR(x)  (((x) & BITFIELD64_RANGE(16, 8)) >> 16)
#define PAN_ID64_VERSION_MINOR(x)  (((x) & BITFIELD64_RANGE(8, 8)) >> 8)
#define PAN_ID64_VERSION_STATUS(x) ((x) & BITFIELD64_RANGE(0, 8))

/* GPU product id for Midgard */
#define MIDGARD_PROD_ID(x) (((x) & BITFIELD_RANGE(16, 16)) >> 16)

/* GPU product id since Bifrost. Assume 8 bits per field which ensures the
 * prod_id is always greater than Midgard's. */
#define PAN_PROD_ID(arch_major, arch_minor, prod_major)                        \
   (((arch_major) << 16) | ((arch_minor) << 8) | (prod_major))

/* Extract the arch major/minor from a bifrost product ID. */
#define PAN_PROD_ID_ARCH_MAJOR(prod_id) ((prod_id) >> 16)
#define PAN_PROD_ID_ARCH_MINOR(prod_id) (((prod_id) >> 8) & 0xff)

/* Mask to apply to a gpu_prod_id to only keep the arch version. */
#define PAN_PROD_ID_ARCH_MASK BITFIELD_RANGE(8, 16)

/* GPU revision (rXpY) */
#define PAN_REV(ver_major, ver_minor) (((ver_major) << 8) | ((ver_minor)))

struct pan_model {
   /* GPU product ID */
   uint32_t gpu_prod_id;

   /* GPU variant. */
   uint32_t gpu_variant;

   /* minimum core count */
   unsigned min_core_count;

   /* required GPU features. */
   uint32_t required_gpu_features;

   /* Marketing name for the GPU, used as the GL_RENDERER */
   const char *name;

   /* Set of associated performance counters */
   const char *performance_counters;

   /* Minimum GPU revision required for anisotropic filtering. ~0 and 0
    * means "no revisions support anisotropy" and "all revisions support
    * anistropy" respectively -- so checking for anisotropy is simply
    * comparing the reivsion.
    */
   uint32_t min_rev_anisotropic;

   struct {
      /* Default tilebuffer size in bytes for the model. */
      uint32_t color_size;

      /* Default tilebuffer depth size in bytes for the model. */
      uint32_t z_size;
   } tilebuffer;

   /* Maximum number of pixels, texels, and FMA ops, per clock per shader
    * core, or 0 if it can't be determined for the given GPU. */
   struct {
      uint32_t pixel;
      uint32_t texel;
      uint32_t varying;
      uint32_t cvt;
      uint32_t fma;
      uint32_t sfu;
   } rates;

   struct {
      /* The GPU lacks the capability for hierarchical tiling, without
       * an "Advanced Tiling Unit", instead requiring a single bin
       * size for the entire framebuffer be selected by the driver
       */
      bool no_hierarchical_tiling;
      bool max_4x_msaa;
   } quirks;
};

const struct pan_model *pan_get_model(uint64_t gpu_id, uint32_t gpu_variant,
                                      unsigned core_count, uint64_t gpu_features);

/* Returns the architecture version given a GPU ID, either from a table for
 * old-style Midgard versions or directly for new-style Bifrost/Valhall
 * versions */

static inline unsigned
pan_arch(uint64_t gpu_id)
{
   switch (MIDGARD_PROD_ID(gpu_id)) {
   case 0x600:
   case 0x620:
   case 0x720:
      return 4;
   case 0x750:
   case 0x820:
   case 0x830:
   case 0x860:
   case 0x880:
      return 5;
   default: {
      unsigned gpu_arch = PAN_ID32_ARCH_MAJOR(gpu_id);
      if (gpu_arch == PAN_ID64_32BIT_ARCH_MAJOR_COMPAT)
         return PAN_ID64_ARCH_MAJOR(gpu_id);
      else
         return gpu_arch;
   }
   }
}

static inline uint32_t
pan_prod_id(uint64_t gpu_id)
{
   unsigned arch = pan_arch(gpu_id);
   if (arch < 6)
      return MIDGARD_PROD_ID(gpu_id);
   else if (arch < 15)
      return PAN_PROD_ID(PAN_ID32_ARCH_MAJOR(gpu_id),
                         PAN_ID32_ARCH_MINOR(gpu_id),
                         PAN_ID32_PRODUCT_MAJOR(gpu_id));
   else
      return PAN_PROD_ID(PAN_ID64_ARCH_MAJOR(gpu_id),
                         PAN_ID64_ARCH_MINOR(gpu_id),
                         PAN_ID64_PRODUCT_MAJOR(gpu_id));
}

static inline uint32_t
pan_rev(uint64_t gpu_id)
{
   unsigned arch = pan_arch(gpu_id);
   if (arch < 15)
      return PAN_REV(PAN_ID32_VERSION_MAJOR(gpu_id),
                     PAN_ID32_VERSION_MINOR(gpu_id));
   else
      return PAN_REV(PAN_ID64_VERSION_MAJOR(gpu_id),
                     PAN_ID64_VERSION_MINOR(gpu_id));
}

static inline int
pan_model_device_name(char *buf, size_t size, const struct pan_model *model,
                      unsigned core_count, const char *suffix)
{
   return snprintf(buf, size, "%s MC%u%s", model->name, core_count, suffix);
}

#endif
