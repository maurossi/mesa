/*
 * Copyright © 2026 Raspberry Pi Ltd
 *
 * SPDX-License-Identifier: MIT
 */

#include "v3d_compiler.h"
#include "compiler/nir/nir_builder.h"

/** @file v3d_nir_dynamic_index.c
 *
 * The texture, sampler, buffer and image state of each access goes in the
 * uniform stream, so the resource must be known at compile time. An access
 * to an array of resources with a dynamically uniform index is lowered by
 * the GL and Vulkan drivers to a binary if-ladder on the index, with one
 * access at a constant index per array element. The drivers find the index
 * and emit the accesses; this file builds the ladder.
 */

static nir_def *
emit_index_ladder(nir_builder *b, nir_def *index,
                  unsigned start, unsigned end, bool has_dest,
                  v3d_index_leaf_cb leaf, void *data)
{
        assert(start < end);
        if (end - start == 1)
                return leaf(b, start, data);

        unsigned mid = start + (end - start) / 2;
        nir_push_if(b, nir_ult_imm(b, index, mid));
        nir_def *then_def =
                emit_index_ladder(b, index, start, mid, has_dest, leaf, data);
        nir_push_else(b, NULL);
        nir_def *else_def =
                emit_index_ladder(b, index, mid, end, has_dest, leaf, data);
        nir_pop_if(b, NULL);

        return has_dest ? nir_if_phi(b, then_def, else_def) : NULL;
}

/**
 * Replaces instr with a binary if-ladder over the array elements [0, count),
 * selected by index. The comparisons are unsigned, so an index out of range
 * selects the last element.
 *
 * leaf() emits the access to one element at the builder cursor, usually a
 * clone of instr, and returns its result, or NULL if instr has no
 * destination. instr is already removed from the shader when leaf() runs.
 */
void
v3d_nir_replace_with_index_ladder(nir_builder *b, nir_instr *instr,
                                  nir_def *index, unsigned count,
                                  v3d_index_leaf_cb leaf, void *data)
{
        assert(count > 0);
        nir_def *def = nir_instr_def(instr);

        b->cursor = nir_before_instr(instr);
        index = nir_u2u32(b, index);

        b->cursor = nir_instr_remove(instr);
        nir_def *result = emit_index_ladder(b, index, 0, count, def != NULL,
                                            leaf, data);
        if (def)
                nir_def_rewrite_uses(def, result);
}
