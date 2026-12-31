"""mnn2onnx.py <mnn json dump> <out.onnx> - for the op set of Thru3D's depth models only; anything else is an error."""
import json, sys
import numpy as np
import onnx
from onnx import TensorProto as T, helper, numpy_helper

d = json.load(open(sys.argv[1], encoding="utf-8"))
names = d["tensorName"]
nodes, inits, const = [], [], {}   # const: tensor index -> value known at build time (sizes)
inputs = []

def init(name, arr):
    inits.append(numpy_helper.from_array(arr, name))
    return name

def node(op, ins, out, **attr):
    nodes.append(helper.make_node(op, ins, [out], name=out + "#" + op, **attr))

def use(i):
    if i in const and names[i] not in {x.name for x in inits}:
        init(names[i], const[i])
    return names[i]

shapes = {}
for o in d["oplists"]:
    t, m, i = o["type"], o.get("main"), o.get("inputIndexes", [])
    out_i = o["outputIndexes"][0]
    out = names[out_i]
    if t == "Input":
        inputs.append(helper.make_tensor_value_info(out, T.FLOAT, m["dims"]))
        shapes[out_i] = m["dims"]
    elif t == "Const":
        if m["dataType"] == "DT_HALF":
            v = np.frombuffer(bytes(x & 255 for x in m["uint8s"]), "<f2").astype(np.float32)
        else:
            key = {"DT_INT32": ("int32s", np.int32), "DT_FLOAT": ("float32s", np.float32)}[m["dataType"]]
            v = np.array(m.get(key[0], []), key[1])
        const[out_i] = v.reshape(m.get("dims", []))
    elif t == "ConvertTensor":
        node("Identity", [use(i[0])], out)
        shapes[out_i] = shapes.get(i[0])
    elif t == "Shape":
        const[out_i] = np.array(shapes[i[0]], np.int32)
    elif t == "StridedSlice":
        assert not any(m[k] for k in ("beginMask", "endMask", "ellipsisMask", "newAxisMask", "shrinkAxisMask"))
        data, begin, end, axes = (const[x] for x in i)   # fromType 1: same order as ONNX Slice
        assert m["fromType"] == 1 and list(axes) == [0] and len(begin) == 1
        const[out_i] = data[int(begin[0]):int(end[0])]
    elif t == "Concat":
        axis = m["axis"]
        if all(x in const for x in i):
            const[out_i] = np.concatenate([const[x] for x in i], axis)
        else:
            node("Concat", [use(x) for x in i], out, axis=axis)
            s = list(shapes[i[0]]); s[axis] = sum(shapes[x][axis] for x in i); shapes[out_i] = s
    elif t == "Interp":
        assert m["resizeType"] == 2 and not m["alignCorners"] and m["halfPixelCenters"] and len(i) == 2
        size = [int(v) for v in const[i[1]]][-2:]
        s = list(shapes[i[0]][:2]) + size
        node("Resize", [use(i[0]), "", "", init(out + "_sizes", np.array(s, np.int64))], out,
             mode="linear", coordinate_transformation_mode="half_pixel")
        shapes[out_i] = s
    elif t in ("Convolution", "ConvolutionDepthwise"):
        c, q = m["common"], m["quanParameter"]
        assert len(i) == 1 and q["type"] == 3, (out, q["type"])   # 3 = fp16 weights
        w = np.frombuffer(np.array(q["buffer"], np.int8).tobytes(), "<f2").astype(np.float32)
        group, co, ci = c["group"], c["outputCount"], c["inputCount"]
        if t == "ConvolutionDepthwise":
            group = ci = co
        shape = (co, ci // group, c["kernelY"], c["kernelX"])
        assert w.size == int(np.prod(shape)), (out, w.size, shape)
        assert c["padMode"] == "CAFFE"
        ins = [use(i[0]), init(out + "_w", w.reshape(shape)), init(out + "_b", np.array(m["bias"], np.float32))]
        raw = out + "_conv" if c["relu"] or c["relu6"] else out
        p, sx, sy, dx, dy = c["pads"], c["strideX"], c["strideY"], c["dilateX"], c["dilateY"]
        node("Conv", ins, raw, group=group, kernel_shape=[c["kernelY"], c["kernelX"]], strides=[sy, sx],
             dilations=[dy, dx], pads=[p[1], p[0], p[3], p[2]])
        if c["relu6"]:
            node("Clip", [raw, init(out + "_lo", np.float32(0)), init(out + "_hi", np.float32(6))], out)
        elif c["relu"]:
            node("Relu", [raw], out)
        h, wd = shapes[i[0]][2:]
        shapes[out_i] = [shapes[i[0]][0], co,
                         (h + p[0] + p[2] - dy * (c["kernelY"] - 1) - 1) // sy + 1,
                         (wd + p[1] + p[3] - dx * (c["kernelX"] - 1) - 1) // sx + 1]
    elif t == "BinaryOp":
        assert m["activationType"] in (0, 1), out   # 1 = fused ReLU
        a, b = i
        if a in const and b in const:
            f = {"ADD": np.add, "SUB": np.subtract, "MUL": np.multiply}[m["opType"]]
            const[out_i] = f(const[a], const[b])
        else:
            op = {"ADD": "Add", "SUB": "Sub", "MUL": "Mul", "REALDIV": "Div"}[m["opType"]]
            if m["activationType"]:
                node(op, [use(a), use(b)], out + "_sum")
                node("Relu", [out + "_sum"], out)
            else:
                node(op, [use(a), use(b)], out)
            sa = shapes.get(a, list(const[a].shape) if a in const else None)
            sb = shapes.get(b, list(const[b].shape) if b in const else None)
            shapes[out_i] = list(np.broadcast_shapes(tuple(sa), tuple(sb)))
    elif t == "UnaryOp":
        node({"SIGMOID": "Sigmoid"}[m["opType"]], [use(i[0])], out)
        shapes[out_i] = shapes[i[0]]
    elif t == "Reduction":
        assert m["operation"] == "MEAN" and m["keepDims"]
        node("ReduceMean", [use(i[0]), init(out + "_axes", np.array(m["dim"], np.int64))], out, keepdims=1)
        shapes[out_i] = [1 if k in m["dim"] else v for k, v in enumerate(shapes[i[0]])]
    elif t == "ReLU6":
        node("Clip", [use(i[0]), init(out + "_lo", np.float32(m["minValue"])),
                      init(out + "_hi", np.float32(m["maxValue"]))], out)
        shapes[out_i] = shapes[i[0]]
    else:
        raise SystemExit("unhandled op " + t)

# arctrl's HiAI exporter and builder have no Identity and no Clip
alias, rewritten = {}, []
values = {x.name: numpy_helper.to_array(x) for x in inits}
for n in nodes:
    ins = [alias.get(x, x) for x in n.input]
    del n.input[:]; n.input.extend(ins)
    if n.op_type == "Identity":
        alias[n.output[0]] = n.input[0]
    elif n.op_type == "Clip":
        x, out, hi = n.input[0], n.output[0], init(n.output[0] + "_one", np.array([values[n.input[2]]], np.float32))
        assert float(values[n.input[1]]) == 0
        rewritten += [helper.make_node("Relu", [x], [out + "_pos"], name=out + "#pos"),
                      helper.make_node("Sub", [x, hi], [out + "_over"], name=out + "#shift"),
                      helper.make_node("Relu", [out + "_over"], [out + "_excess"], name=out + "#excess"),
                      helper.make_node("Sub", [out + "_pos", out + "_excess"], [out], name=out + "#clip")]
    else:
        rewritten.append(n)
nodes = rewritten
for out_name in d["outputName"]:   # an output that was an Identity: its producer takes the name
    if out_name in alias:
        src = alias[out_name]
        for n in nodes:
            for seq in (n.input, n.output):
                for k, v in enumerate(seq):
                    if v == src:
                        seq[k] = out_name
used = {x for n in nodes for x in n.input}
inits = [x for x in inits if x.name in used]

outs = [n for n in d["outputName"]] if d.get("outputName") else [names[d["oplists"][-1]["outputIndexes"][0]]]
vi = [helper.make_tensor_value_info(n, T.FLOAT, shapes[names.index(n)]) for n in outs]
model = helper.make_model(helper.make_graph(nodes, "thru3d_depth", inputs, vi, inits),
                          opset_imports=[helper.make_opsetid("", 18)])
model.ir_version = 9
onnx.checker.check_model(model, full_check=True)
onnx.save(model, sys.argv[2])
print("saved", sys.argv[2], len(nodes), "nodes; inputs", [x.name for x in inputs], "outputs", outs,
      [shapes[names.index(n)] for n in outs])
