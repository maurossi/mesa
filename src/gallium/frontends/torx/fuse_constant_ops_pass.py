# Copyright 2025-2026 Arm Limited and/or its affiliates.
# Copyright © 2026 Tomeu Vizoso <tomeu@tomeuvizoso.net>
# All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause
#
# Vendored from ExecuTorch's
# backends/arm/_passes/fuse_constant_ops_pass.py, which is
# not part of ExecuTorch's public API, and adapted for Torx.

import logging
from collections.abc import Mapping
from typing import Sequence

import torch._export.utils
import torch.fx
from executorch.backends.transforms.utils import (
    create_constant_placeholder,
    delete_constant_placeholder,
    get_param_tensor,
)
from executorch.exir import ExportedProgram
from executorch.exir.dialects._ops import ops as exir_ops
from executorch.exir.pass_base import PassResult
from torch._subclasses.fake_tensor import FakeTensor
from torch.export.graph_signature import InputKind

from .dim_order_pass import dim_order, record_dim_order
from .torx_pass import TorxPass

logger = logging.getLogger(__name__)


def get_constant_placeholder_kind(
    exp_prog: ExportedProgram, node: torch.fx.Node
) -> InputKind:
    if torch._export.utils.is_param(exp_prog, node):
        return InputKind.PARAMETER
    if torch._export.utils.is_buffer(exp_prog, node):
        return InputKind.BUFFER
    if torch._export.utils.is_lifted_tensor_constant(exp_prog, node):
        return InputKind.CONSTANT_TENSOR

    raise RuntimeError("Node is neither PARAMETER, BUFFER nor CONSTANT_TENSOR")


def is_persistent_buffer(exp_prog: ExportedProgram, node: torch.fx.Node) -> bool | None:
    if torch._export.utils.is_buffer(exp_prog, node):
        buffer_name = exp_prog.graph_signature.inputs_to_buffers[node.name]
        if buffer_name in exp_prog.graph_signature.non_persistent_buffers:
            return False
        else:
            return True

    return None


def get_first_fake_tensor(node: torch.fx.Node) -> FakeTensor:
    """Returns a FakeTensor from the meta field of 'node'.

    If the node contains many fake tensors, return the first one.

    """
    if isinstance(
        node.meta["val"], (Sequence, torch.fx.immutable_collections.immutable_list)
    ):
        fake_tensor = node.meta["val"][0]
    else:
        fake_tensor = node.meta["val"]

    if not isinstance(fake_tensor, FakeTensor):
        raise TypeError(
            f'Expected a FakeTensor in meta["val"] of node {node}, but got '
            f"{type(fake_tensor).__name__}"
        )

    return fake_tensor


class FuseConstantArgsPass(TorxPass):
    """Fuses ops with only placeholder parameters into one placeholder parameter
    node with the op pre-calulcated on its data.

    Original:
        state_dict = {x_tensor_name : data}
        def f():
            return x.view(...)

    After pass:
        state_dict = {x_tensor_name_fused_const : data.view(...)}
        def f():
            return x

    """

    def __init__(self, exported_program: ExportedProgram, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.exported_program = exported_program

    @staticmethod
    def _arg_contains_symbolic_shape(arg) -> bool:
        if isinstance(arg, torch.fx.Node):
            return FuseConstantArgsPass._arg_contains_symbolic_shape(
                arg.meta.get("val")
            )
        if isinstance(arg, torch.SymInt):
            return True
        if isinstance(arg, Mapping):
            return any(
                FuseConstantArgsPass._arg_contains_symbolic_shape(k)
                or FuseConstantArgsPass._arg_contains_symbolic_shape(v)
                for k, v in arg.items()
            )
        if isinstance(arg, Sequence) and not isinstance(arg, (str, bytes)):
            return any(
                FuseConstantArgsPass._arg_contains_symbolic_shape(v) for v in arg
            )
        return False

    def _fuse_nodes(self, node) -> bool:
        """Takes a node with only parameter inputs and replaces it with one
        constant tensor node with the operations already carried out on the
        data.
        """

        input_nodes = list(node.all_input_nodes)
        qparams = node.meta.get("input_qparams", None)

        def resolve_arg(arg, arg_index=None):
            qparam = (
                qparams.get(arg_index) if qparams and arg_index is not None else None
            )
            if isinstance(arg, torch.fx.Node) and arg in input_nodes:
                t = get_param_tensor(self.exported_program, arg)
                if qparam is not None:
                    t = qparam.dequantize_value(t)
                return t
            if isinstance(arg, tuple):
                return tuple(resolve_arg(x, arg_index) for x in arg)
            if isinstance(arg, list):
                return [resolve_arg(x, arg_index) for x in arg]
            return arg

        new_args = tuple(
            resolve_arg(arg, arg_index) for arg_index, arg in enumerate(node.args)
        )
        new_kwargs = {k: resolve_arg(v) for k, v in node.kwargs.items()}

        data = node.target(*new_args, **new_kwargs)

        # Only fuse if the tensor does not get bigger.
        if data.numel() > get_first_fake_tensor(node).numel():
            return False

        if "output_qparams" in node.meta and len(node.meta["output_qparams"]) > 0:
            q_params = node.meta["output_qparams"][0]
            data = q_params.quantize_value(data)

        order = dim_order(node)

        insert_pos = list(node.all_input_nodes)[0]

        # Make new node the same kind as the first constant input
        input_kind = get_constant_placeholder_kind(self.exported_program, insert_pos)
        persistent_buffer = is_persistent_buffer(self.exported_program, insert_pos)

        # Create new node
        with node.graph.inserting_before(insert_pos):
            const_node = create_constant_placeholder(
                exp_program=self.exported_program,
                graph=node.graph,
                kind=input_kind,
                name=node.name + "_fused_const",
                data=data,
                persistent_buffer=persistent_buffer,
            )

        record_dim_order(const_node, order)

        node.replace_all_uses_with(const_node)

        return True

    def call(self, graph_module):
        modified = False
        input_nodes_to_maybe_delete = set()
        for node in graph_module.graph.nodes:
            if node.op != "call_function":
                continue
            # Don't fuse ops whose explicit args/kwargs include symbolic shape values.
            if self._arg_contains_symbolic_shape(
                node.args
            ) or self._arg_contains_symbolic_shape(node.kwargs):
                continue

            input_nodes = node.all_input_nodes
            if len(input_nodes) == 0:
                continue
            input_nodes_constant = (
                torch._export.utils.is_param(self.exported_program, input_node)
                or torch._export.utils.is_lifted_tensor_constant(
                    self.exported_program, input_node
                )
                or torch._export.utils.is_buffer(self.exported_program, input_node)
                for input_node in input_nodes
            )
            if not all(input_nodes_constant):
                continue
            try:
                did_fuse = self._fuse_nodes(node)
                if did_fuse:
                    logger.debug(
                        f"Fused constant op: {node.name} with placeholder inputs:"
                        f"{[input_node.name for input_node in input_nodes]}"
                    )
                    modified |= did_fuse
                    input_nodes_to_maybe_delete.update(input_nodes)
            except Exception as e:
                logger.warning(
                    f"\nFailed to fuse constant op {node.name} due to exception:\n{str(e)}"
                )

        if modified:
            graph_module.graph.eliminate_dead_code()
            for input_node in input_nodes_to_maybe_delete:
                if len(input_node.users) == 0:
                    delete_constant_placeholder(self.exported_program, input_node)

            graph_module = super().call(graph_module).graph_module

        return PassResult(graph_module, True)


class ComputeConstantOpsAOTPass(TorxPass):
    """Evaluates call_functions that produce constant tensor outputs and
    replaces them with placeholders.

    Original:
        state_dict = {}
        def f():
            return torch.full((2,), 0.5)
    After pass:
        state_dict = {node_name_pre_computed : torch.full((2,), 0.5)}
        def f(node_name_pre_computed):
            return node_name_pre_computed

    """

    targeted_ops = [
        exir_ops.edge.aten.full.default,
    ]

    def __init__(self, exported_program: ExportedProgram, *args, **kwargs) -> None:
        super().__init__(*args, **kwargs)
        self.exported_program = exported_program

    def compute_node_aot(self, node: torch.fx.Node) -> bool:
        """Takes a node with only literal arguments and replaces it with one
        constant tensor node holding its output.
        """

        # Create data from args
        output_qparams = node.meta.get("output_qparams", None)
        if output_qparams:
            # If we have output_qparams, compute data in fp and quantize
            data = node.target(*node.args)
            output_qparams = output_qparams[0]
            data = output_qparams.quantize_value(data)
        else:
            # If we don't have output_qparams, compute data using kwarg-specified dtype
            data = node.target(*node.args, **node.kwargs)

        order = dim_order(node)

        # Create new node
        insert_pos = list(node.graph.nodes)[0]
        input_kind = InputKind.BUFFER
        persistent_buffer = True

        with node.graph.inserting_before(insert_pos):
            const_node = create_constant_placeholder(
                exp_program=self.exported_program,
                graph=node.graph,
                kind=input_kind,
                name=node.name + "_pre_computed",
                data=data,
                persistent_buffer=persistent_buffer,
            )

        record_dim_order(const_node, order)

        node.replace_all_uses_with(const_node)

        return True

    def call(self, graph_module):
        modified = False
        for node in graph_module.graph.nodes:
            if node.op != "call_function":
                continue
            if node.target not in self.targeted_ops:
                continue
            try:
                modified |= self.compute_node_aot(node)
            except Exception as e:
                logger.warning(
                    f"\nFailed to pre-compute op {node.name} due to exception:\n{str(e)}"
                )

        if modified:
            graph_module.graph.eliminate_dead_code()
            graph_module.recompile()
            graph_module = super().call(graph_module).graph_module

        return PassResult(graph_module, True)
