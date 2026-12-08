#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Regenerate coreml-conv.mlmodel. Requires coremltools; the checked-in model is the fixture."""

import hashlib
import pathlib
import sys

import coremltools as ct
import numpy as np
from coremltools.models import datatypes
from coremltools.models.neural_network import NeuralNetworkBuilder


def conv_weights(output_channels, input_channels, kernel, scale, offset):
    weights = np.zeros((kernel, kernel, input_channels, output_channels), dtype=np.float32)
    for y in range(kernel):
        for x in range(kernel):
            for ic in range(input_channels):
                for oc in range(output_channels):
                    weights[y, x, ic, oc] = scale * (1 + oc + ic + y + x) + offset
    return weights


def main():
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} OUTPUT.mlmodel")
    output = pathlib.Path(sys.argv[1])

    builder = NeuralNetworkBuilder(
        [("input", datatypes.Array(1, 8, 8))],
        [("output", datatypes.Array(1, 6, 6))],
    )
    builder.add_convolution(
        name="conv1",
        kernel_channels=1,
        output_channels=4,
        height=3,
        width=3,
        stride_height=1,
        stride_width=1,
        border_mode="valid",
        groups=1,
        W=conv_weights(4, 1, 3, 0.03125, -0.0625),
        b=[0.125, -0.125, 0.25, -0.25],
        has_bias=True,
        input_name="input",
        output_name="conv1",
    )
    builder.add_convolution(
        name="conv2",
        kernel_channels=4,
        output_channels=1,
        height=3,
        width=3,
        stride_height=1,
        stride_width=1,
        border_mode="valid",
        groups=1,
        W=conv_weights(1, 4, 3, 0.015625, -0.03125),
        b=[0.5],
        has_bias=True,
        input_name="conv1",
        output_name="output",
    )

    model = ct.models.MLModel(builder.spec)
    model.short_description = "Deterministic two-layer convolution for GPU numeric checks"
    model.save(str(output))
    print(f"{output} {hashlib.sha256(output.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    main()
