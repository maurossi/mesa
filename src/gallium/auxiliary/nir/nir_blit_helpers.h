/*
 * Copyright 2026 Collabora Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef NIR_BLIT_HELPERS_H
#define NIR_BLIT_HELPERS_H

#include "nir/nir_defines.h"

#include "pipe/p_defines.h"

#include "compiler/shader_enums.h"

struct pipe_context;

void *
nir_create_layered_clear_shader(struct pipe_context *pipe);

#endif /* NIR_BLIT_HELPERS_H */
