extends RefCounted
## Huawei build: Thru3D's scripts/depth_backend.gd with an NPU choice added, which build.sh puts in place of the APK's
## compiled one. The shim (depth.cpp) reads the stored choice: with NPU the app behaves as for GPU, and the model the
## graphics chip would run goes to the Kirin NPU instead. NPU is the default.
## Where the 2D to 3D depth model runs (user plan, 2026-12-08): on the GPU with the slightly larger graph
## (384x224), or on CPU threads with the slightly smaller one (320x192; VideoDepthProfiles.kt). The default is
## the CPU on every headset but PICO Space Pro (user decision, 2026-12-10; main.gd's depth_gpu_default). An
## XR2 Gen 1 GPU cannot carry a depth map per film frame beside the eye buffers (PICO 4, 1080p24: 3-4 maps a
## second at 70 fps), and a Gen 2 GPU that is full loses its maps the same way: Quest 3, 4K60 at full size,
## 7 maps a second or none (HDR) on the GPU against 21-26 on the CPU, and picture quality modes fill it too.
## Either side can be chosen. One preference for videos, web pages, animated pictures and the quick depth map of still
## pictures (ZipDepth 512x512 on either side: PhotoDepthRuntime.kt), shown in the library, playback and web
## settings. Only a choice the user made is stored: without one the default follows the headset.
const KEY := "depth_backend"
const NPU := "npu"
const GPU := "gpu"
const CPU := "cpu"
const TITLE := "Depth model runs on"
const NPU_LABEL := "NPU · Kirin"
const GPU_LABEL := "GPU · larger"
const CPU_LABEL := "CPU · smaller"
const NPU_HINT := "The AI processor runs the larger depth model: the fastest choice, and it leaves the graphics chip to the picture. If it cannot run a model, the graphics chip does it."
const GPU_HINT := "The graphics chip runs a slightly larger depth model. For videos up to 1080p without picture quality modes; not recommended on older headsets."
const INFO := "NPU: the larger depth model on the AI processor, the fastest. GPU: a slightly larger depth model on the graphics chip, finer depth while the picture is light work. CPU: a slightly smaller one on the processor, which leaves the graphics chip to the picture: 4K, HDR and 60 fps videos and picture quality modes play smoother, and the headset runs a little warmer. Applies to videos, web pages and the quick conversion of pictures."
const CPU_HINT := "The processor runs a slightly smaller depth model and leaves the graphics chip to the picture. For 4K, HDR or 60 fps videos, or with picture quality modes on; the headset runs a little warmer."

static func default_value(_gpu_default: bool) -> String:
	return NPU

static func normalize(value: Variant, gpu_default: bool) -> String:
	return str(value) if value is String and value in [NPU, GPU, CPU] else default_value(gpu_default)

static func load_value(settings: ConfigFile, gpu_default: bool) -> String:
	return normalize(settings.get_value("video", KEY, ""), gpu_default)

static func choice(value: String) -> Dictionary:
	return {"key": KEY, "value": value, "choices": [
		{"value": NPU, "label": NPU_LABEL, "hint": NPU_HINT}, {"value": GPU, "label": GPU_LABEL, "hint": GPU_HINT}, {"value": CPU, "label": CPU_LABEL, "hint": CPU_HINT}]}

static func caption(value: String) -> String:
	return NPU_LABEL if value == NPU else CPU_LABEL if value == CPU else GPU_LABEL
