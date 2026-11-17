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
 *
 * Buffers are cheaper: only their address changes with the element, and it
 * is a uniform. The drivers select the address of the element with
 * v3d_nir_build_index_select() and v3d_nir_load_buffer_address(), and set
 * it as the buffer index of the access with v3d_nir_set_buffer_address(),
 * which then is a single access for any number of elements.
 * v3d_nir_lower_buffer_address_size() takes care of the size queries that
 * later passes add for those accesses.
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

static nir_def *
emit_index_select(nir_builder *b, nir_def *index,
                  unsigned start, unsigned end,
                  v3d_index_leaf_cb leaf, void *data)
{
        assert(start < end);
        if (end - start == 1)
                return leaf(b, start, data);

        unsigned mid = start + (end - start) / 2;
        nir_def *lo = emit_index_select(b, index, start, mid, leaf, data);
        nir_def *hi = emit_index_select(b, index, mid, end, leaf, data);
        return nir_bcsel(b, nir_ult_imm(b, index, mid), lo, hi);
}

/**
 * Builds at the builder cursor a tree of selects over the array elements
 * [0, count), selected by index, and returns its result. The comparisons
 * are unsigned, so an index out of range selects the last element.
 *
 * This is intended to be used as a more optimal alternative to an if-ladder
 * when we want to select the buffer address for an indirect buffer selection.
 *
 * leaf() emits the value of one element. As the values of all the elements
 * are evaluated, they must be cheap and have no side effects.
 */
nir_def *
v3d_nir_build_index_select(nir_builder *b, nir_def *index, unsigned count,
                           v3d_index_leaf_cb leaf, void *data)
{
        assert(count > 0);
        return emit_index_select(b, nir_u2u32(b, index), 0, count, leaf, data);
}

/**
 * Loads the address of the UBO or SSBO with the given constant index, to be
 * used as the buffer index of an access.
 */
nir_def *
v3d_nir_load_buffer_address(nir_builder *b, bool is_ubo, nir_def *index)
{
        if (is_ubo)
                return nir_load_ubo_address_v3d(b, index);

        return nir_load_ssbo_address(b, 1, 32, index, nir_imm_int(b, 0));
}

/**
 * Sets a buffer address as the buffer index of a buffer access.
 *
 * The address can be different in each lane even if the array index is
 * dynamically uniform, like in a compute shader with several workgroups in
 * the same batch of lanes. The divergence analysis only takes the buffer
 * index into account for the value that is loaded if the access is flagged
 * as non-uniform. The flag does not make the access divergent: a load with
 * a uniform address and a uniform offset is still uniform, so it is set for
 * every stage.
 */
void
v3d_nir_set_buffer_address(nir_intrinsic_instr *access, nir_src *index,
                           nir_def *address)
{
        nir_src_rewrite(index, address);
        nir_intrinsic_set_access(access, nir_intrinsic_access(access) |
                                         ACCESS_NON_UNIFORM);
}

/* The selects are bcsel when the drivers build them and b32csel after the
 * booleans are lowered.
 */
static bool
scalar_is_select(nir_scalar s)
{
        return nir_scalar_is_alu(s) &&
               (nir_scalar_alu_op(s) == nir_op_bcsel ||
                nir_scalar_alu_op(s) == nir_op_b32csel);
}

static nir_intrinsic_instr *
buffer_address_leaf(nir_scalar s)
{
        s = nir_scalar_resolved(s.def, s.comp);
        if (!nir_scalar_is_intrinsic(s))
                return NULL;

        nir_intrinsic_instr *intr = nir_def_as_intrinsic(s.def);
        if (intr->intrinsic != nir_intrinsic_load_ubo_address_v3d &&
            intr->intrinsic != nir_intrinsic_load_ssbo_address)
                return NULL;

        return intr;
}

static bool
scalar_is_buffer_address(nir_scalar s, struct set **visited)
{
        s = nir_scalar_resolved(s.def, s.comp);
        if (scalar_is_select(s)) {
                return scalar_is_buffer_address(nir_scalar_chase_alu_src(s, 1),
                                                visited) &&
                       scalar_is_buffer_address(nir_scalar_chase_alu_src(s, 2),
                                                visited);
        }

        /* The optimizations can leave a phi of buffer addresses, like when
         * they unroll a loop that selects one and uses it after the loop.
         */
        if (nir_def_instr(s.def)->type == nir_instr_type_phi) {
                assert(s.def->num_components == 1);
                if (!*visited)
                        *visited = _mesa_pointer_set_create(NULL);

                /* A loop leads back to a phi we are already checking. */
                bool found;
                _mesa_set_search_or_add(*visited, s.def, &found);
                if (found)
                        return true;

                nir_foreach_phi_src(src, nir_instr_as_phi(nir_def_instr(s.def))) {
                        nir_scalar src_s = nir_get_scalar(src->src.ssa, s.comp);
                        if (!scalar_is_buffer_address(src_s, visited))
                                return false;
                }
                return true;
        }

        return buffer_address_leaf(s) != NULL;
}

/**
 * Returns whether the buffer index of an access is a buffer address: the
 * address of a buffer (v3d_nir_load_buffer_address()), or selects and phis
 * that lead to one at every leaf.
 */
bool
v3d_nir_buffer_index_is_address(nir_def *index)
{
        struct set *visited = NULL;
        bool is_address =
                scalar_is_buffer_address(nir_get_scalar(index, 0), &visited);
        if (visited)
                _mesa_set_destroy(visited, NULL);
        return is_address;
}

/* Builds the size of the buffer selected by a buffer address: the same
 * selects and phis, with the size of each buffer in place of its address.
 * Each of them is emitted next to the one of the address, so a phi finds the
 * sizes of its sources at the end of their blocks.
 */
static nir_def *
build_buffer_address_size(nir_builder *b, nir_scalar s,
                          struct hash_table *sizes)
{
        s = nir_scalar_resolved(s.def, s.comp);

        struct hash_entry *entry = _mesa_hash_table_search(sizes, s.def);
        if (entry)
                return entry->data;

        nir_instr *instr = nir_def_instr(s.def);
        nir_def *size;
        if (scalar_is_select(s)) {
                nir_def *then_size =
                        build_buffer_address_size(b, nir_scalar_chase_alu_src(s, 1),
                                                  sizes);
                nir_def *else_size =
                        build_buffer_address_size(b, nir_scalar_chase_alu_src(s, 2),
                                                  sizes);
                b->cursor = nir_after_instr(instr);
                nir_def *cond =
                        nir_mov_scalar(b, nir_scalar_chase_alu_src(s, 0));
                size = nir_scalar_alu_op(s) == nir_op_bcsel ?
                       nir_bcsel(b, cond, then_size, else_size) :
                       nir_b32csel(b, cond, then_size, else_size);
        } else if (instr->type == nir_instr_type_phi) {
                nir_phi_instr *size_phi = nir_phi_instr_create(b->shader);
                nir_def_init(&size_phi->instr, &size_phi->def, 1, 32);
                /* Cache the phi before visiting its sources, as a loop
                 * leads back to it.
                 */
                _mesa_hash_table_insert(sizes, s.def, &size_phi->def);
                nir_foreach_phi_src(src, nir_instr_as_phi(instr)) {
                        nir_scalar src_s = nir_get_scalar(src->src.ssa, s.comp);
                        nir_phi_instr_add_src(size_phi, src->pred,
                                              build_buffer_address_size(b, src_s,
                                                                        sizes));
                }
                nir_instr_insert(nir_before_block(instr->block),
                                 &size_phi->instr);
                return &size_phi->def;
        } else {
                /* The caller checked that this is a buffer address. */
                nir_intrinsic_instr *leaf = buffer_address_leaf(s);
                assert(leaf);

                b->cursor = nir_after_instr(&leaf->instr);
                size = leaf->intrinsic == nir_intrinsic_load_ubo_address_v3d ?
                       nir_get_ubo_size(b, 32, leaf->src[0].ssa) :
                       nir_get_ssbo_size(b, 32, leaf->src[0].ssa);
        }

        _mesa_hash_table_insert(sizes, s.def, size);
        return size;
}

static bool
lower_buffer_address_size(nir_builder *b, nir_intrinsic_instr *intr,
                          void *data)
{
        if (intr->intrinsic != nir_intrinsic_get_ubo_size &&
            intr->intrinsic != nir_intrinsic_get_ssbo_size)
                return false;

        /* A constant index may not have been folded yet. */
        nir_scalar index = nir_scalar_resolved(intr->src[0].ssa, 0);
        if (nir_scalar_is_const(index))
                return false;

        assert(v3d_nir_buffer_index_is_address(intr->src[0].ssa));

        struct hash_table *sizes = _mesa_pointer_hash_table_create(NULL);
        nir_def *size = build_buffer_address_size(b, index, sizes);
        _mesa_hash_table_destroy(sizes, NULL);
        nir_def_replace(&intr->def, size);
        return true;
}

/**
 * Robust buffer access and null descriptor lowering query the size of the
 * buffer of an access with its buffer index. For the accesses that have a
 * buffer address as index, turn the query into a select of the sizes of the
 * buffers the address was selected from.
 */
bool
v3d_nir_lower_buffer_address_size(nir_shader *s)
{
        return nir_shader_intrinsics_pass(s, lower_buffer_address_size,
                                          nir_metadata_control_flow, NULL);
}

static bool
buffer_index_is_valid(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
        bool *valid = data;
        bool is_access;

        switch (intr->intrinsic) {
        case nir_intrinsic_load_ubo:
        case nir_intrinsic_load_ssbo:
        case nir_intrinsic_store_ssbo:
        case nir_intrinsic_ssbo_atomic:
        case nir_intrinsic_ssbo_atomic_swap:
                is_access = true;
                break;
        case nir_intrinsic_get_ubo_size:
        case nir_intrinsic_get_ssbo_size:
        case nir_intrinsic_load_ubo_address_v3d:
        case nir_intrinsic_load_ssbo_address:
                /* These only take a buffer index. The drivers lower a
                 * dynamic index of a size query to a select of the sizes
                 * of each buffer, so it is always a constant here.
                 */
                is_access = false;
                break;
        default:
                return false;
        }

        nir_src *index = nir_get_io_index_src(intr);
        assert(index);
        /* All buffer indices must be constant, the only exception is for
         * cases where we accept a buffer address, which only happens for the
         * intrinsics we flagged with 'is_access'.
         */
        if (!nir_src_is_const(*index) &&
            !(is_access && v3d_nir_buffer_index_is_address(index->ssa)))
                *valid = false;

        return false;
}

/**
 * Returns whether the buffer index of every buffer access is a constant or
 * a buffer address, and the one of every buffer query is a constant.
 * Anything else would be taken for the address or the index of the buffer,
 * so the shader must not be compiled.
 */
bool
v3d_nir_buffer_indices_are_valid(nir_shader *s)
{
        bool valid = true;
        nir_shader_intrinsics_pass(s, buffer_index_is_valid,
                                   nir_metadata_all, &valid);
        return valid;
}
