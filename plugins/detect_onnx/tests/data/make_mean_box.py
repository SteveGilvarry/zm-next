#!/usr/bin/env python3
"""Writes mean_box.onnx, the model test_cuda_sync.cpp runs (needs `pip install onnx`).

Input [N,3,H,W], output [N,1,6] in the NMS-free layout: one box per image, always
x1,y1,x2,y2 = 0,0,10,10 and class 0, with confidence = the mean of that image's
input. The confidence therefore says which picture the model was really given.
"""
import os

import onnx
from onnx import TensorProto as T, helper as h

graph = h.make_graph(
    [
        h.make_node("ReduceMean", ["images"], ["mean"], axes=[2, 3], keepdims=1),
        h.make_node("ReduceMean", ["mean"], ["conf"], axes=[1, 2], keepdims=0),   # [N,1]
        h.make_node("Unsqueeze", ["conf", "axis1"], ["conf3"]),                   # [N,1,1]
        h.make_node("Mul", ["conf3", "scale"], ["scaled"]),                       # [N,1,6]
        h.make_node("Add", ["scaled", "offset"], ["output0"]),
    ],
    "mean_box",
    [h.make_tensor_value_info("images", T.FLOAT, ["N", 3, "H", "W"])],
    [h.make_tensor_value_info("output0", T.FLOAT, ["N", 1, 6])],
    [
        h.make_tensor("axis1", T.INT64, [1], [1]),
        h.make_tensor("scale", T.FLOAT, [1, 1, 6], [0, 0, 0, 0, 1, 0]),
        h.make_tensor("offset", T.FLOAT, [1, 1, 6], [0, 0, 10, 10, 0, 0]),
    ],
)
model = h.make_model(graph, opset_imports=[h.make_opsetid("", 13)], ir_version=8)
onnx.checker.check_model(model, full_check=True)
onnx.save(model, os.path.join(os.path.dirname(os.path.abspath(__file__)), "mean_box.onnx"))
