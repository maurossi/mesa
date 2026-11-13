# Copyright © 2026 Tomeu Vizoso <tomeu@tomeuvizoso.net>
# SPDX-License-Identifier: MIT

import operator

import torch

from executorch.exir.backend.backend_details import ExportedProgram
from executorch.exir.backend.partitioner import (
   DelegationSpec,
   Partitioner,
   PartitionResult,
)
from executorch.exir.dialects._ops import ops as exir_ops
from torch.fx.passes.operator_support import OperatorSupportBase

from .backend import TorxBackend
from .debug import dump_graph_support, node_tensor_dtype
from .dim_order_pass import AnnotateDimOrderPass, is_identity_clone, layout_run
from .exir_to_gallium import (
    FUSABLE_ACTIVATION_OPS,
    fused_activation,
    get_ml_device,
    is_torx_convertible,
    is_torx_supported,
    keeps_last_axis_innermost,
    max_pool_values,
    multiplies_rank_4_batches,
    reads_channels_last,
    split_pieces,
    takes_constant,
)
from .fold_qdq_with_annotated_qparams_pass import (
    is_dequantize,
    is_dequantize_per_channel,
    is_quantize,
)


def _set_bits(mask: int):
    while mask:
        low = mask & -mask
        yield low.bit_length() - 1
        mask ^= low


class _PartitionSet:
    def __init__(self) -> None:
        self.parent: list[int] = []
        self.members: list[int] = []
        self.upstream: list[int] = []

    def add(self, upstream: int) -> int:
        partition = len(self.parent)
        self.parent.append(partition)
        self.members.append(1 << partition)
        self.upstream.append(upstream)
        return partition

    def find(self, partition: int) -> int:
        while self.parent[partition] != partition:
            self.parent[partition] = self.parent[self.parent[partition]]
            partition = self.parent[partition]
        return partition

    def roots(self) -> list[int]:
        return [p for p in range(len(self.parent)) if self.parent[p] == p]

    def closure(self, mask: int) -> int:
        closed = mask
        for partition in {self.find(bit) for bit in _set_bits(mask)}:
            closed |= self.upstream[partition]
        return closed

    def can_merge(self, a: int, b: int) -> bool:
        return (not self.upstream[a] & self.members[b] and
                not self.upstream[b] & self.members[a])

    def merge(self, a: int, b: int) -> int:
        self.parent[b] = a
        self.members[a] |= self.members[b]
        self.upstream[a] |= self.upstream[b]
        self.propagate(a)
        return a

    def grow_upstream(self, partition: int, upstream: int) -> None:
        if upstream & ~self.upstream[partition]:
            self.upstream[partition] |= upstream
            self.propagate(partition)

    def propagate(self, partition: int) -> None:
        for other in self.roots():
            if self.upstream[other] & self.members[partition]:
                self.upstream[other] |= self.upstream[partition]


def _is_tuple_item(node: torch.fx.Node) -> bool:
    if node.op != "call_function" or node.target is not operator.getitem:
        return False
    return all(user.op == "call_function" and user.target is operator.getitem
               for user in node.args[0].users)


def _is_quantize_pair_node(node: torch.fx.Node) -> bool:
    return is_quantize(node) or is_dequantize(node)


def _source(node: torch.fx.Node) -> torch.fx.Node:
    while _is_quantize_pair_node(node):
        node = node.args[0]
    return node


def _is_quantised_value(node: torch.fx.Node) -> bool:
    dtype = node_tensor_dtype(node)
    return dtype is None or dtype == torch.int8


def partition_supported_nodes(
        graph_module: torch.fx.GraphModule,
        op_support: OperatorSupportBase) -> list[list[torch.fx.Node]]:
    submodules = dict(graph_module.named_modules())
    partitions = _PartitionSet()
    partition_of: dict[torch.fx.Node, int] = {}
    upstream_of: dict[torch.fx.Node, int] = {}

    for node in graph_module.graph.nodes:
        if _is_quantize_pair_node(node):
            continue

        producers = []
        needed = []
        shares_dequantize = False
        upstream = 0
        for input_node in node.all_input_nodes:
            source = _source(input_node)
            if source in partition_of:
                producer = partitions.find(partition_of[source])
                if producer not in producers:
                    producers.append(producer)
                upstream |= partitions.upstream[producer]
            else:
                producer = None
                upstream |= partitions.closure(upstream_of[source])
            if is_dequantize(input_node):
                shares_dequantize |= len(input_node.users) > 1
            elif not _is_quantised_value(input_node):
                needed.append(producer)

        if _is_tuple_item(node):
            supported = node.args[0] in partition_of
        else:
            supported = op_support.is_node_supported(submodules, node)
        supported = supported and not shares_dequantize and all(
            producer is not None and
            not partitions.members[producer] & upstream
            for producer in needed)

        joined = None
        for producer in producers:
            if supported and not partitions.members[producer] & upstream:
                if joined is None:
                    joined = producer
                else:
                    joined = partitions.merge(joined, producer)
            else:
                upstream |= partitions.members[producer]

        if not supported:
            upstream_of[node] = upstream
        elif joined is None:
            partition_of[node] = partitions.add(upstream)
        else:
            partition_of[node] = joined
            partitions.grow_upstream(joined, upstream)

    operations = {partitions.find(partition)
                  for node, partition in partition_of.items()
                  if node.op == "call_function"}
    roots = [root for root in partitions.roots() if root in operations]
    for i, a in enumerate(roots):
        if partitions.find(a) != a:
            continue
        for b in roots[i + 1:]:
            if partitions.find(b) == b and partitions.can_merge(a, b):
                partitions.merge(a, b)

    for node in graph_module.graph.nodes:
        if is_quantize(node):
            neighbours = [node.args[0]]
        elif is_dequantize(node):
            neighbours = list(node.users)
        else:
            continue
        found = {partitions.find(partition_of[neighbour])
                 if neighbour in partition_of else None
                 for neighbour in neighbours}
        if len(found) == 1 and None not in found:
            partition_of[node] = found.pop()

    members: dict[int, list[torch.fx.Node]] = {}
    for node, partition in partition_of.items():
        members.setdefault(partitions.find(partition), []).append(node)
    return list(members.values())


def _readers(node: torch.fx.Node):
    for user in node.users:
        if is_quantize(user) or is_dequantize(user):
            yield from _readers(user)
        else:
            yield user


PER_CHANNEL_QDQ_OPS = (
    exir_ops.edge.quantized_decomposed.quantize_per_channel.default,
    torch.ops.quantized_decomposed.quantize_per_channel.default,
    exir_ops.edge.quantized_decomposed.dequantize_per_channel.default,
    torch.ops.quantized_decomposed.dequantize_per_channel.default,
)

class TorxSupportedOperators(OperatorSupportBase):

    @staticmethod
    def _is_graph_input(node: torch.fx.Node) -> bool:
        return node.op == "placeholder" and "from_node" not in node.meta

    @staticmethod
    def _is_input_quantization(node: torch.fx.Node) -> bool:
        """A quantize_per_tensor that converts a graph input from float32 to int8."""
        if not is_quantize(node):
            return False
        return (
            len(node.args) > 0
            and isinstance(node.args[0], torch.fx.Node)
            and TorxSupportedOperators._is_graph_input(node.args[0])
        )

    @staticmethod
    def _is_output_dequantization(node: torch.fx.Node) -> bool:
        """A dequantize_per_tensor that converts int8 back to float32 for the graph output."""
        if not is_dequantize(node):
            return False
        users = list(node.users.keys())
        return len(users) == 1 and users[0].op == "output"

    @staticmethod
    def _reads_graph_input(node: torch.fx.Node) -> bool:
        """Whether node is computed from a graph input."""
        seen = {node}
        pending = [node]
        while pending:
            node = pending.pop()
            if TorxSupportedOperators._is_graph_input(node):
                return True
            for input_node in node.all_input_nodes:
                if input_node not in seen:
                    seen.add(input_node)
                    pending.append(input_node)
        return False

    @staticmethod
    def _is_frozen_param(node: torch.fx.Node) -> bool:
        """A placeholder carrying constant weights or biases (not a user input)."""
        return node.op == "placeholder" and "from_node" in node.meta

    @staticmethod
    def _is_integer(node: torch.fx.Node) -> bool:
        dtype = node_tensor_dtype(node)
        return dtype is not None and not dtype.is_floating_point

    @staticmethod
    def _writes_quantised(node: torch.fx.Node) -> bool:
        """Whether every reader of node's output quantises it."""
        if TorxSupportedOperators._is_integer(node):
            return True
        activation = fused_activation(node)
        values = max_pool_values(node)
        pieces = split_pieces(node) or ()
        for user in node.users:
            if is_quantize(user):
                continue
            if user is activation or user is values or user in pieces:
                if all(is_quantize(reader) for reader in user.users):
                    continue
            return False
        return True

    @staticmethod
    def _is_quantised(node: torch.fx.Node) -> bool:
        for input_node in node.all_input_nodes:
            if not (is_dequantize(input_node) or
                    is_dequantize_per_channel(input_node) or
                    TorxSupportedOperators._is_frozen_param(input_node) or
                    TorxSupportedOperators._is_integer(input_node) or
                    input_node.target == exir_ops.edge.aten.full.default):
                return False
        return TorxSupportedOperators._writes_quantised(node)

    @staticmethod
    def _copied_node(node: torch.fx.Node) -> torch.fx.Node:
        """The node whose output a clone copies, past any Q/DQ nodes."""
        copied = node.args[0]
        while is_quantize(copied) or is_dequantize(copied):
            copied = copied.args[0]
        return copied

    def is_node_supported(self, submodules, node: torch.fx.Node) -> bool:

        if self._is_graph_input(node):
            return False

        if node.op == "output":
            return False

        if self._is_input_quantization(node):
            return False

        if self._is_output_dequantization(node):
            return False

        # Frozen parameter placeholders (weights, biases) belong in the delegate.
        if self._is_frozen_param(node):
            return True

        # Internal Q/DQ nodes (for weights, biases, inter-op) belong in the
        # delegate so FoldAndAnnotateQParamsPass can fold them in preprocess().
        if is_quantize(node) or is_dequantize(node):
            return True

        # Same for per-channel Q/DQ nodes, which are only used for weights and biases.
        if node.target in PER_CHANNEL_QDQ_OPS:
            return all(self.is_node_supported(submodules, user)
                       for user in node.users)

        # An activation is only delegated when its producer's operation
        # absorbs it; a standalone activation has no lowering.
        if node.target in FUSABLE_ACTIVATION_OPS:
            producer = node.args[0]
            return (isinstance(producer, torch.fx.Node) and
                    fused_activation(producer) is node)

        if node.target is operator.getitem:
            producer = node.args[0]
            return (isinstance(producer, torch.fx.Node) and
                    (max_pool_values(producer) is node or
                     node in (split_pieces(producer) or ())))

        if node.target == exir_ops.edge.aten.full.default:
            readers = list(_readers(node))
            if node.all_input_nodes or len(readers) != 1:
                return False
            reader = readers[0]
            operands = [operand for operand, arg in enumerate(reader.args)
                        for a in (arg if isinstance(arg, (list, tuple))
                                  else [arg])
                        if isinstance(a, torch.fx.Node) and
                        _source(a) is node]
            return (len(operands) > 0 and
                    all(takes_constant(reader, operand)
                        for operand in operands) and
                    any(self._reads_graph_input(arg)
                        for arg in reader.all_input_nodes) and
                    self.is_node_supported(submodules, reader))

        if is_identity_clone(node):
            return self.is_node_supported(submodules,
                                          self._copied_node(node))

        ml_device = get_ml_device()
        return (is_torx_supported(node, ml_device) and
                self._is_quantised(node))

class TorxPartitioner(Partitioner):
    def __init__(self) -> None:
        super().__init__({})
        self.op_support = TorxSupportedOperators()
        self.delegation_spec = DelegationSpec(
            TorxBackend.__name__,
            [],
        )

    def ops_to_not_decompose(self, ep: ExportedProgram):
        def is_quantised_linear(node: torch.fx.Node) -> bool:
            return (keeps_last_axis_innermost(node) and
                    all(is_dequantize(input_node) or
                        is_dequantize_per_channel(input_node)
                        for input_node in node.all_input_nodes) and
                    all(is_quantize(user) for user in node.users))

        def is_quantised_matmul(node: torch.fx.Node) -> bool:
            return (multiplies_rank_4_batches(node) and
                    all(is_dequantize(input_node)
                        for input_node in node.all_input_nodes) and
                    all(is_quantize(user) for user in node.users))

        def keeps_whole(node: torch.fx.Node) -> bool:
            if node.target in (torch.ops.aten.matmul.default,
                               exir_ops.edge.aten.matmul.default):
                return is_quantised_matmul(node)
            return is_quantised_linear(node)

        return ([torch.ops.aten.linear.default, torch.ops.aten.matmul.default],
                keeps_whole)

    def partition(self, edge_exported_program: ExportedProgram) -> PartitionResult:
        AnnotateDimOrderPass(edge_exported_program, reads_channels_last)(
            edge_exported_program.graph_module)
        dump_graph_support(edge_exported_program.graph_module, self.op_support)

        partition_tags = {}
        partition_list = partition_supported_nodes(
            edge_exported_program.graph_module, self.op_support
        )
        for partition_id, partition_nodes in enumerate(partition_list):
            has_ml_op = any(
                n.op == "call_function" and is_torx_convertible(n)
                for n in partition_nodes
            )
            if not has_ml_op:
                continue

            delegation_tag = f"tag{partition_id}"
            for node in partition_nodes:
                node.meta["delegation_tag"] = delegation_tag
            partition_tags[delegation_tag] = self.delegation_spec

        graph_module = edge_exported_program.graph_module
        name_to_node = {n.name: n for n in graph_module.graph.nodes}
        for node in graph_module.graph.nodes:
            run = layout_run(node)
            if run is None:
                continue
            tags = {name_to_node[name].meta.get("delegation_tag")
                    for name in run if name in name_to_node}
            if len(tags) > 1:
                raise RuntimeError(
                    f"Torx: the data layout run {sorted(run)} was split "
                    f"across partitions; it must be delegated whole or not "
                    f"at all")

        return PartitionResult(
            tagged_exported_program=edge_exported_program,
            partition_tags=partition_tags,
        )
