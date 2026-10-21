# Copyright © 2026 Tomeu Vizoso <tomeu@tomeuvizoso.net>
# SPDX-License-Identifier: MIT

import torch
from executorch.exir.dialects._ops import ops as exir_ops
from torch.fx.passes.infra.pass_base import PassBase, PassResult

from .dim_order_pass import (
    channels_last_order,
    contiguous_order,
    dim_order,
    record_dim_order,
)
from .exir_to_gallium import (
    reads_channels_last,
    reads_logical_order,
    stores_logical_order,
)


def _insert_after(node: torch.fx.Node, target, args: tuple,
                  kwargs: dict | None = None) -> torch.fx.Node:
    with node.graph.inserting_after(node):
        return node.graph.create_node("call_function", target, args=args,
                                      kwargs=kwargs or {})


def _quantize(node: torch.fx.Node, qparams: tuple) -> torch.fx.Node:
    return _insert_after(
        node, exir_ops.edge.quantized_decomposed.quantize_per_tensor.default,
        (node, *qparams))


def _dequantize(node: torch.fx.Node, qparams: tuple) -> torch.fx.Node:
    return _insert_after(
        node, exir_ops.edge.quantized_decomposed.dequantize_per_tensor.default,
        (node, *qparams))


def _dim_order_copy(node: torch.fx.Node, order: tuple) -> torch.fx.Node:
    copy = _insert_after(
        node, exir_ops.edge.dim_order_ops._to_dim_order_copy.default,
        (node,), {"dim_order": list(order)})
    record_dim_order(copy, order)
    return copy


def _copy_dequantized(dequantize: torch.fx.Node,
                      order: tuple) -> torch.fx.Node:
    qparams = tuple(dequantize.args[1:])
    copy = _dim_order_copy(dequantize, order)
    return _dequantize(_quantize(copy, qparams), qparams)


def _copy_quantized(quantize: torch.fx.Node, order: tuple) -> torch.fx.Node:
    qparams = tuple(quantize.args[1:])
    copy = _dim_order_copy(_dequantize(quantize, qparams), order)
    return _quantize(copy, qparams)


class InsertDimOrderCopiesPass(PassBase):

    def call(self, graph_module: torch.fx.GraphModule) -> PassResult:
        modified = False
        for node in list(graph_module.graph.nodes):
            if reads_channels_last(node):
                operand = node.args[0]
                if dim_order(operand) != channels_last_order():
                    node.replace_input_with(
                        operand,
                        _copy_dequantized(operand, channels_last_order()))
                    modified = True
            elif reads_logical_order(node):
                operand = node.args[0]
                order = contiguous_order(len(dim_order(operand)))
                if not stores_logical_order(operand):
                    node.replace_input_with(operand,
                                            _copy_dequantized(operand, order))
                    modified = True
            elif node.op == "output":
                for output in node.args[0]:
                    order = tuple(output.meta["val"].dim_order())
                    if dim_order(output) != order:
                        node.replace_input_with(
                            output, _copy_quantized(output, order))
                        modified = True
        graph_module.recompile()
        return PassResult(graph_module, modified)
