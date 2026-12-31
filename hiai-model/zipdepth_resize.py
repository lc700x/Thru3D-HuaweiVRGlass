"""zipdepth_resize.py <arctrl zipdepth_base_672x384_fp32.onnx> <out.onnx> <width> <height>
The same network at another input size: its Resize targets and its full-frame pooling window are rescaled."""
import sys
import onnx
from onnx import numpy_helper

model = onnx.load(sys.argv[1])
g = model.graph
width, height = int(sys.argv[3]), int(sys.argv[4])


def fit(h, w):
    assert h * height % 384 == 0 and w * width % 672 == 0, (h, w)
    return h * height // 384, w * width // 672


def rescale(tensor):
    a = numpy_helper.to_array(tensor).copy()
    a[2], a[3] = fit(int(a[2]), int(a[3]))
    tensor.CopyFrom(numpy_helper.from_array(a, tensor.name))


for value in (g.input[0], g.output[0]):
    dims = value.type.tensor_type.shape.dim
    dims[2].dim_value, dims[3].dim_value = height, width
del g.value_info[:]
sizes = {x for n in g.node if n.op_type == "Resize" and len(n.input) > 3 for x in n.input[3:]}
for tensor in g.initializer:
    if tensor.name in sizes:
        rescale(tensor)
for n in g.node:
    if n.op_type == "Constant" and n.output[0] in sizes:
        rescale(n.attribute[0].t)
    if n.op_type == "AveragePool":
        for a in n.attribute:
            if a.name == "kernel_shape" and list(a.ints) == [24, 42]:
                new = fit(24, 42)
                del a.ints[:]
                a.ints.extend(new)
onnx.checker.check_model(model, full_check=True)
onnx.save(model, sys.argv[2])
