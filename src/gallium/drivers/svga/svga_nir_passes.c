/*
 * Copyright (c) 2026 Broadcom. All Rights Reserved.
 * The term “Broadcom” refers to Broadcom Inc.
 * and/or its subsidiaries.
 * SPDX-License-Identifier: MIT
 */

#include "svga_nir_passes.h"

#include <assert.h>
#include <string.h>

#include "util/macros.h"
#include "util/bitset.h"
#include "util/bitscan.h"
#include "util/u_memory.h"
#include "svga_context.h"
#include "svga_debug.h"
#include "svga_shader.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_builtin_builder.h"
#include "compiler/nir/nir_legacy.h"
#include "compiler/glsl_types.h"
#include "nir/nir_to_tgsi.h"

/**
 * Filter for nir_opt_load_store_vectorize(), adapted from nir_to_tgsi's
 * ntt_should_vectorize_io(). The "no wrapping off the end of a register"
 * constraint applies to VGPU10 just as much as it does to TGSI -- both are
 * vec4-register-based ISAs.
 */
static bool
svga_nir_should_vectorize_io(unsigned align_mul, unsigned align_offset,
                             unsigned bit_size, unsigned num_components,
                             int64_t hole_size,
                             nir_intrinsic_instr *low,
                             nir_intrinsic_instr *high,
                             void *data)
{
   const uint32_t align = nir_combined_align(align_mul, align_offset);

   if (bit_size != 32 || hole_size > 0 ||
       !nir_num_components_valid(num_components))
      return false;

   /* Our offset alignment should always be at least 4 bytes */
   if (align < 4)
      return false;

   /* No wrapping off the end of a vec4 register. */
   unsigned worst_start_component = align == 4 ? 3 : align / 4;
   if (worst_start_component + num_components > 4)
      return false;

   return true;
}


/**
 * Callback for nir_opt_vectorize(), adapted from nir_to_tgsi's
 * ntt_should_vectorize_instr(). 64-bit ALU ops are scalarized by
 * svga_nir_scalarize_cb() because the backend handles one double per
 * instruction; don't let the optimization loop merge them back into
 * vectors (a dvec3 op, for one, doesn't fit in a register).
 */
static uint8_t
svga_nir_should_vectorize_instr(const nir_instr *instr, const void *data)
{
   if (instr->type != nir_instr_type_alu)
      return 0;

   const nir_alu_instr *alu = nir_instr_as_alu(instr);

   if (alu->def.bit_size == 64 || nir_src_bit_size(alu->src[0].src) == 64)
      return 1;

   return 4;
}


/**
 * NIR optimization loop, mirroring nir_to_tgsi's ntt_optimize_nir() --
 * VGPU10, like TGSI, needs NIR flattened to a non-SSA register form, so it
 * needs the same shape of optimization pass first.
 */
void
svga_nir_optimize(struct nir_shader *nir, struct pipe_screen *screen)
{
   bool progress;
   unsigned control_flow_depth =
      screen->shader_caps[nir->info.stage].max_control_flow_depth;

   do {
      progress = false;

      NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
      NIR_PASS(progress, nir, nir_split_64bit_vec3_and_vec4);

      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
      NIR_PASS(progress, nir, nir_opt_remove_phis);

      nir_opt_peephole_select_options peephole_discard_options = {
         .limit = 0,
         .discard_ok = true,
      };
      NIR_PASS(progress, nir, nir_opt_peephole_select,
               &peephole_discard_options);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_cse);
      NIR_PASS(progress, nir, nir_opt_find_array_copies);
      NIR_PASS(progress, nir, nir_opt_copy_prop_vars);
      NIR_PASS(progress, nir, nir_opt_dead_write_vars);

      NIR_PASS(progress, nir, nir_opt_if, nir_opt_if_optimize_phi_true_false);

      nir_opt_peephole_select_options peephole_select_options = {
         .limit = control_flow_depth == 0 ? ~0u : 8,
         .indirect_load_ok = true,
         .expensive_alu_ok = true,
      };
      NIR_PASS(progress, nir, nir_opt_peephole_select,
               &peephole_select_options);
      NIR_PASS(progress, nir, nir_opt_algebraic);
      NIR_PASS(progress, nir, nir_opt_constant_folding);

      nir_load_store_vectorize_options vectorize_opts = {
         .modes = nir_var_mem_ubo,
         .callback = svga_nir_should_vectorize_io,
         .robust_modes = 0,
      };
      NIR_PASS(progress, nir, nir_opt_load_store_vectorize, &vectorize_opts);
      NIR_PASS(progress, nir, nir_opt_shrink_stores, true);
      NIR_PASS(progress, nir, nir_opt_shrink_vectors, false);
      NIR_PASS(progress, nir, nir_opt_loop);
      NIR_PASS(progress, nir, nir_opt_vectorize,
               svga_nir_should_vectorize_instr, NULL);
      NIR_PASS(progress, nir, nir_opt_undef);
      NIR_PASS(progress, nir, nir_opt_loop_unroll);

      /* Try to fold addressing math into ubo_vec4's base to avoid
       * load_consts and ALU ops for it.
       */
      nir_opt_offsets_options offset_options = {
         .ubo_vec4_max = ~0,
         .shared_max = 0,
         .uniform_max = 0,
         .buffer_max = 0,
      };
      NIR_PASS(progress, nir, nir_opt_offsets, &offset_options);
   } while (progress);

   NIR_PASS(_, nir, nir_lower_var_copies);
}


/**
 * Callback for nir_lower_alu_to_scalar(), adapted from nir_to_tgsi's
 * ntt_scalarize_cb(). Only forces scalarization for vector boolean-reduction
 * ops and anything touching 64-bit values -- VGPU10, like TGSI, natively
 * supports vector ALU ops, so there's no need to scalarize everything.
 */
bool
svga_nir_scalarize_cb(const nir_instr *instr, const void *data)
{
   const nir_alu_instr *alu = nir_instr_as_alu(instr);

   switch (alu->op) {
   case nir_op_ball_fequal2:
   case nir_op_ball_fequal3:
   case nir_op_ball_fequal4:
   case nir_op_bany_fnequal2:
   case nir_op_bany_fnequal3:
   case nir_op_bany_fnequal4:
   case nir_op_ball_iequal2:
   case nir_op_ball_iequal3:
   case nir_op_ball_iequal4:
   case nir_op_bany_inequal2:
   case nir_op_bany_inequal3:
   case nir_op_bany_inequal4:
      return true;
   default:
      break;
   }

   return (alu->def.bit_size == 64 ||
           nir_src_bit_size(alu->src[0].src) == 64);
}


/**
 * Mirrors nir_to_tgsi's ntt_no_indirects_mask(): which variable modes need
 * their indirect derefs lowered away, based on the compiler options
 * (inputs/outputs) and the device's indirect-temp-addressing cap.
 */
nir_variable_mode
svga_nir_no_indirects_mask(struct nir_shader *nir, struct pipe_screen *screen)
{
   unsigned pipe_stage = nir->info.stage;
   unsigned indirect_mask = 0;

   if (!(nir->options->support_indirect_inputs & BITFIELD_BIT(pipe_stage)))
      indirect_mask |= nir_var_shader_in;

   if (!(nir->options->support_indirect_outputs & BITFIELD_BIT(pipe_stage)))
      indirect_mask |= nir_var_shader_out;

   if (!screen->shader_caps[pipe_stage].indirect_temp_addr)
      indirect_mask |= nir_var_function_temp;

   return indirect_mask;
}


/**
 * Ported from nir_to_tgsi's ntt_lower_atomic_pre_dec*(). Neither TGSI nor
 * VGPU10 hardware has an atomic-counter pre-decrement instruction, so GL's
 * pre-dec semantics get rewritten as post-dec plus a software adjustment
 * of the returned (old) value.
 */
static bool
svga_nir_lower_atomic_pre_dec_filter(const nir_instr *instr, const void *data)
{
   return (instr->type == nir_instr_type_intrinsic &&
           nir_instr_as_intrinsic(instr)->intrinsic ==
              nir_intrinsic_atomic_counter_pre_dec);
}

static nir_def *
svga_nir_lower_atomic_pre_dec_lower(nir_builder *b, nir_instr *instr,
                                    void *data)
{
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

   nir_def *old_result = &intr->def;
   intr->intrinsic = nir_intrinsic_atomic_counter_post_dec;

   return nir_iadd_imm(b, old_result, -1);
}

bool
svga_nir_lower_atomic_pre_dec(nir_shader *nir)
{
   return nir_shader_lower_instructions(nir,
                                        svga_nir_lower_atomic_pre_dec_filter,
                                        svga_nir_lower_atomic_pre_dec_lower,
                                        NULL);
}


/**
 * Ported from nir_to_tgsi's nir_lower_primid_sysval_to_input*(). Represents
 * gl_PrimitiveID as a regular GS input rather than a system value -- this
 * matches the convention glsl-to-tgsi used (GS PrimitiveID as an input, not
 * TCS/TES), which downstream code has come to depend on; VGPU10 gets the
 * same treatment for consistency.
 */
static bool
svga_nir_lower_primid_sysval_to_input_filter(const nir_instr *instr,
                                             const void *data)
{
   return (instr->type == nir_instr_type_intrinsic &&
           nir_instr_as_intrinsic(instr)->intrinsic ==
              nir_intrinsic_load_primitive_id);
}

static nir_def *
svga_nir_lower_primid_sysval_to_input_lower(nir_builder *b, nir_instr *instr,
                                            void *data)
{
   nir_variable *var =
      nir_get_variable_with_location(b->shader, nir_var_shader_in,
                                     VARYING_SLOT_PRIMITIVE_ID,
                                     glsl_uint_type());

   return nir_load_input(b, 1, 32, nir_imm_int(b, 0),
                         .base = var->data.driver_location,
                         .io_semantics.location = var->data.location);
}

bool
svga_nir_lower_primid_sysval_to_input(nir_shader *nir)
{
   bool progress = nir_shader_lower_instructions(
      nir, svga_nir_lower_primid_sysval_to_input_filter,
      svga_nir_lower_primid_sysval_to_input_lower, NULL);

   /* The translator still reads it from the device's primitive id
    * register, which is declared for the system values read.
    */
   if (progress) {
      BITSET_SET(nir->info.system_values_read, SYSTEM_VALUE_PRIMITIVE_ID);
   }

   return progress;
}


/**
 * Rewrites the position written by the last vertex-processing stage to
 * match the VGPU10 viewport convention:
 *
 *    q = p * scale + p.w * translate
 *
 * The scale and translate are two consecutive vec4s in constant buffer 0,
 * at the index the driver reserved for them. The driver sets scale.w to
 * 1.0, so w works out as p.w * translate.w + p.w.
 *
 * Doing this here rather than in the backend keeps prescale out of the
 * translator entirely -- it only ever sees ordinary arithmetic and a
 * constant buffer read.
 */
static bool
svga_nir_lower_vertex_prescale_instr(nir_builder *b,
                                     nir_intrinsic_instr *intr,
                                     void *data)
{
   unsigned index = *(const unsigned *) data;

   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);

   /* The copy for stream out, see svga_nir_lower_position_shadow(), is
    * the position before this adjustment and is marked no_varying.
    */
   if (sem.location != VARYING_SLOT_POS || sem.no_varying)
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *pos = intr->src[0].ssa;
   nir_def *buffer = nir_imm_int(b, 0);
   nir_def *scale = nir_load_ubo_vec4(b, 4, 32, buffer,
                                      nir_imm_int(b, index));
   nir_def *translate = nir_load_ubo_vec4(b, 4, 32, buffer,
                                          nir_imm_int(b, index + 1));

   /* p.w is scalar here; nir_builder broadcasts it across the ffma. */
   nir_def *adjusted = nir_ffma(b, nir_channel(b, pos, 3), translate,
                                nir_fmul(b, pos, scale));

   nir_src_rewrite(&intr->src[0], adjusted);

   return true;
}


/**
 * The scale or translate (offset 0 or 1) of the prescale pair of the
 * given viewport: pair i is at prescale_index + 2 * i. A viewport index
 * beyond the last pair takes the first one.
 */
static nir_def *
load_viewport_prescale(nir_builder *b, nir_def *viewport,
                       unsigned prescale_index, unsigned num_prescale,
                       unsigned offset)
{
   nir_def *buffer = nir_imm_int(b, 0);
   nir_def *value = nir_load_ubo_vec4(b, 4, 32, buffer,
                                      nir_imm_int(b, prescale_index + offset));

   for (unsigned i = 1; i < num_prescale; i++) {
      nir_def *pair =
         nir_load_ubo_vec4(b, 4, 32, buffer,
                           nir_imm_int(b, prescale_index + 2 * i + offset));
      value = nir_bcsel(b, nir_ieq_imm(b, viewport, i), pair, value);
   }

   return value;
}


/**
 * A geometry shader that writes gl_ViewportIndex has a prescale pair for
 * each of num_prescale viewports (svga_get_extra_gs_constants()), and
 * each vertex takes the pair of the viewport it is emitted to.
 *
 * The viewport index may be written after the position, so the position
 * is adjusted when the vertex is emitted, not when it is stored: the
 * position stores go to a temporary, the viewport index stores are
 * copied to another, and the adjusted position is stored before each
 * emit_vertex of stream 0, the one the position belongs to. The copy for
 * stream out, see svga_nir_lower_position_shadow(), stays as it was.
 */
static bool
lower_gs_viewport_prescale(nir_shader *nir, unsigned prescale_index,
                           unsigned num_prescale)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_intrinsic_instr *pos_store = NULL;

   /* The position store the adjusted ones are made after. */
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;

         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_store_output)
            continue;

         nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
         if (sem.location == VARYING_SLOT_POS && !sem.no_varying) {
            pos_store = intr;
            break;
         }
      }
      if (pos_store)
         break;
   }

   if (!pos_store)
      return nir_no_progress(impl);

   const unsigned pos_base = nir_intrinsic_base(pos_store);
   const nir_io_semantics pos_sem = nir_intrinsic_io_semantics(pos_store);
   const nir_alu_type pos_type = nir_intrinsic_src_type(pos_store);

   nir_variable *pos_var =
      nir_local_variable_create(impl, glsl_vec4_type(), "svga_pos");
   nir_variable *viewport_var =
      nir_local_variable_create(impl, glsl_uint_type(), "svga_viewport");

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_store_var(&b, pos_var, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), 0xf);
   nir_store_var(&b, viewport_var, nir_imm_int(&b, 0), 0x1);

   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;

         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

         if (intr->intrinsic == nir_intrinsic_store_output) {
            nir_io_semantics sem = nir_intrinsic_io_semantics(intr);

            if (sem.no_varying)
               continue;

            if (sem.location == VARYING_SLOT_POS) {
               /* The position is written as a whole, as for the prescale
                * of a single viewport.
                */
               assert(nir_intrinsic_component(intr) == 0 &&
                      intr->src[0].ssa->num_components == 4);

               b.cursor = nir_before_instr(instr);
               nir_store_var(&b, pos_var, intr->src[0].ssa,
                             nir_intrinsic_write_mask(intr));
               nir_instr_remove(instr);
            } else if (sem.location == VARYING_SLOT_VIEWPORT &&
                       nir_intrinsic_component(intr) == 0 &&
                       (nir_intrinsic_write_mask(intr) & 0x1)) {
               b.cursor = nir_after_instr(instr);
               nir_store_var(&b, viewport_var,
                             nir_channel(&b, intr->src[0].ssa, 0), 0x1);
            }
         } else if (intr->intrinsic == nir_intrinsic_emit_vertex &&
                    nir_intrinsic_stream_id(intr) == 0) {
            b.cursor = nir_before_instr(instr);

            nir_def *pos = nir_load_var(&b, pos_var);
            nir_def *viewport = nir_load_var(&b, viewport_var);
            nir_def *scale = load_viewport_prescale(&b, viewport,
                                                    prescale_index,
                                                    num_prescale, 0);
            nir_def *translate = load_viewport_prescale(&b, viewport,
                                                        prescale_index,
                                                        num_prescale, 1);
            nir_def *adjusted = nir_ffma(&b, nir_channel(&b, pos, 3),
                                         translate, nir_fmul(&b, pos, scale));

            nir_store_output(&b, adjusted, nir_imm_int(&b, 0),
                             .base = pos_base,
                             .component = 0,
                             .write_mask = 0xf,
                             .src_type = pos_type,
                             .io_semantics = pos_sem);
         }
      }
   }

   return nir_progress(true, impl, nir_metadata_control_flow);
}


bool
svga_nir_lower_vertex_prescale(nir_shader *nir, unsigned prescale_index,
                               unsigned num_prescale)
{
   if (nir->info.stage == MESA_SHADER_GEOMETRY && num_prescale > 1)
      return lower_gs_viewport_prescale(nir, prescale_index, num_prescale);

   return nir_shader_intrinsics_pass(nir,
                                     svga_nir_lower_vertex_prescale_instr,
                                     nir_metadata_control_flow,
                                     &prescale_index);
}


/**
 * The passthrough vertex shader the software pipeline uses, see
 * compile_passthrough_vs(), is given the positions the draw module wrote,
 * which are in window coordinates. Undo the viewport transformation and
 * the divide by w, as emit_vpos_instructions() does on the TGSI path:
 *
 *    q.xy = (p.xy + vp.zw) * vp.xy * p.w
 *    q.z = p.z * p.w
 *    q.w = p.w
 *
 * where vp is { 1 / scale.x, flip / scale.y, -translate.x, -translate.y },
 * see svga_get_extra_vs_constants().
 */
static bool
svga_nir_lower_undo_viewport_instr(nir_builder *b, nir_intrinsic_instr *intr,
                                   void *data)
{
   unsigned index = *(const unsigned *) data;

   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location != VARYING_SLOT_POS || sem.no_varying)
      return false;

   /* The position is written as a whole, as for the prescale. */
   nir_def *pos = intr->src[0].ssa;
   assert(nir_intrinsic_component(intr) == 0 && pos->num_components == 4);

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *vp = nir_load_ubo_vec4(b, 4, 32, nir_imm_int(b, 0),
                                   nir_imm_int(b, index));
   nir_def *w = nir_channel(b, pos, 3);
   nir_def *xy = nir_fmul(b, nir_fadd(b, nir_channels(b, pos, 0x3),
                                      nir_channels(b, vp, 0xc)),
                          nir_channels(b, vp, 0x3));
   nir_def *xyz = nir_fmul(b, nir_vec3(b, nir_channel(b, xy, 0),
                                       nir_channel(b, xy, 1),
                                       nir_channel(b, pos, 2)), w);

   nir_src_rewrite(&intr->src[0], nir_vec4(b, nir_channel(b, xyz, 0),
                                           nir_channel(b, xyz, 1),
                                           nir_channel(b, xyz, 2), w));

   return true;
}


bool
svga_nir_lower_undo_viewport(nir_shader *nir, unsigned viewport_index)
{
   return nir_shader_intrinsics_pass(nir, svga_nir_lower_undo_viewport_instr,
                                     nir_metadata_control_flow,
                                     &viewport_index);
}


/**
 * A vertex shader with no outputs at all gets a position of (0, 0, 0, 1),
 * as write_vpos() gives it with tgsi_write_vpos() on the TGSI path. Runs
 * on the output variables, before nir_lower_io.
 *
 * Unlike write_vpos(), which binds a new shader in place of this one,
 * the shader's own info still has it write no position, so
 * emit_hw_fs() still turns rasterization off for it: what it would
 * rasterize is undefined anyway.
 */
bool
svga_nir_add_vertex_position(nir_shader *nir)
{
   assert(nir->info.stage == MESA_SHADER_VERTEX);

   nir_foreach_shader_out_variable(var, nir)
      return false;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_after_impl(impl));
   nir_variable *pos =
      nir_create_variable_with_location(nir, nir_var_shader_out,
                                        VARYING_SLOT_POS, glsl_vec4_type());

   nir_store_var(&b, pos, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), 0xf);
   nir->info.outputs_written |= VARYING_BIT_POS;

   return nir_progress(true, impl, nir_metadata_control_flow);
}


/**
 * Without the prescale, VGPU9 still needs the vertex position's z moved
 * from GL's [-w,w] to the device's [0,w], as emit_vs_postamble() does on
 * the TGSI path:
 *
 *    z = dot({0, 0, .5, .5}, p)
 */
static bool
svga_nir_lower_vgpu9_depth_instr(nir_builder *b, nir_intrinsic_instr *intr,
                                 void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location != VARYING_SLOT_POS)
      return false;

   /* The position is written as a whole, as for the prescale. */
   nir_def *pos = intr->src[0].ssa;
   assert(nir_intrinsic_component(intr) == 0 && pos->num_components == 4);

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *z = nir_fmul_imm(b, nir_fadd(b, nir_channel(b, pos, 2),
                                         nir_channel(b, pos, 3)), 0.5);

   nir_src_rewrite(&intr->src[0], nir_vector_insert_imm(b, pos, z, 2));

   return true;
}


bool
svga_nir_lower_vgpu9_depth(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, svga_nir_lower_vgpu9_depth_instr,
                                     nir_metadata_control_flow, NULL);
}


/**
 * VGPU10's VERTEX_ID system value does not include the base vertex of an
 * indexed draw, nor the first vertex of a non-indexed one, so gl_VertexID
 * becomes vertex_id_zero_base plus a bias the driver puts in constant
 * buffer 0 (svga->curr.vertex_id_bias, an integer in .x). This matches
 * emit_vertex_id_nobase_instruction() on the TGSI path.
 *
 * Runs at the same point as svga_nir_lower_vertex_prescale(), so the
 * constant buffer read is addressed the same way.
 */
static bool
svga_nir_lower_vertex_id_instr(nir_builder *b, nir_intrinsic_instr *intr,
                               void *data)
{
   const int *bias_index = data;

   if (intr->intrinsic != nir_intrinsic_load_vertex_id)
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *vertex_id = nir_load_vertex_id_zero_base(b);

   if (*bias_index >= 0) {
      nir_def *bias = nir_load_ubo_vec4(b, 4, 32, nir_imm_int(b, 0),
                                        nir_imm_int(b, *bias_index));
      vertex_id = nir_iadd(b, vertex_id, nir_channel(b, bias, 0));
   }

   nir_def_replace(&intr->def, vertex_id);

   return true;
}


bool
svga_nir_lower_vertex_id(nir_shader *nir, int bias_index)
{
   bool progress =
      nir_shader_intrinsics_pass(nir, svga_nir_lower_vertex_id_instr,
                                 nir_metadata_control_flow, &bias_index);

   if (progress) {
      /* The input declarations are driven by system_values_read. */
      BITSET_CLEAR(nir->info.system_values_read, SYSTEM_VALUE_VERTEX_ID);
      BITSET_SET(nir->info.system_values_read,
                 SYSTEM_VALUE_VERTEX_ID_ZERO_BASE);
   }

   return progress;
}


/**
 * VGPU10 has no fixed-function alpha test, so the fragment shader discards
 * the fragment when color 0's alpha fails the compare against the
 * reference value, both taken from the compile key. This matches
 * emit_alpha_test_instructions() on the TGSI path.
 */
struct svga_nir_alpha_test_state {
   unsigned func;   /* SVGA3D_CMP_x */
   float ref;
};

static bool
svga_nir_lower_alpha_test_instr(nir_builder *b, nir_intrinsic_instr *intr,
                                void *data)
{
   const struct svga_nir_alpha_test_state *state = data;

   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);

   if ((sem.location != FRAG_RESULT_COLOR &&
        sem.location != FRAG_RESULT_DATA0) ||
       sem.dual_source_blend_index != 0)
      return false;

   unsigned alpha_chan = 3 - nir_intrinsic_component(intr);
   nir_def *color = intr->src[0].ssa;

   if (alpha_chan >= color->num_components ||
       !(nir_intrinsic_write_mask(intr) & (1 << alpha_chan)))
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *alpha = nir_channel(b, color, alpha_chan);
   nir_def *ref = nir_imm_float(b, state->ref);
   nir_def *pass;

   switch (state->func) {
   case SVGA3D_CMP_NEVER:
      pass = nir_imm_false(b);
      break;
   case SVGA3D_CMP_LESS:
      pass = nir_flt(b, alpha, ref);
      break;
   case SVGA3D_CMP_EQUAL:
      pass = nir_feq(b, alpha, ref);
      break;
   case SVGA3D_CMP_LESSEQUAL:
      pass = nir_fge(b, ref, alpha);
      break;
   case SVGA3D_CMP_GREATER:
      pass = nir_flt(b, ref, alpha);
      break;
   case SVGA3D_CMP_NOTEQUAL:
      pass = nir_fneu(b, alpha, ref);
      break;
   case SVGA3D_CMP_GREATEREQUAL:
      pass = nir_fge(b, alpha, ref);
      break;
   default:
      UNREACHABLE("unexpected alpha func");
   }

   nir_terminate_if(b, nir_inot(b, pass));

   return true;
}


bool
svga_nir_lower_alpha_test(nir_shader *nir, unsigned func, float ref)
{
   struct svga_nir_alpha_test_state state = { func, ref };

   assert(nir->info.stage == MESA_SHADER_FRAGMENT);

   if (func == SVGA3D_CMP_ALWAYS)
      return false;

   bool progress =
      nir_shader_intrinsics_pass(nir, svga_nir_lower_alpha_test_instr,
                                 nir_metadata_none, &state);
   if (progress)
      nir->info.fs.uses_discard = true;

   return progress;
}


/**
 * XOR and invert logic ops: emulate_logicop() does them with blending,
 * which needs every color the fragment shader writes to be white.
 */
static bool
svga_nir_lower_white_fragments_instr(nir_builder *b,
                                     nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_deref)
      return false;

   nir_variable *var = nir_intrinsic_get_var(intr, 0);
   if (var->data.mode != nir_var_shader_out ||
       (var->data.location != FRAG_RESULT_COLOR &&
        var->data.location < FRAG_RESULT_DATA0))
      return false;

   nir_def *value = intr->src[1].ssa;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *one = nir_imm_floatN_t(b, 1.0, value->bit_size);
   nir_src_rewrite(&intr->src[1],
                   nir_replicate(b, one, value->num_components));

   return true;
}


bool
svga_nir_lower_white_fragments(nir_shader *nir)
{
   assert(nir->info.stage == MESA_SHADER_FRAGMENT);

   return nir_shader_intrinsics_pass(nir,
                                     svga_nir_lower_white_fragments_instr,
                                     nir_metadata_control_flow, NULL);
}


/**
 * The device generates point coordinates with an upper left origin, so
 * with a lower left one (sprite_coord_mode) flip t: t' = 1 - t. That is
 * gl_PointCoord, and the texcoords the point sprites replace, which
 * sprite_coord_enable has, as the TGSI path's ps30_input() does.
 */
static bool
svga_nir_flip_point_coord_instr(nir_builder *b, nir_intrinsic_instr *intr,
                                void *data)
{
   const unsigned sprite_coord_enable = *(const unsigned *)data;

   if (intr->intrinsic != nir_intrinsic_load_deref)
      return false;

   nir_variable *var = nir_intrinsic_get_var(intr, 0);
   const int location = var->data.location;

   if (var->data.mode != nir_var_shader_in ||
       intr->def.num_components < 2)
      return false;

   if (location != VARYING_SLOT_PNTC &&
       !(location >= VARYING_SLOT_TEX0 && location <= VARYING_SLOT_TEX7 &&
         (sprite_coord_enable & BITFIELD_BIT(location - VARYING_SLOT_TEX0))))
      return false;

   b->cursor = nir_after_instr(&intr->instr);

   nir_def *t = nir_fsub_imm(b, 1.0, nir_channel(b, &intr->def, 1));
   nir_def *coord = nir_vector_insert_imm(b, &intr->def, t, 1);

   nir_def_rewrite_uses_after(&intr->def, coord);

   return true;
}


bool
svga_nir_flip_point_coord(nir_shader *nir, unsigned sprite_coord_enable)
{
   assert(nir->info.stage == MESA_SHADER_FRAGMENT);

   return nir_shader_intrinsics_pass(nir, svga_nir_flip_point_coord_instr,
                                     nir_metadata_control_flow,
                                     &sprite_coord_enable);
}


/**
 * Vertex attributes VGPU9 can't fetch as they are: a signed attribute
 * fetched as unsigned, so in [0,1] rather than [-1,1] (see
 * attrib_needs_range_adjustment()), and the w the fetch doesn't fill
 * with 1. The bits are vertex element, and so input, indices.
 */
struct svga_nir_vertex_attrib_state {
   unsigned range_mask;
   unsigned w_1_mask;
};

static bool
svga_nir_adjust_vertex_attribs_instr(nir_builder *b,
                                     nir_intrinsic_instr *intr, void *data)
{
   const struct svga_nir_vertex_attrib_state *state = data;

   if (intr->intrinsic != nir_intrinsic_load_deref)
      return false;

   nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
   nir_variable *var = nir_deref_instr_get_variable(deref);
   unsigned slot = 0;

   if (!var || var->data.mode != nir_var_shader_in)
      return false;

   /* A matrix attribute takes a slot per column. */
   if (deref->deref_type == nir_deref_type_array) {
      if (!nir_src_is_const(deref->arr.index))
         return false;
      slot = nir_src_as_uint(deref->arr.index);
   } else if (deref->deref_type != nir_deref_type_var) {
      return false;
   }

   const unsigned bit = BITFIELD_BIT(var->data.driver_location + slot);
   const bool range = state->range_mask & bit;
   const bool w_1 = (state->w_1_mask & bit) && intr->def.num_components == 4;

   if (!range && !w_1)
      return false;

   b->cursor = nir_after_instr(&intr->instr);

   nir_def *attrib = &intr->def;
   nir_def *value = attrib;

   /* As emit_adjusted_vertex_attribs() does, which is off by a bit:
    *    v = 2 * attrib; if (attrib >= 0.5) v = v - 2;
    */
   if (range) {
      nir_def *twice = nir_fmul_imm(b, attrib, 2.0);
      value = nir_bcsel(b, nir_fge_imm(b, attrib, 0.5),
                        nir_fadd_imm(b, twice, -2.0), twice);
   }

   if (w_1)
      value = nir_vector_insert_imm(b, value, nir_imm_float(b, 1.0), 3);

   nir_def_rewrite_uses_after(attrib, value);

   return true;
}


bool
svga_nir_adjust_vertex_attribs(nir_shader *nir, unsigned range_mask,
                               unsigned w_1_mask)
{
   struct svga_nir_vertex_attrib_state state = { range_mask, w_1_mask };

   assert(nir->info.stage == MESA_SHADER_VERTEX);

   if (!range_mask && !w_1_mask)
      return false;

   return nir_shader_intrinsics_pass(nir,
                                     svga_nir_adjust_vertex_attribs_instr,
                                     nir_metadata_control_flow, &state);
}


/**
 * Legacy user clip planes (glClipPlane, or a written gl_ClipVertex) on a
 * last vertex stage that writes no clip distances itself: compute the
 * clip distances from the clip vertex, or the position, against the
 * enabled planes, as emit_clip_distance_from_vpos() and
 * emit_clip_vertex_instructions() do on the TGSI path.
 *
 * The driver appends only the enabled planes' coefficients to constant
 * buffer 0 (svga_get_clip_plane_constants()), so plane i is at
 * clip_plane_index plus the number of enabled planes below it. The clip
 * distances themselves keep the plane's own slot, which is what
 * apply_clip_plane_mask() in the translator expects.
 */
struct svga_nir_clip_plane_state {
   unsigned enables;
   unsigned clip_plane_index;
};

static bool
svga_nir_lower_user_clip_plane_instr(nir_builder *b,
                                     nir_intrinsic_instr *intr, void *data)
{
   const struct svga_nir_clip_plane_state *state = data;

   if (intr->intrinsic != nir_intrinsic_load_user_clip_plane)
      return false;

   unsigned plane = nir_intrinsic_ucp_id(intr);
   unsigned index = state->clip_plane_index +
      util_bitcount(state->enables & BITFIELD_MASK(plane));
   nir_def *ucp;

   b->cursor = nir_before_instr(&intr->instr);

   /* Plane 0 can be computed while disabled, see
    * svga_nir_lower_clip_planes(). It has no coefficients in the
    * constant buffer, and its distance is not written.
    */
   if (state->enables & BITFIELD_BIT(plane))
      ucp = nir_load_ubo_vec4(b, 4, 32, nir_imm_int(b, 0),
                              nir_imm_int(b, index));
   else
      ucp = nir_imm_zero(b, 4, 32);

   nir_def_replace(&intr->def, ucp);

   return true;
}


bool
svga_nir_lower_clip_planes(nir_shader *nir, unsigned enables,
                           unsigned clip_plane_index, unsigned output_base)
{
   const uint64_t clip_dist =
      VARYING_BIT_CLIP_DIST0 | VARYING_BIT_CLIP_DIST1;
   struct svga_nir_clip_plane_state state = { enables, clip_plane_index };
   bool progress;

   if (!enables || (nir->info.outputs_written & clip_dist))
      return false;

   nir->num_outputs = MAX2(nir->num_outputs, output_base);

   /* nir_lower_clip_vs() always writes the first clip distance vec4,
    * whose variable it only creates when one of planes 0-3 is enabled.
    * With only planes 4-7 enabled, have it compute plane 0 as well;
    * apply_clip_plane_mask() leaves that distance out.
    */
   unsigned lower_enables = enables & 0xf ? enables : enables | 0x1;

   /* Runs after nir_lower_io: the clip vertex (or position) is taken from
    * its store_output, as reading an output back would leave a
    * load_output the translator cannot do. nir_lower_io does not set
    * io_lowered, so the vertex path still creates the clip distance
    * variables svga_nir_scan_shader() needs.
    */
   if (nir->info.stage == MESA_SHADER_GEOMETRY) {
      unsigned base = nir->num_outputs;

      /* The GS path only works off store_output when io_lowered is set,
       * and then creates no variables, so add them here.
       */
      nir->info.io_lowered = true;
      progress = nir_lower_clip_gs(nir, lower_enables, false, NULL);
      nir->info.io_lowered = false;

      if (progress) {
         for (unsigned i = 0; i < DIV_ROUND_UP(util_last_bit(enables), 4);
              i++) {
            nir_variable *var =
               nir_variable_create(nir, nir_var_shader_out,
                                   glsl_vec4_type(), "clipdist");
            var->data.location = VARYING_SLOT_CLIP_DIST0 + i;
            var->data.driver_location = base + i;
         }
      }
   } else {
      progress = nir_lower_clip_vs(nir, lower_enables, false, false,
                                   NULL);
   }

   if (!progress)
      return false;

   nir->info.outputs_written |= util_last_bit(enables) > 4 ?
      clip_dist : VARYING_BIT_CLIP_DIST0;

   nir_shader_intrinsics_pass(nir, svga_nir_lower_user_clip_plane_instr,
                              nir_metadata_control_flow, &state);

   return true;
}


/**
 * Two-sided lighting: with the rasterizer's light_twoside set, a
 * fragment shader reading gl_Color / gl_SecondaryColor gets the back
 * color on back-facing primitives. The TGSI path selects between the two
 * itself when it sees key.fs.light_twoside; do it here as NIR.
 *
 * nir_lower_two_sided_color() only works on lowered IO and adds no
 * variables, while the translator declares fragment inputs from the
 * variables, so this runs before nir_lower_io and adds them: a back
 * color input per front color read, and gl_FrontFacing if the shader
 * doesn't already read it.
 */
static nir_variable *
add_fs_input(nir_shader *nir, const struct glsl_type *type,
             gl_varying_slot location, const char *name)
{
   nir_variable *var =
      nir_variable_create(nir, nir_var_shader_in, type, name);

   var->data.location = location;
   var->data.driver_location = nir->num_inputs++;
   nir->info.inputs_read |= BITFIELD64_BIT(location);

   return var;
}


bool
svga_nir_lower_two_sided_color(nir_shader *nir)
{
   nir_variable *front[2] = { NULL }, *back[2] = { NULL };
   nir_variable *face = NULL;

   assert(nir->info.stage == MESA_SHADER_FRAGMENT);

   nir_foreach_shader_in_variable(var, nir) {
      if (var->data.location == VARYING_SLOT_COL0 ||
          var->data.location == VARYING_SLOT_COL1)
         front[var->data.location - VARYING_SLOT_COL0] = var;
      else if (var->data.location == VARYING_SLOT_FACE)
         face = var;
   }

   if (!front[0] && !front[1])
      return false;

   for (unsigned i = 0; i < 2; i++) {
      if (!front[i])
         continue;

      back[i] = add_fs_input(nir, front[i]->type, VARYING_SLOT_BFC0 + i,
                             i ? "gl_BackSecondaryColor" : "gl_BackColor");
      back[i]->data.interpolation = front[i]->data.interpolation;
      back[i]->data.centroid = front[i]->data.centroid;
      back[i]->data.sample = front[i]->data.sample;
   }

   if (!face) {
      face = add_fs_input(nir, glsl_bool_type(), VARYING_SLOT_FACE,
                          "gl_FrontFacing");
      face->data.interpolation = INTERP_MODE_FLAT;
   }

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;

         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

         if (intr->intrinsic != nir_intrinsic_load_deref)
            continue;

         nir_variable *var = nir_intrinsic_get_var(intr, 0);
         unsigned i;

         if (var == front[0])
            i = 0;
         else if (var == front[1])
            i = 1;
         else
            continue;

         b.cursor = nir_after_instr(instr);

         nir_def *is_front = nir_load_var(&b, face);
         if (is_front->bit_size != 1)
            is_front = nir_ine_imm(&b, is_front, 0);

         nir_def *color = nir_bcsel(&b, is_front, &intr->def,
                                    nir_load_var(&b, back[i]));

         nir_def_rewrite_uses_after(&intr->def, color);
         progress = true;
      }
   }

   return nir_progress(progress, impl, nir_metadata_control_flow);
}


/**
 * Anti-aliased points. The geometry shader that turns the point into a
 * quad writes the point coordinate (x and y in [0, 1]) to texcoord 0,
 * plus the smoothing threshold distance k in .z. The point is a circle of
 * radius 0.5: a fragment outside it is discarded, one inside the
 * threshold is fully covered, and between the two the alpha is scaled by
 * the coverage (0.5 - d) / (0.5 - k). The same as tgsi_add_aa_point().
 */
bool
svga_nir_lower_aapoint(nir_shader *nir)
{
   assert(nir->info.stage == MESA_SHADER_FRAGMENT);

   unsigned slot = 0;

   nir_foreach_shader_in_variable(var, nir) {
      slot = MAX2(slot, var->data.driver_location +
                        glsl_count_attribute_slots(var->type, false));
   }

   nir_variable *in = nir_variable_create(nir, nir_var_shader_in,
                                          glsl_vec4_type(), "aa_point");
   in->data.location = VARYING_SLOT_TEX0;
   in->data.driver_location = slot;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   nir->num_inputs = MAX2(nir->num_inputs, slot + 1);
   nir->info.inputs_read |= VARYING_BIT_TEX0;

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_before_impl(impl));

   nir_def *coord = nir_load_var(&b, in);
   nir_def *d = nir_fadd(&b, nir_trim_vector(&b, coord, 2),
                         nir_imm_vec2(&b, -0.5f, -0.5f));
   nir_def *dist = nir_fsqrt(&b, nir_fdot2(&b, d, d));
   nir_def *half_k = nir_fsub(&b, nir_imm_float(&b, 0.5f),
                              nir_channel(&b, coord, 2));
   nir_def *coverage = nir_fdiv(&b, nir_fsub(&b, nir_imm_float(&b, 0.5f),
                                             dist), half_k);

   nir_discard_if(&b, nir_flt_imm(&b, coverage, 0.0f));
   nir->info.fs.uses_discard = true;

   coverage = nir_fmin(&b, coverage, nir_imm_float(&b, 1.0f));

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;

         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

         if (intr->intrinsic != nir_intrinsic_store_deref)
            continue;

         nir_variable *var = nir_intrinsic_get_var(intr, 0);

         if (var->data.mode != nir_var_shader_out ||
             (var->data.location != FRAG_RESULT_COLOR &&
              var->data.location != FRAG_RESULT_DATA0) ||
             intr->src[1].ssa->num_components != 4 ||
             !(nir_intrinsic_write_mask(intr) & 0x8))
            continue;

         b.cursor = nir_before_instr(instr);

         nir_def *color = intr->src[1].ssa;
         nir_def *alpha = nir_fmul(&b, nir_channel(&b, color, 3), coverage);

         nir_src_rewrite(&intr->src[1],
                         nir_vector_insert_imm(&b, color, alpha, 3));
      }
   }

   return nir_progress(true, impl, nir_metadata_none);
}


/**
 * Stream out records the position the shader wrote, not the one adjusted
 * for the viewport, so keep a copy of it in the register
 * svga_create_stream_output() points the stream at: the one after the
 * shader's own outputs. Runs before svga_nir_lower_vertex_prescale(),
 * which rewrites the position store. As on the TGSI path the copy is
 * also kept for a shader that writes clip distances, as the next stage
 * can look for it.
 */
static bool
svga_nir_lower_position_shadow_instr(nir_builder *b,
                                     nir_intrinsic_instr *intr, void *data)
{
   const unsigned *so_index = data;

   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(intr);

   if (sem.location != VARYING_SLOT_POS || sem.no_varying)
      return false;

   b->cursor = nir_after_instr(&intr->instr);

   /* Marked so that the prescale does not adjust the copy as well. */
   sem.no_varying = 1;

   nir_store_output(b, intr->src[0].ssa, intr->src[1].ssa,
                    .base = *so_index,
                    .component = nir_intrinsic_component(intr),
                    .write_mask = nir_intrinsic_write_mask(intr),
                    .src_type = nir_intrinsic_src_type(intr),
                    .io_semantics = sem);

   return true;
}


bool
svga_nir_lower_position_shadow(nir_shader *nir, unsigned so_index)
{
   return nir_shader_intrinsics_pass(nir,
                                     svga_nir_lower_position_shadow_instr,
                                     nir_metadata_control_flow, &so_index);
}


/**
 * VGPU10 has no 64-bit integer type (the D-prefixed opcodes are all
 * double-precision float), so every 64-bit integer operation has to be
 * rewritten as 32-bit operations on the two halves before translation.
 * This is every nir_lower_int64() category except the subgroup ones.
 * Conversions are included: a 64-bit integer result (i2i64, u2u64, b2i64,
 * f2i64, f2u64) or source (i2f64, u2f64, ...) becomes 32-bit arithmetic,
 * while the 32-bit integer to double conversions stay native (ITOD, UTOD).
 */
#define SVGA_LOWER_INT64_OPTIONS \
   (nir_lower_imul64 | nir_lower_isign64 | nir_lower_divmod64 | \
    nir_lower_imul_high64 | nir_lower_bcsel64 | nir_lower_icmp64 | \
    nir_lower_iadd64 | nir_lower_iabs64 | nir_lower_ineg64 | \
    nir_lower_logic64 | nir_lower_minmax64 | nir_lower_shift64 | \
    nir_lower_imul_2x32_64 | nir_lower_extract64 | \
    nir_lower_ufind_msb64 | nir_lower_bit_count64 | \
    nir_lower_usub_sat64 | nir_lower_iadd_sat64 | nir_lower_find_lsb64 | \
    nir_lower_conv64 | nir_lower_uadd_sat64 | nir_lower_iadd3_64 | \
    nir_lower_bitfield_reverse64 | nir_lower_bitfield_extract64)


/**
 * Ported from nir_to_tgsi's ntt_fix_nir_options(). Forces a set of general
 * algebraic-lowering flags on regardless of what the shader's original
 * compiler options said, so the shader entering translation is in a known
 * shape -- matches nir_to_tgsi so the two produce the same pre-translation
 * NIR from the same input.
 */
void
svga_nir_fix_options(struct pipe_screen *screen, struct nir_shader *nir)
{
   const struct nir_shader_compiler_options *options = nir->options;
   bool force_indirect_unrolling_sampler =
      screen->caps.glsl_feature_level < 400;
   nir_variable_mode no_indirects_mask =
      svga_nir_no_indirects_mask(nir, screen);

   if ((options->lower_int64_options & SVGA_LOWER_INT64_OPTIONS) !=
          SVGA_LOWER_INT64_OPTIONS ||
       !options->lower_extract_byte ||
       !options->lower_extract_word ||
       !options->lower_insert_byte ||
       !options->lower_insert_word ||
       !options->lower_fdph ||
       !options->lower_flrp64 ||
       !options->lower_fmod ||
       !options->lower_uadd_sat ||
       !options->lower_usub_sat ||
       !options->lower_uniforms_to_ubo ||
       options->has_rotate8 ||
       options->has_rotate16 ||
       options->has_rotate32 ||
       options->force_indirect_unrolling != no_indirects_mask ||
       force_indirect_unrolling_sampler) {
      nir_shader_compiler_options *new_options =
         ralloc(nir, nir_shader_compiler_options);
      *new_options = *nir->options;

      new_options->lower_int64_options |= SVGA_LOWER_INT64_OPTIONS;
      new_options->lower_extract_byte = true;
      new_options->lower_extract_word = true;
      new_options->lower_insert_byte = true;
      new_options->lower_insert_word = true;
      new_options->lower_fdph = true;
      new_options->lower_flrp64 = true;
      new_options->lower_fmod = true;
      new_options->lower_uadd_sat = true;
      new_options->lower_usub_sat = true;
      new_options->lower_uniforms_to_ubo = true;
      new_options->has_rotate8 = false;
      new_options->has_rotate16 = false;
      new_options->has_rotate32 = false;
      new_options->force_indirect_unrolling = no_indirects_mask;
      new_options->force_indirect_unrolling_sampler =
         force_indirect_unrolling_sampler;

      nir->options = new_options;
   }
}


/**
 * Lowers every texture projector. nir_to_tgsi leaves a plain projective
 * tex alone, as TGSI has a TXP opcode, but VGPU10 has no projective
 * sample instruction and emit_tex() takes no projector, so each one has
 * to be turned into a divide of the coordinate (and the comparator, for
 * a shadow lookup) by the projector.
 *
 * nir_lower_tex must be run even when there is no projector, because we
 * need the LOD to be set for query_levels and for non-fragment shaders.
 */
bool
svga_nir_lower_txp(nir_shader *nir)
{
   bool progress = false;

   nir_lower_tex_options lower_tex_options = {
      .lower_txp = ~0,
   };

   NIR_PASS(progress, nir, nir_lower_tex, &lower_tex_options);
   return progress;
}


/**
 * Move an explicit LOD into the .w channel of the coordinate, which is
 * where VGPU10's ld instruction expects it.
 *
 * This is the only texture source that gets folded into the coordinate.
 * The comparison value, bias, explicit LOD for sampling, and sample
 * index all stay separate sources, because the VGPU10 sample
 * instructions take each of those as its own operand.
 */
static bool
lower_txf(nir_builder *b, nir_tex_instr *tex)
{
   int lod_index = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   if (lod_index < 0)
      return false;

   int coord_index = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   assert(coord_index >= 0);

   b->cursor = nir_before_instr(&tex->instr);

   nir_def *lod = tex->src[lod_index].src.ssa;
   nir_def *coord = tex->src[coord_index].src.ssa;
   nir_def *zero = nir_imm_int(b, 0);
   nir_def *comp[4] = { zero, zero, zero, lod };

   for (unsigned i = 0; i < tex->coord_components; i++)
      comp[i] = nir_channel(b, coord, i);

   nir_src_rewrite(&tex->src[coord_index].src, nir_vec(b, comp, 4));

   /* The size of the offset source follows coord_components (less one for
    * the array layer), and NIR validation aborts when they disagree, so
    * widen the offset to match. The extra components are zero, and a
    * constant offset stays constant for get_tex_offsets().
    */
   int offset_index = nir_tex_instr_src_index(tex, nir_tex_src_offset);

   if (offset_index >= 0) {
      nir_def *offset = tex->src[offset_index].src.ssa;
      unsigned offset_size = tex->is_array ? 3 : 4;
      nir_def *ocomp[4] = { zero, zero, zero, zero };

      for (unsigned i = 0; i < MIN2(offset->num_components, offset_size); i++)
         ocomp[i] = nir_channel(b, offset, i);

      nir_src_rewrite(&tex->src[offset_index].src,
                      nir_vec(b, ocomp, offset_size));
   }

   tex->coord_components = 4;

   nir_tex_instr_remove_src(tex, lod_index);

   return true;
}


/**
 * Scale an unnormalized texture coordinate into a normalized one.
 *
 * Similar to nir_lower_tex's lower_rect, except this handles
 * GLSL_SAMPLER_DIM_2D and can apply a bias before the scale.
 */
static bool
lower_tex_unnormalize(nir_builder *b, nir_tex_instr *tex, bool texel_bias)
{
   int coord_index = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   assert(coord_index >= 0);

   b->cursor = nir_before_instr(&tex->instr);

   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;

   nir_def *scale = nir_frcp(b, nir_i2f32(b, nir_get_texture_size(b, tex)));
   nir_def *coord = tex->src[coord_index].src.ssa;

   if (texel_bias) {
      /* Nudges the coordinate off the exact texel boundary, where
       * rounding can otherwise pick the wrong texel.
       */
      coord = nir_fadd_imm(b, coord, 0.0001);
   }

   nir_src_rewrite(&tex->src[coord_index].src, nir_fmul(b, coord, scale));

   return true;
}


/**
 * True when the shadow comparison has to be done with real instructions
 * instead of by the sampler. VGPU10 has SAMPLE_C, but no comparison form
 * of the bias, derivative or explicit-LOD sample instructions.
 */
static bool
do_shadow_compare(const nir_tex_instr *tex,
                  const struct svga_compile_key *key)
{
   if (!tex->is_shadow)
      return false;

   switch (tex->op) {
   case nir_texop_tex:
      return key->tex[tex->texture_index].compare_in_shader;
   case nir_texop_txb:
   case nir_texop_txd:
   case nir_texop_txl:
      return true;
   default:
      return false;
   }
}


/**
 * Replace the sampler's comparison with an explicit compare against the
 * fetched value, and hand back the result the shader should use instead.
 */
static nir_def *
lower_tex_shadow_compare(nir_builder *b, nir_tex_instr *tex,
                         enum pipe_compare_func cmp_func)
{
   static const enum compare_func cmp_op[] = {
      [PIPE_FUNC_NEVER]    = COMPARE_FUNC_NEVER,
      [PIPE_FUNC_LESS]     = COMPARE_FUNC_LESS,
      [PIPE_FUNC_EQUAL]    = COMPARE_FUNC_EQUAL,
      [PIPE_FUNC_LEQUAL]   = COMPARE_FUNC_LEQUAL,
      [PIPE_FUNC_GREATER]  = COMPARE_FUNC_GREATER,
      [PIPE_FUNC_NOTEQUAL] = COMPARE_FUNC_NOTEQUAL,
      [PIPE_FUNC_GEQUAL]   = COMPARE_FUNC_GEQUAL,
      [PIPE_FUNC_ALWAYS]   = COMPARE_FUNC_ALWAYS,
   };
   int comp_index = nir_tex_instr_src_index(tex, nir_tex_src_comparator);

   assert(comp_index >= 0);
   assert(cmp_func < ARRAY_SIZE(cmp_op));

   b->cursor = nir_after_instr(&tex->instr);

   nir_def *cmp = tex->src[comp_index].src.ssa;
   nir_def *result = nir_b2f32(b, nir_compare_func(b, cmp_op[cmp_func], cmp,
                                                   nir_channel(b, &tex->def,
                                                               0)));

   /* The comparison result is replicated across the fetched components. */
   unsigned num_components = nir_tex_instr_dest_size(tex);
   nir_def *comp[4] = { result, result, result, result };

   if (num_components > 1)
      result = nir_vec(b, comp, num_components);

   nir_tex_instr_remove_src(tex, comp_index);

   nir_def_rewrite_uses_after(&tex->def, result);

   return result;
}


/**
 * Apply the sampler view's swizzle to a fetched value.
 */
static void
lower_tex_swizzle_result(nir_builder *b, nir_tex_instr *tex, nir_def *src,
                         const enum pipe_swizzle swizzle[4])
{
   b->cursor = nir_after_instr(nir_def_instr(src));

   /* A channel the view fills in with a constant is an integer one for
    * an integer texture, 1.0f would be 0x3f800000.
    */
   bool is_float =
      nir_alu_type_get_base_type(tex->dest_type) == nir_type_float;
   nir_def *one = is_float ? nir_imm_float(b, 1.0) : nir_imm_int(b, 1);
   nir_def *zero = is_float ? nir_imm_float(b, 0.0) : nir_imm_int(b, 0);
   nir_def *comp[4];

   for (unsigned i = 0; i < 4; i++) {
      if (swizzle[i] == PIPE_SWIZZLE_0)
         comp[i] = zero;
      else if (swizzle[i] == PIPE_SWIZZLE_1)
         comp[i] = one;
      else
         comp[i] = nir_channel(b, src, swizzle[i]);
   }

   nir_def *swizzled = nir_vec(b, comp, nir_tex_instr_dest_size(tex));

   nir_def_rewrite_uses_after(src, swizzled);
}


/**
 * Get the sampler view swizzle a texture instruction's result needs.
 * Returns false if there is none to apply. Gather picks its component
 * instead, so it is left alone.
 */
static bool
get_tex_swizzle(const nir_tex_instr *tex, const struct svga_compile_key *key,
                enum pipe_swizzle swizzle[4])
{
   unsigned unit = tex->texture_index;

   if (unit >= key->num_textures || tex->op == nir_texop_tg4)
      return false;

   swizzle[0] = key->tex[unit].swizzle_r;
   swizzle[1] = key->tex[unit].swizzle_g;
   swizzle[2] = key->tex[unit].swizzle_b;
   swizzle[3] = key->tex[unit].swizzle_a;

   return swizzle[0] != PIPE_SWIZZLE_X || swizzle[1] != PIPE_SWIZZLE_Y ||
          swizzle[2] != PIPE_SWIZZLE_Z || swizzle[3] != PIPE_SWIZZLE_W;
}


struct svga_lower_tex {
   const struct svga_compile_key *key;
   struct svga_nir_lower_tex_state *state;
};


static bool
svga_nir_lower_tex_instr(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct svga_lower_tex *ctx = data;
   const struct svga_compile_key *key = ctx->key;
   unsigned unit = tex->texture_index;
   nir_def *result = &tex->def;
   bool progress = false;

   if (tex->op == nir_texop_txs)
      return false;

   if (tex->op == nir_texop_txf || tex->op == nir_texop_txf_ms)
      progress = lower_txf(b, tex);
   else if (key->tex[unit].unnormalized)
      progress = lower_tex_unnormalize(b, tex, key->tex[unit].texel_bias);

   if (do_shadow_compare(tex, key)) {
      result = lower_tex_shadow_compare(b, tex,
                                        key->tex[unit].compare_func);

      /* The sampler must stop doing the comparison itself, which the
       * state code keys off this mask.
       */
      ctx->state->shadow_compare_units |= 1 << unit;
      progress = true;
   }

   /* Swizzle last, so it applies to the shadow comparison result too. */
   enum pipe_swizzle swizzle[4];
   if (get_tex_swizzle(tex, key, swizzle)) {
      lower_tex_swizzle_result(b, tex, result, swizzle);
      progress = true;
   }

   return progress;
}


static bool
svga_nir_lower_tex_swizzle_instr(nir_builder *b, nir_tex_instr *tex,
                                 void *data)
{
   const struct svga_compile_key *key = data;
   enum pipe_swizzle swizzle[4];

   if (tex->op == nir_texop_txs || !get_tex_swizzle(tex, key, swizzle))
      return false;

   lower_tex_swizzle_result(b, tex, &tex->def, swizzle);
   return true;
}


/**
 * The array size of the sampler at a given binding, or 0 if there is no
 * such sampler.
 */
static unsigned
sampler_array_size(const nir_shader *nir, unsigned binding)
{
   nir_foreach_variable_with_modes(var, nir, nir_var_uniform) {
      const struct glsl_type *type = glsl_without_array(var->type);

      if (!glsl_type_is_sampler(type) || var->data.binding != binding)
         continue;

      return glsl_type_is_array(var->type) ? glsl_get_aoa_size(var->type) : 1;
   }
   return 0;
}


/**
 * Re-issue a texture instruction against one fixed element of the array,
 * dropping the dynamic index it used to carry.
 */
static nir_def *
sample_from_unit(nir_builder *b, const nir_tex_instr *tex, unsigned offset)
{
   nir_tex_instr *copy =
      nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

   copy->texture_index += offset;
   copy->sampler_index += offset;

   nir_builder_instr_insert(b, &copy->instr);

   int index_src = nir_tex_instr_src_index(copy, nir_tex_src_sampler_offset);
   if (index_src >= 0)
      nir_tex_instr_remove_src(copy, index_src);

   index_src = nir_tex_instr_src_index(copy, nir_tex_src_texture_offset);
   if (index_src >= 0)
      nir_tex_instr_remove_src(copy, index_src);

   return &copy->def;
}


/**
 * Build the branch tree selecting units [start, end).
 *
 * Split down the middle rather than testing each unit in turn, so the
 * depth is log2(count) branches instead of count.
 */
static nir_def *
select_sampler_unit(nir_builder *b, const nir_tex_instr *tex,
                    nir_def *index, unsigned start, unsigned end)
{
   if (start == end - 1)
      return sample_from_unit(b, tex, start);

   unsigned mid = start + (end - start) / 2;

   nir_push_if(b, nir_ilt_imm(b, index, mid));
   nir_def *lo = select_sampler_unit(b, tex, index, start, mid);
   nir_push_else(b, NULL);
   nir_def *hi = select_sampler_unit(b, tex, index, mid, end);
   nir_pop_if(b, NULL);

   return nir_if_phi(b, lo, hi);
}


/**
 * Replace a dynamically indexed sampler with a branch over the array.
 *
 * VGPU10 names the texture and sampler in the instruction's operands, so
 * the index has to be a compile-time constant. Doing the expansion here
 * rather than in the backend means the result is an ordinary phi, so it
 * goes through the same SSA lowering as every other value, and the
 * branches get optimized with the rest of the shader.
 */
static bool
svga_nir_lower_indexed_samplers_instr(nir_builder *b, nir_tex_instr *tex,
                                      void *data)
{
   int index_src = nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset);

   if (index_src < 0 || nir_src_is_const(tex->src[index_src].src))
      return false;

   unsigned count = sampler_array_size(b->shader, tex->sampler_index);
   if (count <= 1)
      return false;

   nir_def *index = tex->src[index_src].src.ssa;

   b->cursor = nir_before_instr(&tex->instr);

   nir_def_replace(&tex->def, select_sampler_unit(b, tex, index, 0, count));

   return true;
}


bool
svga_nir_lower_indexed_samplers(nir_shader *nir)
{
   return nir_shader_tex_pass(nir, svga_nir_lower_indexed_samplers_instr,
                              nir_metadata_none, NULL);
}


/**
 * The constant buffer slots a dynamically indexed UBO array may refer to:
 * every slot covered by a UBO variable that is an array. The intrinsic
 * does not say which array it indexes, so all of them are candidates.
 */
static unsigned
get_ubo_array_slots(const nir_shader *nir, unsigned *slots, unsigned max)
{
   unsigned count = 0;

   nir_foreach_variable_with_modes(var, nir, nir_var_mem_ubo) {
      if (var->data.driver_location == -1 ||
          !glsl_type_is_array(var->type) ||
          !glsl_type_is_interface(glsl_without_array(var->type)))
         continue;

      unsigned size = glsl_get_aoa_size(var->type);

      for (unsigned i = 0; i < size; i++) {
         unsigned slot = var->data.driver_location + i;
         bool found = false;

         for (unsigned j = 0; j < count; j++)
            found |= slots[j] == slot;

         if (!found && count < max)
            slots[count++] = slot;
      }
   }

   return count;
}


static nir_def *
load_ubo_from_slot(nir_builder *b, const nir_intrinsic_instr *load,
                   unsigned slot)
{
   nir_intrinsic_instr *copy =
      nir_instr_as_intrinsic(nir_instr_clone(b->shader, &load->instr));

   /* The literal must precede the load, and a source can only be rewritten
    * once its instruction is in the shader.
    */
   nir_def *slot_def = nir_imm_int(b, slot);

   nir_builder_instr_insert(b, &copy->instr);
   nir_src_rewrite(&copy->src[0], slot_def);

   return &copy->def;
}


/**
 * Build the branch tree selecting slots [start, end) of the slot list.
 */
static nir_def *
select_ubo_slot(nir_builder *b, const nir_intrinsic_instr *load,
                nir_def *index, const unsigned *slots,
                unsigned start, unsigned end)
{
   if (start == end - 1)
      return load_ubo_from_slot(b, load, slots[start]);

   unsigned mid = start + (end - start) / 2;

   nir_push_if(b, nir_ilt_imm(b, index, slots[mid]));
   nir_def *lo = select_ubo_slot(b, load, index, slots, start, mid);
   nir_push_else(b, NULL);
   nir_def *hi = select_ubo_slot(b, load, index, slots, mid, end);
   nir_pop_if(b, NULL);

   return nir_if_phi(b, lo, hi);
}


/**
 * Replace a load from a dynamically indexed UBO array with a branch over
 * its elements. The device has no dynamically indexed constant buffer
 * operand, so (like the sampler case above, and TGSI's
 * tgsi_remove_dynamic_indexing) the buffer has to be a literal.
 */
static bool
svga_nir_lower_indexed_ubos_instr(nir_builder *b, nir_intrinsic_instr *load,
                                  void *data)
{
   if (load->intrinsic != nir_intrinsic_load_ubo &&
       load->intrinsic != nir_intrinsic_load_ubo_vec4)
      return false;

   if (nir_src_is_const(load->src[0]))
      return false;

   unsigned slots[SVGA_MAX_CONST_BUFS];
   unsigned count = get_ubo_array_slots(b->shader, slots, ARRAY_SIZE(slots));

   if (count == 0)
      return false;

   /* The branch tree compares against slots in order. */
   for (unsigned i = 1; i < count; i++) {
      for (unsigned j = i; j > 0 && slots[j - 1] > slots[j]; j--) {
         unsigned t = slots[j];
         slots[j] = slots[j - 1];
         slots[j - 1] = t;
      }
   }

   nir_def *index = load->src[0].ssa;

   b->cursor = nir_before_instr(&load->instr);

   nir_def_replace(&load->def,
                   select_ubo_slot(b, load, index, slots, 0, count));

   return true;
}


bool
svga_nir_lower_indexed_ubos(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, svga_nir_lower_indexed_ubos_instr,
                                     nir_metadata_none, NULL);
}


/**
 * The image units a dynamically indexed image array may refer to: every
 * unit covered by an image variable that is an array.
 */
static unsigned
get_image_array_units(const nir_shader *nir, unsigned *units, unsigned max)
{
   unsigned count = 0;

   nir_foreach_variable_with_modes(var, nir, nir_var_image) {
      if (!glsl_type_is_array(var->type))
         continue;

      unsigned size = glsl_get_aoa_size(var->type);

      for (unsigned i = 0; i < size; i++) {
         unsigned unit = var->data.driver_location + i;
         bool found = false;

         for (unsigned j = 0; j < count; j++)
            found |= units[j] == unit;

         if (!found && count < max)
            units[count++] = unit;
      }
   }

   return count;
}


static void
image_access_from_unit(nir_builder *b, const nir_intrinsic_instr *access,
                       unsigned unit, nir_def **result)
{
   nir_intrinsic_instr *copy =
      nir_instr_as_intrinsic(nir_instr_clone(b->shader, &access->instr));

   /* The unit is range_base plus the source, in 32 bits. */
   nir_def *index = nir_imm_int(b, unit - nir_intrinsic_range_base(access));

   nir_builder_instr_insert(b, &copy->instr);
   nir_src_rewrite(&copy->src[0], index);

   *result = nir_intrinsic_infos[access->intrinsic].has_dest ? &copy->def
                                                              : NULL;
}


static nir_def *
select_image_unit(nir_builder *b, const nir_intrinsic_instr *access,
                  nir_def *unit, const unsigned *units,
                  unsigned start, unsigned end)
{
   if (start == end - 1) {
      nir_def *result;

      image_access_from_unit(b, access, units[start], &result);
      return result;
   }

   unsigned mid = start + (end - start) / 2;

   nir_push_if(b, nir_ilt_imm(b, unit, units[mid]));
   nir_def *lo = select_image_unit(b, access, unit, units, start, mid);
   nir_push_else(b, NULL);
   nir_def *hi = select_image_unit(b, access, unit, units, mid, end);
   nir_pop_if(b, NULL);

   if (lo == NULL || hi == NULL)
      return NULL;

   return nir_if_phi(b, lo, hi);
}


/**
 * Replace an access to a dynamically indexed image array with a branch
 * over its elements, as for UBO arrays: the unit is named by the
 * instruction's operands, so it has to be a literal.
 */
static bool
svga_nir_lower_indexed_images_instr(nir_builder *b,
                                    nir_intrinsic_instr *access, void *data)
{
   switch (access->intrinsic) {
   case nir_intrinsic_image_load:
   case nir_intrinsic_image_store:
   case nir_intrinsic_image_atomic:
   case nir_intrinsic_image_atomic_swap:
   case nir_intrinsic_image_size:
   case nir_intrinsic_image_samples:
      break;
   default:
      return false;
   }

   if (nir_src_is_const(access->src[0]))
      return false;

   unsigned units[PIPE_MAX_SHADER_IMAGES];
   unsigned count = get_image_array_units(b->shader, units,
                                          ARRAY_SIZE(units));

   if (count == 0)
      return false;

   for (unsigned i = 1; i < count; i++) {
      for (unsigned j = i; j > 0 && units[j - 1] > units[j]; j--) {
         unsigned t = units[j];
         units[j] = units[j - 1];
         units[j - 1] = t;
      }
   }

   b->cursor = nir_before_instr(&access->instr);

   nir_def *unit = nir_iadd_imm(b, access->src[0].ssa,
                                nir_intrinsic_range_base(access));
   nir_def *result = select_image_unit(b, access, unit, units, 0, count);

   if (nir_intrinsic_infos[access->intrinsic].has_dest)
      nir_def_replace(&access->def, result);
   else
      nir_instr_remove(&access->instr);

   return true;
}


bool
svga_nir_lower_indexed_images(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, svga_nir_lower_indexed_images_instr,
                                     nir_metadata_none, NULL);
}


/**
 * The buffer indices a dynamically indexed SSBO array may refer to: every
 * slot covered by an SSBO variable that is an array of blocks.
 */
static unsigned
get_ssbo_array_slots(const nir_shader *nir, unsigned *slots, unsigned max)
{
   unsigned count = 0;

   nir_foreach_variable_with_modes(var, nir, nir_var_mem_ssbo) {
      if (var->data.driver_location == -1 ||
          !glsl_type_is_array(var->type) ||
          !glsl_type_is_interface(glsl_without_array(var->type)))
         continue;

      unsigned size = glsl_get_aoa_size(var->type);

      for (unsigned i = 0; i < size; i++) {
         unsigned slot = var->data.driver_location + i;
         bool found = false;

         for (unsigned j = 0; j < count; j++)
            found |= slots[j] == slot;

         if (!found && count < max)
            slots[count++] = slot;
      }
   }

   return count;
}


/**
 * Which source of an SSBO intrinsic holds the buffer index, or -1 if the
 * intrinsic is not one.
 */
static int
get_ssbo_index_src(const nir_intrinsic_instr *access)
{
   switch (access->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
   case nir_intrinsic_get_ssbo_size:
      return 0;
   case nir_intrinsic_store_ssbo:
      return 1;
   default:
      return -1;
   }
}


static nir_def *
select_ssbo_slot(nir_builder *b, const nir_intrinsic_instr *access,
                 unsigned index_src, nir_def *index, const unsigned *slots,
                 unsigned start, unsigned end)
{
   if (start == end - 1) {
      nir_intrinsic_instr *copy =
         nir_instr_as_intrinsic(nir_instr_clone(b->shader, &access->instr));

      /* The literal must precede the access, and a source can only be
       * rewritten once its instruction is in the shader.
       */
      nir_def *slot = nir_imm_int(b, slots[start]);

      nir_builder_instr_insert(b, &copy->instr);
      nir_src_rewrite(&copy->src[index_src], slot);

      return nir_intrinsic_infos[access->intrinsic].has_dest ? &copy->def
                                                              : NULL;
   }

   unsigned mid = start + (end - start) / 2;

   nir_push_if(b, nir_ilt_imm(b, index, slots[mid]));
   nir_def *lo = select_ssbo_slot(b, access, index_src, index, slots,
                                  start, mid);
   nir_push_else(b, NULL);
   nir_def *hi = select_ssbo_slot(b, access, index_src, index, slots,
                                  mid, end);
   nir_pop_if(b, NULL);

   if (lo == NULL || hi == NULL)
      return NULL;

   return nir_if_phi(b, lo, hi);
}


/**
 * Replace an access to a dynamically indexed SSBO array with a branch over
 * its elements. Each buffer is a UAV (or SRV) named in the instruction's
 * operands, so the index has to be a literal.
 */
static bool
svga_nir_lower_indexed_ssbos_instr(nir_builder *b,
                                   nir_intrinsic_instr *access, void *data)
{
   int index_src = get_ssbo_index_src(access);

   if (index_src < 0 || nir_src_is_const(access->src[index_src]))
      return false;

   unsigned slots[PIPE_MAX_SHADER_BUFFERS];
   unsigned count = get_ssbo_array_slots(b->shader, slots, ARRAY_SIZE(slots));

   if (count == 0)
      return false;

   for (unsigned i = 1; i < count; i++) {
      for (unsigned j = i; j > 0 && slots[j - 1] > slots[j]; j--) {
         unsigned t = slots[j];
         slots[j] = slots[j - 1];
         slots[j - 1] = t;
      }
   }

   b->cursor = nir_before_instr(&access->instr);

   nir_def *index = access->src[index_src].ssa;
   nir_def *result = select_ssbo_slot(b, access, index_src, index, slots,
                                      0, count);

   if (nir_intrinsic_infos[access->intrinsic].has_dest)
      nir_def_replace(&access->def, result);
   else
      nir_instr_remove(&access->instr);

   return true;
}


bool
svga_nir_lower_indexed_ssbos(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, svga_nir_lower_indexed_ssbos_instr,
                                     nir_metadata_none, NULL);
}


/**
 * Wide points are drawn as quads, so a geometry shader that emits points
 * is rewritten to emit a four-vertex triangle strip instead. Each of the
 * original shader's outputs is replayed for all four corners, the
 * position is offset to the corner, and any point texture coordinate is
 * filled in.
 *
 * Only covers a geometry shader that already emits points. When there is
 * no geometry shader at all, one has to be synthesized, which is not
 * something a lowering pass can do.
 */

#define SVGA_MAX_POINT_OUTPUTS 32

struct lower_psize_state {
   struct svga_nir_lower_psize_options options;

   /* Captured from the stores this pass removes, replayed per corner. */
   nir_variable *out[SVGA_MAX_POINT_OUTPUTS];
   nir_def *out_src[SVGA_MAX_POINT_OUTPUTS];
   unsigned out_mask[SVGA_MAX_POINT_OUTPUTS];
   unsigned num_out;
   bool too_many_outputs;

   nir_variable *point_pos_out;
   nir_def *point_pos;
   nir_def *point_size;
   nir_def *clamped_size;   /* point_size, within [1, max] */
   nir_def *point_consts;

   nir_variable *point_coord_out[SVGA_MAX_POINT_OUTPUTS];
   unsigned num_point_coords;
};


/**
 * The inverse viewport, rasterizer point size and maximum point size,
 * from constant buffer 0 (see svga_get_pt_sprite_constants()).
 */
static void
get_point_scale_consts(nir_builder *b, struct lower_psize_state *state)
{
   if (state->point_consts == NULL) {
      state->point_consts =
         nir_load_ubo_vec4(b, 4, 32, nir_imm_int(b, 0),
                           nir_imm_int(b, state->options.const_index));
   }
}


/**
 * How far to move a corner from the point's centre, in clip space.
 */
static nir_def *
get_point_scale(nir_builder *b, struct lower_psize_state *state)
{
   get_point_scale_consts(b, state);

   nir_def *consts = state->point_consts;
   nir_def *size = state->point_size;

   /* Clamp to [1, max], the maximum arriving in .w of the constant. */
   size = nir_fmax(b, size, nir_imm_float(b, 1.0f));
   size = nir_fmin(b, size, nir_channel(b, consts, 3));
   state->clamped_size = size;

   /* scale = size * pos.w * inverse viewport */
   size = nir_fmul(b, size, nir_channel(b, state->point_pos, 3));

   return nir_vec2(b, nir_fmul(b, size, nir_channel(b, consts, 0)),
                      nir_fmul(b, size, nir_channel(b, consts, 1)));
}


/**
 * Which way corner i lies from the centre.
 */
static nir_def *
get_point_dir(nir_builder *b, unsigned i)
{
   static const float dir[4][2] = {
      { -1, -1 }, { -1, 1 }, { 1, -1 }, { 1, 1 },
   };

   return nir_imm_vec2(b, dir[i][0], dir[i][1]);
}


/**
 * The texture coordinate at corner i, for the corner directions of
 * get_point_dir().
 *
 * The device's y axis runs the other way from the one the corners are
 * generated in, so a sprite whose origin is the upper left (GL's default)
 * takes the table that starts at (0, 0) for the (-1, -1) corner, and a
 * lower left origin the flipped one. This is the same flip that
 * tgsi_add_point_sprite() is asked for.
 */
static nir_def *
get_point_coord(nir_builder *b, const struct lower_psize_state *state,
                unsigned i)
{
   static const float upper_left[4][2] = {
      { 0, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 },
   };
   static const float lower_left[4][2] = {
      { 0, 1 }, { 0, 0 }, { 1, 1 }, { 1, 0 },
   };
   const float (*coord)[2] =
      state->options.sprite_origin_lower_left ? lower_left : upper_left;

   return nir_imm_vec4(b, coord[i][0], coord[i][1], 0.0f, 1.0f);
}


/**
 * Replace one emit_vertex with the four that make up the quad.
 */
static bool
lower_psize_emit_vertex(nir_builder *b, nir_intrinsic_instr *instr,
                        struct lower_psize_state *state)
{
   unsigned stream_id = nir_intrinsic_stream_id(instr);

   if (stream_id != 0)
      return false;

   /* Nothing to expand around if the point never got a position. */
   if (state->point_pos == NULL || state->point_pos_out == NULL)
      return false;

   b->cursor = nir_before_instr(&instr->instr);

   /* Without a written point size it is the rasterizer's, which the
    * driver puts in .z of the point constants.
    */
   if (state->point_size == NULL) {
      get_point_scale_consts(b, state);
      state->point_size = nir_channel(b, state->point_consts, 2);
   }

   nir_def *scale = get_point_scale(b, state);

   /* The smoothing threshold distance of an anti-aliased point:
    * k = 0.5 - 1 / pointsize, see svga_nir_lower_aapoint().
    */
   nir_def *aa_k = NULL;

   if (state->options.aa_point) {
      aa_k = nir_fadd(b, nir_imm_float(b, 0.5f),
                      nir_fneg(b, nir_frcp(b, state->clamped_size)));
   }

   nir_instr_remove(&instr->instr);

   for (unsigned i = 0; i < 4; i++) {
      nir_def *dir = get_point_dir(b, i);

      /* Every other output is the same at all four corners. */
      for (unsigned j = 0; j < state->num_out; j++)
         nir_store_var(b, state->out[j], state->out_src[j],
                       state->out_mask[j]);

      /* pos.xy = centre + scale * dir */
      nir_def *pos =
         nir_vec4(b,
                  nir_ffma(b, nir_channel(b, scale, 0),
                           nir_channel(b, dir, 0),
                           nir_channel(b, state->point_pos, 0)),
                  nir_ffma(b, nir_channel(b, scale, 1),
                           nir_channel(b, dir, 1),
                           nir_channel(b, state->point_pos, 1)),
                  nir_channel(b, state->point_pos, 2),
                  nir_channel(b, state->point_pos, 3));

      nir_store_var(b, state->point_pos_out, pos, 0xf);

      nir_def *coord = get_point_coord(b, state, i);

      for (unsigned j = 0; j < state->num_point_coords; j++) {
         unsigned components =
            glsl_get_components(state->point_coord_out[j]->type);
         unsigned mask = (1u << components) - 1;
         nir_def *value = nir_channels(b, coord, mask);

         if (aa_k != NULL && components >= 3 &&
             state->point_coord_out[j]->data.location == VARYING_SLOT_TEX0) {
            nir_def *comp[4] = { nir_channel(b, coord, 0),
                                 nir_channel(b, coord, 1), aa_k,
                                 nir_channel(b, coord, 3) };

            value = nir_vec(b, comp, components);
         }

         nir_store_var(b, state->point_coord_out[j], value, mask);
      }

      nir_emit_vertex(b, .stream_id = stream_id);
   }

   nir_end_primitive(b, .stream_id = stream_id);

   /* Start collecting again for the next primitive. */
   state->num_out = 0;

   return true;
}


static bool
lower_psize_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct lower_psize_state *state = data;

   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_store_deref: {
      nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
      nir_variable *var = nir_deref_instr_get_variable(deref);

      assert(nir_deref_mode_is(deref, nir_var_shader_out));

      /* The stores are captured and replayed per corner instead. */
      switch (var->data.location) {
      case VARYING_SLOT_POS:
         state->point_pos = intr->src[1].ssa;
         state->point_pos_out = var;
         break;
      case VARYING_SLOT_PSIZ:
         state->point_size = intr->src[1].ssa;
         break;
      default:
         if (state->num_out >= ARRAY_SIZE(state->out)) {
            state->too_many_outputs = true;
            return false;
         }
         state->out[state->num_out] = var;
         state->out_src[state->num_out] = intr->src[1].ssa;
         state->out_mask[state->num_out] = nir_intrinsic_write_mask(intr);
         state->num_out++;
         break;
      }

      nir_instr_remove(&intr->instr);
      return true;
   }

   case nir_intrinsic_emit_vertex:
      return lower_psize_emit_vertex(b, intr, state);

   case nir_intrinsic_end_primitive:
      /* The expansion ends its own primitive. */
      nir_instr_remove(&intr->instr);
      return true;

   default:
      return false;
   }
}


bool
svga_nir_lower_psize(nir_shader *nir,
                     const struct svga_nir_lower_psize_options *options)
{
   struct lower_psize_state state = { .options = *options };

   assert(nir->info.stage == MESA_SHADER_GEOMETRY);

   /* Only points become quads. */
   if (nir->info.gs.output_primitive != MESA_PRIM_POINTS)
      return false;

   /* The texture coordinates the point sprite should fill in. */
   if (options->point_coord_enable) {
      nir_foreach_shader_out_variable(var, nir) {
         if (var->data.location < VARYING_SLOT_TEX0 ||
             var->data.location > VARYING_SLOT_TEX7)
            continue;
         if (state.num_point_coords >= ARRAY_SIZE(state.point_coord_out))
            break;

         state.point_coord_out[state.num_point_coords++] = var;
      }
   }

   bool progress = nir_shader_instructions_pass(nir, lower_psize_instr,
                                                nir_metadata_control_flow,
                                                &state);

   if (state.too_many_outputs) {
      debug_printf("svga_nir_lower_psize: more than %u outputs, wide "
                   "points not emulated\n",
                   (unsigned) ARRAY_SIZE(state.out));
      return progress;
   }

   if (!progress)
      return false;

   /* Four vertices per point now, as a strip. */
   nir->info.gs.output_primitive = MESA_PRIM_TRIANGLE_STRIP;
   nir->info.gs.vertices_out =
      nir->info.gs.vertices_out * 4 /
      util_bitcount(nir->info.gs.active_stream_mask);
   nir->info.gs.active_stream_mask = 1;

   return true;
}


/**
 * Texture lowering that nir_lower_tex does not cover.
 */
bool
svga_nir_lower_tex(nir_shader *nir, const struct svga_compile_key *key,
                   struct svga_nir_lower_tex_state *state)
{
   struct svga_lower_tex ctx = { .key = key, .state = state };

   return nir_shader_tex_pass(nir, svga_nir_lower_tex_instr,
                              nir_metadata_control_flow, &ctx);
}


struct svga_nir_rect_coord_state {
   const struct svga_compile_key *key;
   unsigned const_index;
};

static bool
svga_nir_normalize_rect_coords_instr(nir_builder *b, nir_tex_instr *tex,
                                     void *data)
{
   const struct svga_nir_rect_coord_state *state = data;
   const struct svga_compile_key *key = state->key;
   unsigned unit = tex->texture_index;

   if (unit >= key->num_textures || !key->tex[unit].unnormalized)
      return false;

   /* As emit_tex2() on the TGSI path, which leaves TXD alone. */
   if (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
       tex->op != nir_texop_txl)
      return false;

   int coord_index = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   assert(coord_index >= 0);

   b->cursor = nir_before_instr(&tex->instr);

   unsigned index = state->const_index + key->tex[unit].width_height_idx;
   nir_def *coord = tex->src[coord_index].src.ssa;
   nir_def *size = nir_load_ubo_vec4(b, 4, 32, nir_imm_int(b, 0),
                                     nir_imm_int(b, index));
   nir_def *scale = nir_trim_vector(b, size, coord->num_components);

   nir_src_rewrite(&tex->src[coord_index].src, nir_fmul(b, coord, scale));

   return true;
}


/**
 * Scale the coordinates of the unnormalized (rectangle) textures by the
 * (1/width, 1/height, 1, 1) svga_get_extra_constants_common() puts at
 * const_index plus the unit's width_height_idx in constant buffer 0,
 * for VGPU9, which has no way to query the size in the shader.
 */
bool
svga_nir_normalize_rect_coords(nir_shader *nir,
                               const struct svga_compile_key *key,
                               unsigned const_index)
{
   struct svga_nir_rect_coord_state state = { key, const_index };

   return nir_shader_tex_pass(nir, svga_nir_normalize_rect_coords_instr,
                              nir_metadata_control_flow, &state);
}


/**
 * Apply the sampler view swizzle alone, the part of svga_nir_lower_tex()
 * VGPU9 takes.
 */
bool
svga_nir_lower_tex_swizzle(nir_shader *nir,
                           const struct svga_compile_key *key)
{
   return nir_shader_tex_pass(nir, svga_nir_lower_tex_swizzle_instr,
                              nir_metadata_control_flow, (void *)key);
}


/**
 * Ported from nir_to_tgsi's nir_to_tgsi_lower_64bit_to_vec2() family.
 * Splits any load/store/load_const touching more than 2 components of a
 * 64-bit value into a pair of <=2-component ones -- a register only holds
 * a vec2 of 64-bit values, same constraint TGSI has.
 */
static bool
svga_nir_lower_64bit_intrinsic(nir_builder *b, nir_intrinsic_instr *instr)
{
   b->cursor = nir_after_instr(&instr->instr);

   switch (instr->intrinsic) {
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_ubo_vec4:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input:
   case nir_intrinsic_load_per_vertex_input:
   case nir_intrinsic_store_output:
   case nir_intrinsic_store_per_vertex_output:
   case nir_intrinsic_store_ssbo:
      break;
   default:
      return false;
   }

   if (instr->num_components <= 2)
      return false;

   bool has_dest = nir_intrinsic_infos[instr->intrinsic].has_dest;
   if (has_dest) {
      if (instr->def.bit_size != 64)
         return false;
   } else {
      if (nir_src_bit_size(instr->src[0]) != 64)
         return false;
   }

   nir_intrinsic_instr *first =
      nir_instr_as_intrinsic(nir_instr_clone(b->shader, &instr->instr));
   nir_intrinsic_instr *second =
      nir_instr_as_intrinsic(nir_instr_clone(b->shader, &instr->instr));

   switch (instr->intrinsic) {
   case nir_intrinsic_load_ubo:
   case nir_intrinsic_load_ubo_vec4:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_store_ssbo:
      break;

   default: {
      nir_io_semantics semantics = nir_intrinsic_io_semantics(second);
      semantics.location++;
      semantics.num_slots--;
      nir_intrinsic_set_io_semantics(second, semantics);

      nir_intrinsic_set_base(second, nir_intrinsic_base(second) + 1);
      break;
   }
   }

   first->num_components = 2;
   second->num_components -= 2;
   if (has_dest) {
      first->def.num_components = 2;
      second->def.num_components -= 2;
   }

   nir_builder_instr_insert(b, &first->instr);
   nir_builder_instr_insert(b, &second->instr);

   if (has_dest) {
      /* Merge the two loads' results back into a vector. */
      nir_scalar channels[4] = {
         nir_get_scalar(&first->def, 0),
         nir_get_scalar(&first->def, 1),
         nir_get_scalar(&second->def, 0),
         nir_get_scalar(&second->def, second->num_components > 1 ? 1 : 0),
      };
      nir_def *new = nir_vec_scalars(b, channels, instr->num_components);
      nir_def_rewrite_uses(&instr->def, new);
   } else {
      /* Split the src value across the two stores. */
      b->cursor = nir_before_instr(&instr->instr);

      nir_def *src0 = instr->src[0].ssa;
      nir_scalar channels[4] = { 0 };
      for (int i = 0; i < instr->num_components; i++)
         channels[i] = nir_get_scalar(src0, i);

      nir_intrinsic_set_write_mask(first,
                                   nir_intrinsic_write_mask(instr) & 3);
      nir_intrinsic_set_write_mask(second,
                                   nir_intrinsic_write_mask(instr) >> 2);

      nir_src_rewrite(&first->src[0], nir_vec_scalars(b, channels, 2));
      nir_src_rewrite(&second->src[0],
                      nir_vec_scalars(b, &channels[2],
                                      second->num_components));
   }

   int offset_src = -1;
   uint32_t offset_amount = 16;

   switch (instr->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo:
      offset_src = 1;
      break;
   case nir_intrinsic_load_ubo_vec4:
      offset_src = 1;
      offset_amount = 1;
      break;
   case nir_intrinsic_store_ssbo:
      offset_src = 2;
      break;
   default:
      break;
   }
   if (offset_src != -1) {
      b->cursor = nir_before_instr(&second->instr);
      nir_def *second_offset =
         nir_iadd_imm(b, second->src[offset_src].ssa, offset_amount);
      nir_src_rewrite(&second->src[offset_src], second_offset);
   }

   /* DCE stores we generated with no writemask (nothing else does this
    * currently).
    */
   if (!has_dest) {
      if (nir_intrinsic_write_mask(first) == 0)
         nir_instr_remove(&first->instr);
      if (nir_intrinsic_write_mask(second) == 0)
         nir_instr_remove(&second->instr);
   }

   nir_instr_remove(&instr->instr);

   return true;
}

static bool
svga_nir_lower_64bit_load_const(nir_builder *b, nir_load_const_instr *instr)
{
   int num_components = instr->def.num_components;

   if (instr->def.bit_size != 64 || num_components <= 2)
      return false;

   b->cursor = nir_before_instr(&instr->instr);

   nir_load_const_instr *first =
      nir_load_const_instr_create(b->shader, 2, 64);
   nir_load_const_instr *second =
      nir_load_const_instr_create(b->shader, num_components - 2, 64);

   first->value[0] = instr->value[0];
   first->value[1] = instr->value[1];
   second->value[0] = instr->value[2];
   if (num_components == 4)
      second->value[1] = instr->value[3];

   nir_builder_instr_insert(b, &first->instr);
   nir_builder_instr_insert(b, &second->instr);

   nir_def *channels[4] = {
      nir_channel(b, &first->def, 0),
      nir_channel(b, &first->def, 1),
      nir_channel(b, &second->def, 0),
      num_components == 4 ? nir_channel(b, &second->def, 1) : NULL,
   };
   nir_def *new = nir_vec(b, channels, num_components);
   nir_def_replace(&instr->def, new);

   return true;
}

static bool
svga_nir_lower_64bit_to_vec2_instr(nir_builder *b, nir_instr *instr,
                                   void *data)
{
   switch (instr->type) {
   case nir_instr_type_load_const:
      return svga_nir_lower_64bit_load_const(b,
                                             nir_instr_as_load_const(instr));

   case nir_instr_type_intrinsic:
      return svga_nir_lower_64bit_intrinsic(b, nir_instr_as_intrinsic(instr));
   default:
      return false;
   }
}

bool
svga_nir_lower_64bit_to_vec2(nir_shader *nir)
{
   return nir_shader_instructions_pass(nir,
                                       svga_nir_lower_64bit_to_vec2_instr,
                                       nir_metadata_control_flow,
                                       NULL);
}


/**
 * Ported from nir_to_tgsi's ntt_vec_to_mov_writemask_cb(). Prevents
 * nir_lower_vec_to_regs from coalescing 64-to-32 conversions and compares
 * into writemask channels a 64-bit register can't represent (a register
 * only holds a vec2 of 64-bit values, so only .xy is a valid destination
 * for a conversion and only .x for a compare).
 */
bool
svga_nir_vec_to_mov_writemask_cb(const nir_instr *instr, unsigned writemask,
                                 const void *data)
{
   if (instr->type != nir_instr_type_alu)
      return false;

   nir_alu_instr *alu = nir_instr_as_alu(instr);
   int dst_32 = alu->def.bit_size == 32;
   int src_64 = nir_src_bit_size(alu->src[0].src) == 64;

   if (src_64 && dst_32) {
      int num_srcs = nir_op_infos[alu->op].num_inputs;

      if (num_srcs == 2 ||
          nir_op_infos[alu->op].output_type == nir_type_bool32) {
         if (writemask != TGSI_WRITEMASK_X)
            return false;
      } else {
         if (writemask & ~(TGSI_WRITEMASK_XY))
            return false;
      }
   }

   return true;
}


/**
 * Whether an output slot is one of the tessellation control shader's
 * per-patch outputs: the tess levels and the generic PATCHn varyings.
 * Everything else a TCS writes is a per-control-point output.
 */
static bool
is_patch_output_slot(unsigned location)
{
   return location == VARYING_SLOT_TESS_LEVEL_OUTER ||
          location == VARYING_SLOT_TESS_LEVEL_INNER ||
          (location >= VARYING_SLOT_PATCH0 &&
           location <= VARYING_SLOT_PATCH31);
}


/**
 * Removes the per-patch output stores. What is left is the shader the
 * hull shader's control point phase runs.
 */
static bool
lower_patch_constant_output(nir_builder *b, nir_intrinsic_instr *intr,
                            void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output)
      return false;

   if (!is_patch_output_slot(nir_intrinsic_io_semantics(intr).location))
      return false;

   nir_instr_remove(&intr->instr);
   return true;
}


bool
svga_nir_lower_patch_constant_output(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, lower_patch_constant_output,
                                     nir_metadata_control_flow, NULL);
}


/**
 * Removes the control point output stores. What is left is the shader the
 * hull shader's fork (patch constant) phase runs.
 */
static bool
lower_control_point_output(nir_builder *b, nir_intrinsic_instr *intr,
                           void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_per_vertex_output)
      return false;

   nir_instr_remove(&intr->instr);
   return true;
}


bool
svga_nir_lower_control_point_output(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, lower_control_point_output,
                                     nir_metadata_control_flow, NULL);
}


bool
svga_nir_lower_tcs_phase(nir_shader *nir, bool control_point_phase)
{
   assert(nir->info.stage == MESA_SHADER_TESS_CTRL);

   bool progress = control_point_phase
      ? svga_nir_lower_patch_constant_output(nir)
      : svga_nir_lower_control_point_output(nir);

   /* The stores that went away may have been the only users. */
   NIR_PASS(progress, nir, nir_opt_dce);

   return progress;
}


/**
 * Output variables a tessellation control shader reads back. VGPU10
 * cannot read an output register, so the reads are redirected to a
 * shadow temporary that every write to the output is mirrored into.
 */
#define MAX_SHADOW_OUTPUTS 32

struct lower_load_output_state {
   uint64_t read_mask;        /* outputs_read, by slot */
   uint32_t patch_read_mask;  /* patch_outputs_read, by slot - PATCH0 */
   nir_variable *copy[MAX_SHADOW_OUTPUTS];  /* by driver_location */
};


static bool
output_is_read(const struct lower_load_output_state *state,
               unsigned location)
{
   if (location >= VARYING_SLOT_PATCH0 && location <= VARYING_SLOT_PATCH31)
      return (state->patch_read_mask &
              BITFIELD_BIT(location - VARYING_SLOT_PATCH0)) != 0;

   return (state->read_mask & BITFIELD64_BIT(location)) != 0;
}


static bool
lower_load_output_instr(nir_builder *b, nir_intrinsic_instr *intr,
                        void *data)
{
   struct lower_load_output_state *state = data;

   if (intr->intrinsic != nir_intrinsic_store_output &&
       intr->intrinsic != nir_intrinsic_load_output)
      return false;

   if (!output_is_read(state, nir_intrinsic_io_semantics(intr).location))
      return false;

   unsigned base = nir_intrinsic_base(intr);
   unsigned frac = nir_intrinsic_component(intr);

   assert(base < MAX_SHADOW_OUTPUTS);
   nir_variable *copy = state->copy[base];
   if (copy == NULL)
      return false;

   bool is_array = glsl_type_is_array(copy->type);

   if (intr->intrinsic == nir_intrinsic_store_output) {
      /* Mirror the store; the original stays, it is what the next stage
       * reads.
       */
      b->cursor = nir_after_instr(&intr->instr);

      nir_def *value = intr->src[0].ssa;
      unsigned writemask = nir_intrinsic_write_mask(intr) << frac;

      if (frac) {
         /* Move the value up to the channels it is written to. */
         nir_def *chan[4];

         for (unsigned i = 0; i < 4; i++) {
            chan[i] = (i >= frac && i - frac < value->num_components)
               ? nir_channel(b, value, i - frac)
               : nir_undef(b, 1, value->bit_size);
         }
         value = nir_vec(b, chan, 4);
      }

      if (is_array) {
         nir_deref_instr *deref =
            nir_build_deref_array(b, nir_build_deref_var(b, copy),
                                  intr->src[1].ssa);
         nir_store_deref(b, deref, value, writemask);
      } else {
         nir_store_var(b, copy, value, writemask);
      }
      return true;
   }

   b->cursor = nir_before_instr(&intr->instr);

   nir_def *load;
   if (is_array) {
      nir_deref_instr *deref =
         nir_build_deref_array(b, nir_build_deref_var(b, copy),
                               intr->src[0].ssa);
      load = nir_load_deref(b, deref);
   } else {
      load = nir_load_var(b, copy);
   }

   if (frac || load->num_components != intr->def.num_components) {
      nir_component_mask_t mask =
         nir_component_mask(intr->def.num_components) << frac;
      load = nir_channels(b, load, mask);
   }

   nir_def_rewrite_uses(&intr->def, load);
   nir_instr_remove(&intr->instr);
   return true;
}


bool
svga_nir_lower_load_output(nir_shader *nir)
{
   struct lower_load_output_state state = {0};

   state.read_mask = nir->info.outputs_read;
   state.patch_read_mask = nir->info.patch_outputs_read;

   /* A shadow temporary for every output that is read */
   nir_foreach_shader_out_variable(var, nir) {
      unsigned location = var->data.location;

      if (!output_is_read(&state, location))
         continue;

      assert(var->data.driver_location < MAX_SHADOW_OUTPUTS);

      char *name = ralloc_asprintf(nir, "%s_s",
                                   var->name ? var->name : "out");

      state.copy[var->data.driver_location] =
         nir_variable_create(nir, nir_var_shader_temp, var->type, name);
      ralloc_free(name);
   }

   bool progress = nir_shader_intrinsics_pass(nir, lower_load_output_instr,
                                              nir_metadata_control_flow,
                                              &state);

   if (progress) {
      /* Nothing reads an output any more. */
      nir->info.outputs_read = 0;
      nir->info.patch_outputs_read = 0;
   }
   return progress;
}
