# Copyright 2025-2026 Arm Limited and/or its affiliates.
# Copyright © 2026 Tomeu Vizoso <tomeu@tomeuvizoso.net>
# All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause
#
# call_operator and the helper it calls are vendored from ExecuTorch's
# backends/arm/_passes/arm_pass.py, which is not part of ExecuTorch's
# public API, and adapted for Torx.

from typing import Any

import torch
from executorch.exir.dialects._ops import ops as exir_ops
from executorch.exir.pass_base import ExportPass, NodeMetadata, ProxyValue
from torch.utils import _pytree as pytree


class TorxPass(ExportPass):
    # PyTorch 2.12 added an equal-dtype check to the meta kernel of bmm,
    # which matmul decomposes to.  A pass that retraces the graph after
    # the quantize and dequantize nodes are folded runs it on int8 fake
    # tensors, where an operation such as rsqrt returns float32, so the
    # check fires where a float32 fake meets an int8 one.  As
    # ArmPass.call_operator and
    # ArmPass._call_quantized_bmm_without_fake_kernel do in
    # backends/arm/_passes/arm_pass.py, a quantized matmul or bmm is
    # created without its fake kernel and takes the dtype of its output
    # parameters.
    def call_operator(self, op, args, kwargs, meta):
        if (
            op in (exir_ops.edge.aten.matmul.default, exir_ops.edge.aten.bmm.default)
            and isinstance(meta, NodeMetadata)
            and len(meta.data.get("input_qparams", {})) > 0
        ):
            return self._call_quantized_matmul_without_fake_kernel(
                op, args, kwargs, meta
            )

        return super().call_operator(op, args, kwargs, meta)

    def _call_quantized_matmul_without_fake_kernel(
        self,
        op,
        args: tuple[ProxyValue, ...],
        kwargs: dict[str, Any],
        meta: NodeMetadata,
    ) -> ProxyValue:
        old_val = meta.data["val"]
        output_qparams = meta.data.get("output_qparams", {})
        dtype = (
            next(iter(output_qparams.values())).dtype
            if len(output_qparams) > 0
            else old_val.dtype
        )
        res_data = torch.empty_like(old_val, dtype=dtype)

        args_proxy, kwargs_proxy = pytree.tree_map_only(
            ProxyValue, lambda x: x.proxy, (args, kwargs)
        )
        res_proxy = self.tracer.create_proxy(
            "call_function",
            op,
            args_proxy,
            kwargs_proxy,
        )
        res_proxy.node.meta.update(meta.data)
        self.tracer.set_metadata(res_proxy.node, res_data)
        return ProxyValue(res_data, res_proxy)
