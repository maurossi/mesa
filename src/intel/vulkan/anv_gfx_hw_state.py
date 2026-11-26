# Copyright 2026 Intel Corporation
# SPDX-License-Identifier: MIT

import argparse
import os
import sys

from mako import exceptions
from mako.template import Template

ANV_GFX_HW_STATES = [
    # Mostly shader define
    'urb',
    'vf_statistics',
    'vf_sgvs',
    'vf_sgvs_2',
    'vf_sgvs_vi',
    'vf_sgvs_instancing',
    'vf_component_packing',
    'primitive_replication',
    'sbe',
    'sbe_swiz',
    'so_decl_list',
    'vs',
    'hs',
    'ds',
    'gs',
    'ps',
    'sbe_mesh',
    'clip_mesh',
    'mesh_control',
    'mesh_shader',
    'mesh_distrib',
    'task_control',
    'task_shader',
    'task_redistrib',
    'blend_state',
    'clip',
    'cc_state',
    'cps',
    'depth_bounds',
    'index_buffer',
    'line_stipple',
    'multisample',
    'ps_blend',
    'raster',
    'sample_mask',
    'sample_pattern',
    'scissor',
    'sf',
    'streamout',
    'te',
    'vertex_input',
    'vf',
    'vf_topology',
    'vfg',
    'viewport_cc',
    'viewport_sf_clip',
    'wm',
    'wm_depth_stencil',
    'ps_extra',
    'tbimr_tile_pass_info',
    # Workarounds
    'pma_fix',
    'wa_18019816803',
    'wa_14018283232',
    'wa_18038825448',
    'wa_14024997852',
    'wa_18019110168',
    # Push constant values
    'fs_config',
    'fs_color_map',
    'fs_color_offset',
    'tess_config',
    'mesh_provoking_vertex',
]

HEADER_TEMPLATE = """/*
 * Copyright 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */
#pragma once

/**
 * This enum tracks the various HW instructions that hold graphics state
 * needing to be reprogrammed. Some instructions are grouped together as they
 * pretty much need to be emitted together (like 3DSTATE_URB_*).
 *
 * Not all bits apply to all platforms. We build a dirty state based on
 * enabled extensions & generation on anv_device.
 */
enum anv_gfx_state_bits {
% for state in states:
   ANV_GFX_STATE_${state.upper()},
% endfor

   ANV_GFX_STATE_MAX,
};

extern const char *anv_gfx_state_names[ANV_GFX_STATE_MAX];
"""

CODE_TEMPLATE = """/*
 * Copyright 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */
#include "${header}"

const char *anv_gfx_state_names[] = {
% for state in states:
   "${state}",
% endfor
};
"""


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--code', action='store', default=None, required=True)
    parser.add_argument('--header', action='store', default=None, required=True)
    args = parser.parse_args()

    try:
        with open(args.code, 'w', encoding='utf-8') as f:
            f.write(Template(CODE_TEMPLATE).render(states=ANV_GFX_HW_STATES, header=os.path.basename(args.header)))
        with open(args.header, 'w', encoding='utf-8') as f:
            f.write(Template(HEADER_TEMPLATE).render(states=ANV_GFX_HW_STATES))
    except Exception:
        print(exceptions.text_error_template().render())
        return 1

    return 0

if __name__ == '__main__':
    sys.exit(main())
