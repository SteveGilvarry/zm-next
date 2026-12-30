#!/usr/bin/env python3
"""Writes loudest_band_3d.onnx and loudest_band_4d.onnx, the models test_plugin.cpp
runs (needs `pip install onnx`).

Input is a spectrogram, [1,bands,frames] as CED takes it or [1,1,bands,frames] as
EfficientAT does. Output is 527 scores, like an AudioSet model's: the score of class
b is band b's mean over time, and classes past the last band score 0. The class with
the best score therefore says which band the plugin really found loudest.
"""
import os

import onnx
from onnx import TensorProto as T, helper as h

for dims, bands in ((["N", 64, "T"], 64), (["N", 1, 128, "T"], 128)):
    rank = len(dims)
    graph = h.make_graph(
        [
            h.make_node("ReduceMean", ["mel"], ["mean"], axes=[rank - 1], keepdims=0),
            h.make_node("Reshape", ["mean", "flat"], ["bands"]),
            h.make_node("Pad", ["bands", "pads"], ["scores"]),
        ],
        "loudest_band",
        [h.make_tensor_value_info("mel", T.FLOAT, dims)],
        [h.make_tensor_value_info("scores", T.FLOAT, ["N", 527])],
        [
            h.make_tensor("flat", T.INT64, [2], [-1, bands]),
            h.make_tensor("pads", T.INT64, [4], [0, 0, 0, 527 - bands]),
        ],
    )
    model = h.make_model(graph, opset_imports=[h.make_opsetid("", 13)], ir_version=8)
    onnx.checker.check_model(model, full_check=True)
    onnx.save(model, os.path.join(os.path.dirname(os.path.abspath(__file__)), f"loudest_band_{rank}d.onnx"))
