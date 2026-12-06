/*
 * Copyright © Microsoft Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHOR(S) AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include "nir.h"
#include "nir_builder.h"
#include "nir_builtin_builder.h"

static unsigned
tex_sampler_binding(nir_tex_instr *tex)
{
   nir_deref_instr *sampler_deref = nir_get_tex_deref(tex, nir_tex_src_sampler_deref);
   if (!sampler_deref) {
      assert(tex->texture_index == tex->sampler_index);
      return tex->texture_index;
   }

   const nir_variable *sampler = nir_deref_instr_get_variable(sampler_deref);

   return sampler ? sampler->data.binding : 0;
}

static inline bool
sampler_in_mask(uint32_t mask, unsigned sampler_binding)
{
   return sampler_binding < 32 && (mask & BITFIELD_BIT(sampler_binding));
}

static bool
nir_lower_tex_shadow_filter(const nir_instr *instr,
                            const void *data)
{
   const nir_lower_tex_shadow_options *options = data;

   if (instr->type != nir_instr_type_tex)
      return false;

   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (!tex->is_shadow)
      return false;

   if (sampler_in_mask(options->skip_samplers, tex_sampler_binding(tex)))
      return false;

   if (tex->op == nir_texop_tg4)
      return options->lower_tg4;

   /* To be consistent we also want to lower tex when we lower anything,
    * otherwise the differences in evaluating the shadow value might lead
    * to artifacts. */
   return tex->op == nir_texop_txb ||
          tex->op == nir_texop_txl ||
          tex->op == nir_texop_txd ||
          tex->op == nir_texop_tex;
}

static const struct glsl_type *
strip_shadow(const struct glsl_type *type)
{
   const struct glsl_type *new_type =
      glsl_sampler_type(
         glsl_get_sampler_dim(type),
         false, glsl_sampler_type_is_array(type),
         GLSL_TYPE_FLOAT);
   return new_type;
}

static const struct glsl_type *
strip_shadow_with_array(const struct glsl_type *type)
{
   if (glsl_type_is_array(type))
      return glsl_array_type(strip_shadow(glsl_without_array(type)),
                             glsl_get_length(type), 0);
   return strip_shadow(type);
}

static nir_def *
nir_lower_tex_shadow_impl(nir_builder *b, nir_instr *instr, void *data)

{
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   const nir_lower_tex_shadow_options *options = data;
   unsigned num_components = nir_tex_instr_result_size(tex);

   b->cursor = nir_after_instr(instr);
   tex->is_shadow = false;

   int comp_index = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
   const unsigned sampler_binding = tex_sampler_binding(tex);

   /* NIR expects a vec4 result from the above texture instructions */
   nir_def_init(&tex->instr, &tex->def, 4, 32);

   nir_def *cmp = tex->src[comp_index].src.ssa;

   int proj_index = nir_tex_instr_src_index(tex, nir_tex_src_projector);
   if (proj_index >= 0)
      cmp = nir_fmul(b, cmp, nir_frcp(b, tex->src[proj_index].src.ssa));

   if (sampler_in_mask(options->fixed_point_samplers, sampler_binding))
      cmp = nir_fsat(b, cmp);

   enum compare_func compare_func = COMPARE_FUNC_ALWAYS;
   /* The zero swizzle selects the compare result. */
   nir_lower_tex_shadow_swizzle swizzle = { 0 };

   if (sampler_binding < options->n_states) {
      compare_func = options->compare_func[sampler_binding];
      swizzle = options->tex_swizzles[sampler_binding];
   }

   const unsigned swz[4] = {
      swizzle.swizzle_r,
      swizzle.swizzle_g,
      swizzle.swizzle_b,
      swizzle.swizzle_a,
   };

   const bool gather = tex->op == nir_texop_tg4;
   nir_def *value;
   if (gather) {
      value = &tex->def;
   } else {
      /* The hardware sampler view may have already applied tex_swizzles when
       * sampling without comparison, so read the first channel that maps to
       * component 0 (red/depth) rather than assuming channel 0.
       */
      unsigned tex_r_channel = 0;
      for (unsigned i = 0; i < 4; i++) {
         if (swz[i] == 0) {
            tex_r_channel = i;
            break;
         }
      }
      value = nir_channel(b, &tex->def, tex_r_channel);
   }

   nir_def *result = nir_b2f32(b, nir_compare_func(b, compare_func, cmp, value));
   nir_def *one = nir_imm_float(b, 1.0);
   nir_def *zero = nir_imm_float(b, 0.0);
   nir_def *lookup[6] = { result, zero, zero, one, zero, one };

   if (gather) {
      /* The depth is in the red channel, so gather that one. */
      tex->component = 0;

      /* A shadow gather returns the compare result of each of the four
       * texels, so only the red swizzle applies.
       */
      assert(swz[0] < ARRAY_SIZE(lookup));
      result = lookup[swz[0]];

      /* NEVER, ALWAYS and the constant swizzles are scalar */
      if (result->num_components == 1)
         result = nir_replicate(b, result, 4);
   } else {
      nir_def *r[4];
      for (unsigned i = 0; i < 4; i++) {
         assert(swz[i] < ARRAY_SIZE(lookup));
         r[i] = lookup[swz[i]];
      }

      result = nir_vec(b, r, num_components);
   }

   nir_deref_instr *sampler_deref = nir_get_tex_deref(tex, nir_tex_src_sampler_deref);
   if (sampler_deref) {
      nir_variable *sampler = nir_deref_instr_get_variable(sampler_deref);

      sampler->type = strip_shadow_with_array(sampler->type);
      sampler_deref->type = sampler->type;
   }

   nir_tex_instr_remove_src(tex, comp_index);

   return result;
}

bool
nir_lower_tex_shadow(nir_shader *s,
                     const nir_lower_tex_shadow_options *options)
{
   return nir_shader_lower_instructions(s,
                                        nir_lower_tex_shadow_filter,
                                        nir_lower_tex_shadow_impl,
                                        (void *)options);
}
