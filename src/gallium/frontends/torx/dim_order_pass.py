# Copyright © 2026 Tomeu Vizoso <tomeu@tomeuvizoso.net>
# SPDX-License-Identifier: MIT

import torch
from executorch.backends.transforms.utils import is_param_node
from executorch.exir.dialects._ops import ops as exir_ops
from torch.fx.passes.infra.pass_base import PassBase, PassResult

from .fold_qdq_with_annotated_qparams_pass import is_dequantize, is_quantize

DIM_ORDER_KEY = "torx_dim_order"
LAYOUT_RUN_KEY = "torx_layout_run"


def contiguous_order(rank: int) -> tuple:
    return tuple(range(rank))


def channels_last_order() -> tuple:
    return (0, 2, 3, 1)


def is_contiguous(order: tuple) -> bool:
    return order == contiguous_order(len(order))


def is_identity_clone(node: torch.fx.Node) -> bool:
    """Return whether node is a _clone_dim_order that keeps the dim order."""
    if node.target != exir_ops.edge.dim_order_ops._clone_dim_order.default:
        return False
    val = node.meta.get("val")
    input_val = node.args[0].meta.get("val")
    return (val is not None and input_val is not None and
            val.dim_order() == input_val.dim_order())


def dim_order(node: torch.fx.Node) -> tuple:
    node = _producer(node)
    order = node.meta.get(DIM_ORDER_KEY)
    if order is None:
        raise RuntimeError(
            f"Torx: '{node.name}' carries no dim order; AnnotateDimOrderPass "
            f"has not run on its graph")
    return order


def record_dim_order(node: torch.fx.Node, order: tuple) -> None:
    node.meta[DIM_ORDER_KEY] = order


def layout_run(node: torch.fx.Node) -> frozenset | None:
    return node.meta.get(LAYOUT_RUN_KEY)


def delegates_layout_op(node: torch.fx.Node) -> bool:
    return layout_run(node) is not None


def _boundary_order(node: torch.fx.Node) -> tuple:
    return tuple(node.meta["val"].dim_order())


# A value that another delegate produced enters this one through a
# node ExecuTorch creates after the dim orders were annotated. A
# delegate hands its outputs over in ExecuTorch's dim order, so that is
# the order of such an input.
def record_delegate_input_dim_orders(
        graph_module: torch.fx.GraphModule) -> None:
    for node in graph_module.graph.nodes:
        if (node.op == "placeholder" and _rank(node) is not None and
                DIM_ORDER_KEY not in node.meta):
            node.meta[DIM_ORDER_KEY] = _boundary_order(node)


def _rank(node) -> int | None:
    val = node.meta.get("val") if isinstance(node, torch.fx.Node) else None
    return val.dim() if isinstance(val, torch.Tensor) else None


def _is_transparent(node: torch.fx.Node) -> bool:
    return is_quantize(node) or is_dequantize(node) or is_identity_clone(node)


def _producer(node):
    while isinstance(node, torch.fx.Node) and _is_transparent(node):
        node = node.args[0]
    return node


def _consumers(node: torch.fx.Node):
    for user in node.users:
        if _is_transparent(user):
            yield from _consumers(user)
        else:
            yield user


def _inputs(node: torch.fx.Node) -> list:
    if node.target == exir_ops.edge.aten.cat.default:
        return list(node.args[0]) if isinstance(node.args[0], (list, tuple)) else []
    return [node.args[0]]


def _quantisation_unchanged(node: torch.fx.Node) -> bool:
    quant = next((user for user in node.users if is_quantize(user)), None)
    if quant is None:
        return True
    for inp in _inputs(node):
        if not is_dequantize(inp):
            return False
        if (inp.args[1], inp.args[2]) != (quant.args[1], quant.args[2]):
            return False
    return True


def repeats_once(node: torch.fx.Node) -> bool:
    return all(multiple == 1 for multiple in node.args[1])


def is_data_layout_op(node) -> bool:
    if not (isinstance(node, torch.fx.Node) and node.op == "call_function" and
            _rank(node) == 3):
        return False
    if node.target == exir_ops.edge.aten.repeat.default:
        return repeats_once(node)
    return node.target in (exir_ops.edge.aten.view_copy.default,
                           exir_ops.edge.aten.permute_copy.default,
                           exir_ops.edge.aten.cat.default)


def merges_spatial_dims(node: torch.fx.Node) -> bool:
    in_val = node.args[0].meta.get("val") if isinstance(node.args[0], torch.fx.Node) else None
    out_val = node.meta.get("val")
    if not isinstance(in_val, torch.Tensor) or in_val.dim() != 4:
        return False
    if not isinstance(out_val, torch.Tensor) or out_val.dim() != 3:
        return False
    return (out_val.shape[0] == in_val.shape[0] and
            out_val.shape[1] == in_val.shape[1] and
            out_val.shape[2] == in_val.shape[2] * in_val.shape[3])


def _spatial_merge_order(order: tuple) -> tuple:
    return tuple(axis for axis in order if axis != 3)


def _order(node: torch.fx.Node, orders: dict) -> tuple | None:
    inputs = _inputs(node)
    if not inputs:
        return None
    input_orders = []
    for inp in inputs:
        producer = _producer(inp)
        if producer in orders:
            if orders[producer] is None:
                return None
            input_orders.append(orders[producer])
        elif DIM_ORDER_KEY in producer.meta:
            input_orders.append(producer.meta[DIM_ORDER_KEY])
        else:
            return None
    if node.target == exir_ops.edge.aten.view_copy.default:
        return (_spatial_merge_order(input_orders[0])
                if merges_spatial_dims(node) else None)
    if any(_rank(inp) != 3 for inp in inputs):
        return None
    if node.target == exir_ops.edge.aten.permute_copy.default:
        perm = node.args[1]
        inverse = [0] * len(perm)
        for i, p in enumerate(perm):
            inverse[p] = i
        return tuple(inverse[d] for d in input_orders[0])
    if any(order != input_orders[0] for order in input_orders):
        return None
    return input_orders[0]


def _run(node: torch.fx.Node) -> set:
    run = set()
    pending = [node]
    while pending:
        n = pending.pop()
        if n in run:
            continue
        run.add(n)
        for inp in _inputs(n):
            producer = _producer(inp)
            if is_data_layout_op(producer):
                pending.append(producer)
        for user in _consumers(n):
            if is_data_layout_op(user):
                pending.append(user)
    return run


def stored_channels_last(node: torch.fx.Node, reads_channels_last) -> bool:
    pending = [node]
    visited = set()
    while pending:
        n = pending.pop()
        if n in visited:
            continue
        visited.add(n)
        if reads_channels_last(n):
            return True
        if (n.op == "placeholder" and
                _boundary_order(n) == channels_last_order()):
            return True
        pending.extend(inp for inp in n.all_input_nodes if _rank(inp) == 4)
    return False


class AnnotateDimOrderPass(PassBase):

    def __init__(self, exported_program, reads_channels_last) -> None:
        super().__init__()
        self.exported_program = exported_program
        self.reads_channels_last = reads_channels_last

    def _gives_channels_last(self, node: torch.fx.Node) -> bool:
        return (self.reads_channels_last(node) or
                node.meta.get(DIM_ORDER_KEY) == channels_last_order())

    def _storage_order(self, node: torch.fx.Node, rank: int) -> tuple:
        if node.op == "placeholder":
            return _boundary_order(node)
        if rank == 4 and any(self._gives_channels_last(n)
                             for n in [node, *node.all_input_nodes]):
            return channels_last_order()
        return contiguous_order(rank)

    def _read_order(self, reader: torch.fx.Node, node: torch.fx.Node,
                    rank: int) -> tuple | None:
        if self.reads_channels_last(reader):
            if _producer(reader.args[0]) is node:
                return channels_last_order()
            return None
        if _rank(reader) == rank:
            return reader.meta[DIM_ORDER_KEY]
        return contiguous_order(rank)

    def _constant_order(self, node: torch.fx.Node, rank: int) -> tuple:
        orders = {self._read_order(reader, node, rank)
                  for reader in _consumers(node)}
        orders.discard(None)
        if len(orders) > 1:
            raise RuntimeError(
                f"Torx: constant '{node.name}' is read in the storage orders "
                f"{sorted(orders)}, but it can be stored in only one")
        return orders.pop() if orders else contiguous_order(rank)

    def call(self, graph_module: torch.fx.GraphModule) -> PassResult:
        for node in graph_module.graph.nodes:
            node.meta.pop(DIM_ORDER_KEY, None)
            node.meta.pop(LAYOUT_RUN_KEY, None)

        constants = []
        for node in graph_module.graph.nodes:
            rank = _rank(node)
            if rank is None:
                continue
            if is_param_node(self.exported_program, node):
                constants.append(node)
            else:
                node.meta[DIM_ORDER_KEY] = self._storage_order(node, rank)

        for node in constants:
            node.meta[DIM_ORDER_KEY] = self._constant_order(node, _rank(node))

        orders = {}
        for node in graph_module.graph.nodes:
            if is_data_layout_op(node):
                orders[node] = (_order(node, orders)
                                if _quantisation_unchanged(node) else None)

        decided = set()
        for node in orders:
            if node in decided:
                continue
            run = _run(node)
            decided |= run
            if any(orders[n] is None for n in run):
                continue
            if any(not is_contiguous(orders[n]) and
                   any(c not in run for c in _consumers(n)) for n in run):
                continue
            members = frozenset(n.name for n in run)
            for n in run:
                n.meta[DIM_ORDER_KEY] = orders[n]
                n.meta[LAYOUT_RUN_KEY] = members

        return PassResult(graph_module, False)
