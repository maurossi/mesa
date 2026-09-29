/*
 * Copyright 2026 Collabora Ltd.
 * Copyright 2026 Arm Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "nir_blit_helpers.h"

#include "pipe/p_context.h"
#include "pipe/p_screen.h"

#include "nir/nir_builder.h"
#include "nir/pipe_nir.h"

void *
nir_create_layered_clear_shader(struct pipe_context *pipe)
{
   const nir_shader_compiler_options *options =
      pipe->screen->nir_options[MESA_SHADER_GEOMETRY];

   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_GEOMETRY,
                                                  options,
                                                  "gs layered clear");

   nir_shader *nir = b.shader;
   nir->info.separate_shader = true;
   nir->info.gs.input_primitive = MESA_PRIM_TRIANGLES;
   nir->info.gs.output_primitive = MESA_PRIM_TRIANGLE_STRIP;
   nir->info.gs.vertices_in = 3;
   nir->info.gs.vertices_out = 3;
   nir->info.gs.invocations = 1;
   nir->info.gs.active_stream_mask = 1;

   const glsl_type *vec4 = glsl_vec4_type();
   const glsl_type *int_type = glsl_int_type();
   nir_variable *in_pos =
      nir_create_variable_with_location(b.shader, nir_var_shader_in,
                                        VARYING_SLOT_POS, vec4);
   nir_variable *in0 = nir_create_variable_with_location(b.shader, nir_var_shader_in,
                                                         VARYING_SLOT_VAR0, vec4);
   nir_variable *in1 = nir_create_variable_with_location(b.shader, nir_var_shader_in,
                                                         VARYING_SLOT_VAR1, int_type);

   /* Expand to arrays after creating the types. nir_create_variable_with_location()
    * doesn't like sized array types, but drivers expect sized arrays here. This is
    * usually done by set_geom_shader_input_array_size(), but we don't go through
    * that here.
    */
   const glsl_type *vec4_array = glsl_array_type(vec4, 3, 0);
   const glsl_type *int_array = glsl_array_type(int_type, 3, 0);
   in_pos->type = vec4_array;
   in0->type = vec4_array;
   in1->type = int_array;
   in1->data.interpolation = INTERP_MODE_FLAT;

   nir_variable *out_pos = nir_create_variable_with_location(b.shader, nir_var_shader_out,
                                                             VARYING_SLOT_POS, vec4);
   nir_variable *out0 = nir_create_variable_with_location(b.shader, nir_var_shader_out,
                                                          VARYING_SLOT_VAR0, vec4);
   nir_variable *out1 = nir_create_variable_with_location(b.shader, nir_var_shader_out,
                                                          VARYING_SLOT_LAYER, glsl_int_type());

   for (int i = 0; i < 3; ++i) {
      nir_deref_instr *in_pos_i =
         nir_build_deref_array_imm(&b, nir_build_deref_var(&b, in_pos), i);
      nir_copy_deref(&b, nir_build_deref_var(&b, out_pos), in_pos_i);
      nir_deref_instr *in0_i =
         nir_build_deref_array_imm(&b, nir_build_deref_var(&b, in0), i);
      nir_copy_deref(&b, nir_build_deref_var(&b, out0), in0_i);
      nir_deref_instr *in1_i =
         nir_build_deref_array_imm(&b, nir_build_deref_var(&b, in1), i);
      nir_copy_deref(&b, nir_build_deref_var(&b, out1), in1_i);

      nir_emit_vertex(&b, 0);
   }

   nir_end_primitive(&b, 0);
   nir_validate_shader(nir, "after creating layered clear shader");

   NIR_PASS(_, nir, nir_lower_var_copies);

   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   if (pipe->screen->finalize_nir)
      pipe->screen->finalize_nir(pipe->screen, b.shader, true);

   return pipe_shader_from_nir(pipe, b.shader);
}
