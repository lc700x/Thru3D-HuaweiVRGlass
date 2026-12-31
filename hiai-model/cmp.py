"""cmp.py <model.mnn> <model.onnx> - same inputs through MNN (CPU, high precision) and ONNX Runtime."""
import sys
import numpy as np, onnxruntime as ort, MNN
rt = MNN.nn.create_runtime_manager(({"backend": "CPU", "precision": "high", "numThread": 4},))
net = MNN.nn.load_module_from_file(sys.argv[1], ["src"], ["depth"], runtime_manager=rt)
sess = ort.InferenceSession(sys.argv[2], providers=["CPUExecutionProvider"])
rng = np.random.default_rng(42)

h, w = [int(v) for v in sess.get_inputs()[0].shape[2:]]
yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
tests = {"noise": rng.random((1, 3, h, w), np.float32),
         "gradient": np.stack([xx / (w - 1), yy / (h - 1), (xx + yy) / (w + h - 2)])[None],
         "blocks": rng.random((1, 3, h // 32, w // 32), np.float32).repeat(32, 2).repeat(32, 3)}
for name, x in tests.items():
    v = MNN.expr.const(x.astype(np.float32), list(x.shape), MNN.expr.NCHW)
    y = net.forward([v])[0]
    y = MNN.expr.convert(y, MNN.expr.NCHW)
    a = np.array(y.read())
    b = sess.run(None, {"src": x.astype(np.float32)})[0]
    print(name, a.shape, b.shape, "mnn range %.4f..%.4f" % (a.min(), a.max()),
          "max|diff|/range %.5f" % (np.abs(a - b).max() / (a.max() - a.min())))
