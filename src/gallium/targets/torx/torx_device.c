/*
 * Copyright (c) 2025 Tomeu Vizoso <tomeu@tomeuvizoso.net>
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "pipe/p_state.h"
#include "util/build_id.h"
#include "util/hex.h"

#include "torx_device.h"

const char *
torx_build_id(void)
{
#if HAVE_BUILD_ID
   static char build_id[BUILD_ID_EXPECTED_HASH_LENGTH * 2 + 1];
   const struct build_id_note *note =
      build_id_find_nhdr_for_addr(torx_build_id);

   if (note && build_id_length(note) == BUILD_ID_EXPECTED_HASH_LENGTH)
      mesa_bytes_to_hex(build_id, build_id_data(note),
                        BUILD_ID_EXPECTED_HASH_LENGTH);

   return build_id;
#else
   return "";
#endif
}

/* Layout of the structs the Python ctypes mirror in gallium.py depends
 * on. The entries must stay in the same order as the mirror's expected
 * list; gallium.py compares them at import so a drifted mirror fails
 * loudly instead of corrupting operation structs silently. */
const uint32_t *
torx_abi_layout(unsigned *count)
{
   static const uint32_t layout[] = {
      sizeof(struct pipe_tensor),
      offsetof(struct pipe_tensor, data),
      offsetof(struct pipe_tensor, index),
      offsetof(struct pipe_tensor, dims),
      offsetof(struct pipe_tensor, rank),
      offsetof(struct pipe_tensor, scale),
      offsetof(struct pipe_tensor, scales),
      offsetof(struct pipe_tensor, zero_point),
      offsetof(struct pipe_tensor, zero_points),
      offsetof(struct pipe_tensor, is_signed),
      offsetof(struct pipe_tensor, is_constant),
      offsetof(struct pipe_tensor, is_external_output),
      offsetof(struct pipe_tensor, type_size),
      sizeof(struct pipe_ml_operation),
      offsetof(struct pipe_ml_operation, type),
      offsetof(struct pipe_ml_operation, input_tensors),
      offsetof(struct pipe_ml_operation, input_count),
      offsetof(struct pipe_ml_operation, output_tensors),
      offsetof(struct pipe_ml_operation, output_count),
      offsetof(struct pipe_ml_operation, conv.weight_tensor),
      offsetof(struct pipe_ml_operation, conv.bias_tensor),
      offsetof(struct pipe_ml_operation, conv.stride_x),
      offsetof(struct pipe_ml_operation, conv.stride_y),
      offsetof(struct pipe_ml_operation, conv.padding_top),
      offsetof(struct pipe_ml_operation, conv.padding_bottom),
      offsetof(struct pipe_ml_operation, conv.padding_left),
      offsetof(struct pipe_ml_operation, conv.padding_right),
      offsetof(struct pipe_ml_operation, conv.pointwise),
      offsetof(struct pipe_ml_operation, conv.depthwise),
      offsetof(struct pipe_ml_operation, conv.activation_min),
      offsetof(struct pipe_ml_operation, conv.activation_max),
      offsetof(struct pipe_ml_operation, conv.relu),
      offsetof(struct pipe_ml_operation, conv.dilation_width_factor),
      offsetof(struct pipe_ml_operation, conv.dilation_height_factor),
      offsetof(struct pipe_ml_operation, pooling.type),
      offsetof(struct pipe_ml_operation, pooling.stride_x),
      offsetof(struct pipe_ml_operation, pooling.stride_y),
      offsetof(struct pipe_ml_operation, pooling.filter_width),
      offsetof(struct pipe_ml_operation, pooling.filter_height),
      offsetof(struct pipe_ml_operation, pooling.padding_top),
      offsetof(struct pipe_ml_operation, pooling.padding_bottom),
      offsetof(struct pipe_ml_operation, pooling.padding_left),
      offsetof(struct pipe_ml_operation, pooling.padding_right),
      offsetof(struct pipe_ml_operation, pad.before_x),
      offsetof(struct pipe_ml_operation, pad.after_x),
      offsetof(struct pipe_ml_operation, pad.before_y),
      offsetof(struct pipe_ml_operation, pad.after_y),
      offsetof(struct pipe_ml_operation, pad.before_z),
      offsetof(struct pipe_ml_operation, pad.after_z),
      offsetof(struct pipe_ml_operation, pad.raw_zero),
      offsetof(struct pipe_ml_operation, fcon.weight_tensor),
      offsetof(struct pipe_ml_operation, fcon.bias_tensor),
      offsetof(struct pipe_ml_operation, fcon.relu),
      offsetof(struct pipe_ml_operation, add.relu),
      offsetof(struct pipe_ml_operation, batch_matmul.adj_x),
      offsetof(struct pipe_ml_operation, batch_matmul.adj_y),
      offsetof(struct pipe_ml_operation, conc.axis),
      offsetof(struct pipe_ml_operation, split.axis),
      offsetof(struct pipe_ml_operation, reshape.shape),
      offsetof(struct pipe_ml_operation, transpose.perm),
      offsetof(struct pipe_ml_operation, resize_bilinear.align_corners),
      offsetof(struct pipe_ml_operation, resize_bilinear.half_pixel_centers),
      offsetof(struct pipe_ml_operation, argmax.axis),
      offsetof(struct pipe_ml_operation, space_batch.block_y),
      offsetof(struct pipe_ml_operation, space_batch.block_x),
      offsetof(struct pipe_ml_operation, space_batch.before_y),
      offsetof(struct pipe_ml_operation, space_batch.after_y),
      offsetof(struct pipe_ml_operation, space_batch.before_x),
      offsetof(struct pipe_ml_operation, space_batch.after_x),
      offsetof(struct pipe_ml_operation, slice.begin),
      offsetof(struct pipe_ml_operation, slice.end),
      offsetof(struct pipe_ml_operation, slice.strides),
      offsetof(struct pipe_ml_operation, leakyrelu.alpha),
      offsetof(struct pipe_ml_operation, softmax.beta),
      offsetof(struct pipe_ml_operation, mean.axes),
      offsetof(struct pipe_ml_operation, sum.axes),
      offsetof(struct pipe_ml_operation, reduce_max.axes),
      sizeof(struct pipe_ml_subgraph),
      offsetof(struct pipe_ml_subgraph, device),
      sizeof(struct pipe_ml_device),
      offsetof(struct pipe_ml_device, id),
      offsetof(struct pipe_ml_device, ml_operation_supported),
      offsetof(struct pipe_ml_device, ml_subgraph_create),
      offsetof(struct pipe_ml_device, ml_subgraph_serialize),
      offsetof(struct pipe_ml_device, ml_subgraph_destroy),
      offsetof(struct pipe_ml_device, ml_device_destroy),
      PIPE_ML_OPERATION_TYPE_ADD,
      PIPE_ML_OPERATION_TYPE_CONVOLUTION,
      PIPE_ML_OPERATION_TYPE_POOLING,
      PIPE_ML_OPERATION_TYPE_CONCATENATION,
      PIPE_ML_OPERATION_TYPE_PACK,
      PIPE_ML_OPERATION_TYPE_SPLIT,
      PIPE_ML_OPERATION_TYPE_UNPACK,
      PIPE_ML_OPERATION_TYPE_PAD,
      PIPE_ML_OPERATION_TYPE_SCATTER_ND,
      PIPE_ML_OPERATION_TYPE_FULLY_CONNECTED,
      PIPE_ML_OPERATION_TYPE_BATCH_MATMUL,
      PIPE_ML_OPERATION_TYPE_RESHAPE,
      PIPE_ML_OPERATION_TYPE_RELU,
      PIPE_ML_OPERATION_TYPE_ABSOLUTE,
      PIPE_ML_OPERATION_TYPE_LOGISTIC,
      PIPE_ML_OPERATION_TYPE_TANH,
      PIPE_ML_OPERATION_TYPE_RSQRT,
      PIPE_ML_OPERATION_TYPE_HSWISH,
      PIPE_ML_OPERATION_TYPE_SUBTRACT,
      PIPE_ML_OPERATION_TYPE_TRANSPOSE,
      PIPE_ML_OPERATION_TYPE_STRIDED_SLICE,
      PIPE_ML_OPERATION_TYPE_RESIZE,
      PIPE_ML_OPERATION_TYPE_RESIZE_BILINEAR,
      PIPE_ML_OPERATION_TYPE_ARGMAX,
      PIPE_ML_OPERATION_TYPE_SPACE_TO_BATCH,
      PIPE_ML_OPERATION_TYPE_BATCH_TO_SPACE,
      PIPE_ML_OPERATION_TYPE_MUL,
      PIPE_ML_OPERATION_TYPE_LEAKY_RELU,
      PIPE_ML_OPERATION_TYPE_QUANTIZE,
      PIPE_ML_OPERATION_TYPE_MAXIMUM,
      PIPE_ML_OPERATION_TYPE_MINIMUM,
      PIPE_ML_OPERATION_TYPE_SOFTMAX,
      PIPE_ML_OPERATION_TYPE_MEAN,
      PIPE_ML_OPERATION_TYPE_EXP,
      PIPE_ML_OPERATION_TYPE_SUM,
      PIPE_ML_OPERATION_TYPE_REDUCE_MAX,
      PIPE_ML_OPERATION_TYPE_DIV,
      PIPE_ML_OPERATION_TYPE_LOG,
      PIPE_ML_POOLING_TYPE_AVG,
      PIPE_ML_POOLING_TYPE_MAX,
   };

   *count = ARRAY_SIZE(layout);
   return layout;
}

#ifdef GALLIUM_ETHOSU
#include "ethosu/ethosu_public.h"
#endif

struct ml_driver_descriptor {
   const char *driver_name;
   struct pipe_ml_device *(*create_device)(const char *spec);
};

static const struct ml_driver_descriptor driver_descriptors[] = {
#ifdef GALLIUM_ETHOSU
   {.driver_name = "ethosu", .create_device = ethosu_ml_device_create},
#endif
};

const struct pipe_ml_device *
torx_device_probe(void)
{
   const char *env = getenv("MESA_ML_DEVICE"); /* DRIVER-GEN-MACS-SRAM, eg. "ethosu-65-256-98304" */
   char *driver_name = NULL;
   const char *spec = NULL;
   const struct ml_driver_descriptor *dd = NULL;
   struct pipe_ml_device *ml_device = NULL;

   if (env == NULL)
      return NULL;

   spec = strchr(env, '-');
   if (!spec)
      return NULL;

   size_t len = spec - env;
   driver_name = strndup(env, len);
   spec++; // skip '-'

   if (driver_name) {
      for (int i = 0; i < ARRAY_SIZE(driver_descriptors); i++) {
         if (strcmp(driver_descriptors[i].driver_name, driver_name) == 0) {
            dd = &driver_descriptors[i];

            ml_device = dd->create_device(spec);
            if (ml_device == NULL) {
               fprintf(stderr, "Failed to create ML device for spec '%s' using driver '%s'\n", spec, driver_name);
               free(driver_name);
               return NULL;
            }

            ml_device->id = env;
            break;
         }
      }
   }

   free(driver_name);

   return ml_device;
}
