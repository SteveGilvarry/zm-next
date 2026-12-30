#!/usr/bin/env python3
"""Writes picky_box.onnx, for tests/integration/redact_export.py (needs `pip install onnx`).

Like mean_box.onnx, one box at the top that it is as sure of as the picture is
bright. The brighter the picture, the further to the right the box is. Running it fails
on a picture that is mostly red.
"""
import os

import onnx
from onnx import TensorProto as T, helper as h

graph = h.make_graph(
    [
        h.make_node("ReduceMean", ["images"], ["mean"], axes=[0, 2, 3], keepdims=0),   # [3]
        h.make_node("ReduceMean", ["mean"], ["conf"], axes=[0], keepdims=0),
        h.make_node("Mul", ["mean", "red"], ["parts"]),
        h.make_node("ReduceSum", ["parts"], ["redness"], keepdims=0),                  # red - blue
        h.make_node("Cast", ["redness"], ["row"], to=T.INT64),                         # 0, or 1 for red
        h.make_node("Gather", ["zero", "row"], ["none"]),                              # there is no row 1
        h.make_node("Add", ["conf", "none"], ["sum"]),
        h.make_node("Mul", ["sum", "scale"], ["scaled"]),
        h.make_node("Add", ["scaled", "offset"], ["output0"]),
    ],
    "picky_box",
    [h.make_tensor_value_info("images", T.FLOAT, [1, 3, "H", "W"])],
    [h.make_tensor_value_info("output0", T.FLOAT, [1, 1, 6])],
    [
        h.make_tensor("red", T.FLOAT, [3], [1.5, 0, -1.5]),
        h.make_tensor("zero", T.FLOAT, [1], [0]),
        h.make_tensor("scale", T.FLOAT, [1, 1, 6], [500, 0, 500, 0, 1, 0]),
        h.make_tensor("offset", T.FLOAT, [1, 1, 6], [0, 0, 10, 10, 0, 0]),
    ],
)
model = h.make_model(graph, opset_imports=[h.make_opsetid("", 13)], ir_version=8)
onnx.checker.check_model(model, full_check=True)
onnx.save(model, os.path.join(os.path.dirname(os.path.abspath(__file__)), "picky_box.onnx"))
