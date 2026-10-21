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
from .fold_qdq_with_annotated_qparams_pass import is_quantize

HEIGHT_DIM = 2


def is_one_dimensional_convolution(node: torch.fx.Node) -> bool:
    if node.target != exir_ops.edge.aten.convolution.default:
        return False
    input_val = node.args[0].meta.get('val')
    return isinstance(input_val, torch.Tensor) and input_val.dim() == 3


def _height_one_convolution(graph: torch.fx.Graph, node: torch.fx.Node,
                            input_node: torch.fx.Node, weights: torch.fx.Node,
                            bias: torch.fx.Node | None) -> torch.fx.Node:
    (_, _, _, stride, padding, dilation, transposed, output_padding,
     groups) = node.args
    convolution = graph.create_node(
        "call_function", exir_ops.edge.aten.convolution.default,
        (input_node, weights, bias, [1, *stride], [0, *padding],
         [1, *dilation], transposed, [0, *output_padding], groups))
    convolution.meta['val'] = node.meta['val'].unsqueeze(HEIGHT_DIM)
    record_dim_order(convolution, channels_last_order())
    return convolution


def height_one_form(node: torch.fx.Node) -> torch.fx.Node:
    graph = torch.fx.Graph()

    def placeholder(arg: torch.fx.Node, val: torch.Tensor) -> torch.fx.Node:
        node = graph.placeholder(arg.name)
        node.meta['val'] = val
        return node

    input_node, weights, bias = node.args[:3]
    if bias is not None:
        bias = placeholder(bias, bias.meta['val'])
    return _height_one_convolution(
        graph, node,
        placeholder(input_node, input_node.meta['val'].unsqueeze(HEIGHT_DIM)),
        placeholder(weights, weights.meta['val'].unsqueeze(HEIGHT_DIM)),
        bias)


def _insert_after(node: torch.fx.Node, target, args: tuple,
                  val: torch.Tensor) -> torch.fx.Node:
    with node.graph.inserting_after(node):
        new_node = node.graph.create_node("call_function", target, args=args)
    new_node.meta['val'] = val
    return new_node


def _requantized(node: torch.fx.Node, qparams: tuple,
                 quantized_val: torch.Tensor) -> torch.fx.Node:
    quantize = _insert_after(
        node, exir_ops.edge.quantized_decomposed.quantize_per_tensor.default,
        (node, *qparams), quantized_val)
    return _insert_after(
        quantize,
        exir_ops.edge.quantized_decomposed.dequantize_per_tensor.default,
        (quantize, *qparams), node.meta['val'])


def _view(node: torch.fx.Node, val: torch.Tensor,
          order: tuple) -> torch.fx.Node:
    view = _insert_after(node, exir_ops.edge.aten.view_copy.default,
                         (node, list(val.shape)), val)
    record_dim_order(view, order)
    return view


def _unsqueeze_input(dequantize: torch.fx.Node) -> torch.fx.Node:
    view = _view(dequantize, dequantize.meta['val'].unsqueeze(HEIGHT_DIM),
                 contiguous_order(4))
    return _requantized(
        view, tuple(dequantize.args[1:]),
        dequantize.args[0].meta['val'].unsqueeze(HEIGHT_DIM))


def _unsqueeze_weights(dequantize: torch.fx.Node) -> torch.fx.Node:
    for node in (dequantize.args[0], dequantize):
        node.meta['val'] = node.meta['val'].unsqueeze(HEIGHT_DIM)
    return dequantize


def _squeeze_output(convolution: torch.fx.Node, val: torch.Tensor,
                    order: tuple) -> None:
    (quantize,) = convolution.users
    assert is_quantize(quantize)
    quantized_val = quantize.meta['val']
    quantize.meta['val'] = quantized_val.unsqueeze(HEIGHT_DIM)

    qparams = tuple(quantize.args[1:])
    dequantize = _insert_after(
        quantize,
        exir_ops.edge.quantized_decomposed.dequantize_per_tensor.default,
        (quantize, *qparams), convolution.meta['val'])
    view = _view(dequantize, val, order)
    requantize = _insert_after(
        view, exir_ops.edge.quantized_decomposed.quantize_per_tensor.default,
        (view, *qparams), quantized_val)
    quantize.replace_all_uses_with(
        requantize, delete_user_cb=lambda user: user is not dequantize)


class Conv1dUnsqueezePass(PassBase):

    def call(self, graph_module: torch.fx.GraphModule) -> PassResult:
        modified = False
        graph = graph_module.graph
        for node in list(graph.nodes):
            if not is_one_dimensional_convolution(node):
                continue
            input_node = _unsqueeze_input(node.args[0])
            weights = _unsqueeze_weights(node.args[1])
            with graph.inserting_after(node):
                convolution = _height_one_convolution(graph, node, input_node,
                                                      weights, node.args[2])
            node.replace_all_uses_with(convolution)
            _squeeze_output(convolution, node.meta['val'], dim_order(node))
            graph.erase_node(node)
            modified = True
        graph_module.recompile()
        return PassResult(graph_module, modified)
