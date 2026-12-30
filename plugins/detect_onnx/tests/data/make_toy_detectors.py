#!/usr/bin/env python3
"""Writes the toy_*.onnx models the detector tests run (needs `pip install onnx`).

Each detector has the inputs and outputs of a real export, for 64x64 pictures, and gives fixed
boxes. The first object's score comes from the mean of the first colour plane, so it
says how the picture was normalised and in which colour order it arrived.
"""
import math
import os

import onnx
from onnx import TensorProto as T, helper as h

HERE = os.path.dirname(os.path.abspath(__file__))
NET = 64


def save(name, nodes, inputs, outputs, constants):
    graph = h.make_graph(nodes, name, inputs, outputs, constants)
    model = h.make_model(graph, opset_imports=[h.make_opsetid("", 13)], ir_version=8)
    onnx.checker.check_model(model, full_check=True)
    onnx.save(model, os.path.join(HERE, name + ".onnx"))


def floats(name, shape, values):
    return h.make_tensor(name, T.FLOAT, shape, values)


def ints(name, values):
    return h.make_tensor(name, T.INT64, [len(values)], values)


def picture(name, batch):
    return h.make_tensor_value_info(name, T.FLOAT, [batch, 3, NET, NET])


# D-FINE: a car in the middle half of the picture, scored by the red plane, and a
# person in the top left corner, scored by the blue one.
save(
    "toy_dfine",
    [
        h.make_node("ReduceMean", ["images"], ["mean"], axes=[2, 3], keepdims=0),   # [N,3]
        h.make_node("Gather", ["mean", "red_blue"], ["scores"], axis=1),            # [N,2]
        h.make_node("Shape", ["scores"], ["n2"]),
        h.make_node("Expand", ["classes", "n2"], ["labels"]),
        h.make_node("Cast", ["orig_target_sizes"], ["size"], to=T.FLOAT),
        h.make_node("Concat", ["size", "size"], ["size4"], axis=1),
        h.make_node("Unsqueeze", ["size4", "axis1"], ["size14"]),                   # [N,1,4]
        h.make_node("Mul", ["size14", "corners"], ["boxes"]),                       # [N,2,4]
    ],
    [picture("images", "N"), h.make_tensor_value_info("orig_target_sizes", T.INT64, ["N", 2])],
    [
        h.make_tensor_value_info("labels", T.INT64, ["N", 2]),
        h.make_tensor_value_info("boxes", T.FLOAT, ["N", 2, 4]),
        h.make_tensor_value_info("scores", T.FLOAT, ["N", 2]),
    ],
    [
        ints("red_blue", [0, 2]),
        ints("axis1", [1]),
        h.make_tensor("classes", T.INT64, [1, 2], [2, 0]),
        floats("corners", [1, 2, 4], [0.25, 0.25, 0.75, 0.75, 0, 0, 0.25, 0.5]),
    ],
)

# RF-DETR: a car (3 in COCO's own numbers) in the middle, whose logit is the mean of
# the first plane. Slot 12 is a number COCO never used, and must be ignored.
SLOTS = 91
base = [-20.0] * (2 * SLOTS)
base[3] = 0.0
base[SLOTS + 12] = 50.0
take = [0.0] * (2 * SLOTS)
take[3] = 1.0
save(
    "toy_rfdetr",
    [
        h.make_node("ReduceMean", ["input"], ["mean"], axes=[2, 3], keepdims=0),    # [N,3]
        h.make_node("Gather", ["mean", "first"], ["m"], axis=1),                    # [N,1]
        h.make_node("Unsqueeze", ["m", "axis1"], ["m3"]),                           # [N,1,1]
        h.make_node("Mul", ["m3", "take"], ["only"]),                               # [N,2,91]
        h.make_node("Add", ["only", "base"], ["labels"]),
        h.make_node("Mul", ["m3", "zero"], ["zeros"]),                              # [N,2,4]
        h.make_node("Add", ["zeros", "places"], ["dets"]),
    ],
    [picture("input", "N")],
    [
        h.make_tensor_value_info("dets", T.FLOAT, ["N", 2, 4]),
        h.make_tensor_value_info("labels", T.FLOAT, ["N", 2, SLOTS]),
    ],
    [
        ints("first", [0]),
        ints("axis1", [1]),
        floats("take", [1, 2, SLOTS], take),
        floats("base", [1, 2, SLOTS], base),
        floats("zero", [1, 2, 4], [0.0] * 8),
        floats("places", [1, 2, 4], [0.5, 0.5, 0.5, 0.25] * 2),
    ],
)

# YOLOX: one picture at a time. A car at x 4 to 20, y 8 to 32, found by two
# neighbouring cells of the 8 pixel grid: the second scores half and is a duplicate.
CELLS = sum((NET // s) ** 2 for s in (8, 16, 32))
COLUMNS = 85
rows = [0.0] * (CELLS * COLUMNS)
score = [0.0] * (CELLS * COLUMNS)
for cell, cx, objectness in ((2 * 8 + 1, 0.5, 1.0), (2 * 8 + 2, -0.5, 0.5)):
    at = cell * COLUMNS
    rows[at:at + 5] = [cx, 0.5, math.log(2), math.log(3), objectness]
    score[at + 5 + 2] = 1 / 255
save(
    "toy_yolox",
    [
        h.make_node("ReduceMean", ["images"], ["mean"], axes=[2, 3], keepdims=0),   # [1,3]
        h.make_node("Gather", ["mean", "first"], ["m"], axis=1),                    # [1,1]
        h.make_node("Unsqueeze", ["m", "axis1"], ["m3"]),
        h.make_node("Mul", ["m3", "score"], ["scored"]),
        h.make_node("Add", ["scored", "rows"], ["output"]),
    ],
    [picture("images", 1)],
    [h.make_tensor_value_info("output", T.FLOAT, [1, CELLS, COLUMNS])],
    [ints("first", [0]), ints("axis1", [1]), floats("score", [1, CELLS, COLUMNS], score),
     floats("rows", [1, CELLS, COLUMNS], rows)],
)

# YOLO-seg: whatever the picture, class 0 fills the middle of the left half and class 1
# that of the right, and both masks are solid. Two classes, one mask plane, eight slots.
SLOTS = 8
rows = [0.0] * (7 * SLOTS)
for slot, column in enumerate(([16, 32, 16, 32, 0.9, 0, 5], [48, 32, 16, 32, 0, 0.8, 5])):
    for k, v in enumerate(column):
        rows[k * SLOTS + slot] = v
save(
    "toy_seg",
    [
        h.make_node("ReduceMean", ["images"], ["mean"], axes=[1, 2, 3], keepdims=0),   # [1]
        h.make_node("Mul", ["mean", "zero"], ["nothing"]),
        h.make_node("Add", ["nothing", "rows"], ["output0"]),
        h.make_node("Add", ["nothing", "solid"], ["output1"]),
    ],
    [picture("images", 1)],
    [
        h.make_tensor_value_info("output0", T.FLOAT, [1, 7, SLOTS]),
        h.make_tensor_value_info("output1", T.FLOAT, [1, 1, 16, 16]),
    ],
    [floats("zero", [1], [0.0]), floats("rows", [1, 7, SLOTS], rows), floats("solid", [1, 1, 16, 16], [1.0] * 256)],
)
