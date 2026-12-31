# Thru3D for the Huawei VR Glass

Repackages the official Thru3D OpenXR APK so that it runs on Huawei's OpenXR 1.0.3 runtime. `shim.cpp` replaces the
app's `libopenxr_loader.so` and translates between Godot 4.7 and Huawei's own loader.

**Status (2026-12-31): runs on a P40 Pro with VR Glass and the 6DoF kit.** The library shows in both eyes and both
controllers are detected. A test film plays with hardware decoding, and AI depth runs on the Kirin NPU. Seeking, pause
and the player menu answer to keyboard keys. Not tested yet: wearing it, controller buttons, subtitles, SBS films, web,
photos, matting, CF20, phone control.

- **Start Huawei VR Home first.** Otherwise the 6DoF kit is not found and the shim falls back to CF20 mode.
- **Heat is the main limit.** At 1440/1920 pixels per eye (app/output) it ran at about 42 fps. After about 8 minutes the
  battery was at 41 °C and Android held the GPU at its lowest speed. The sizes are now 1152/1552; see
  [Speed](#speed) for their frame rate.

## Build

From Git Bash:

```sh
sh build.sh <Thru3D OpenXR apk> <APKEditor.jar> <work dir>    # writes ../Thru3D-HUAWEI-<version>.apk
sh check.sh <Thru3D OpenXR apk> ../Thru3D-HUAWEI-<version>.apk
```

- APKEditor 1.4.9 is from https://github.com/REAndroid/APKEditor/releases
- `../Thru3D-Media-Player` must hold the Thru3D sources of the same version as the APK. The build takes a few scripts
  from it and stops if the version differs or if a text it changes is not found exactly once.
- Huawei's loader and `hvrbridge.jar` are taken from `F:/vr-sdks/HuaweiVR`, the OpenXR headers from
  `F:/HUAWEI_CV10_EVO/ports/Monado_CV10`, the compiler from the Android SDK (NDK 27.0.12077973, build-tools 36.0.0).
- The APK is signed with this PC's Android debug key.

What changes in the APK: the OpenXR loader, the manifest (Huawei launch action, metadata and permissions, target SDK 30),
the depth menu script, the scripts changed for [speed](#speed), one value in the resource table (a black splash screen instead of a white one),
and added files: Huawei's loader, `classes5.dex` and the 576x324 `assets/vr_icon*.png` that VR Home draws (without them it
stretches the phone icon). `check.sh` confirms that everything else is identical.

## Depth on the NPU

The playback and library settings have a third choice under "Depth model runs on": **NPU · Kirin**, the default. It
runs the larger (384x224) model on the NPU. GPU and CPU run it with MNN as the official app does. A choice already
stored from an earlier build stays, so pick NPU once. `depth_backend.gd` is the app's menu script with that choice added.

`depth.cpp` hooks the app's MNN calls and, when NPU is chosen, hands the model to `libthru3d_hiai.so` (`hiai.cpp`), a
program that runs it through Huawei's HiAI. It is a separate process because inside the app the phone's
`libai_client.so` rejects the input buffers. If it fails, the model stays on MNN.

| Model | NPU, ms a frame |
|---|---|
| thru3d 384x224 | 36 |
| thru3d 320x192 | 31 |
| zipdepth 384x224 | 21 |
| zipdepth 320x192 | 15 |

- Times are from the command line with a hot phone. In the app, thru3d 384x224 took 39 ms, against 86 ms of inference
  on MNN at the same temperature (9.9 against 7.2 depth maps a second).
- On one picture the NPU matches ONNX Runtime on a PC with a correlation of 0.9995 or better.
- The ZipDepth weights are arctrl's, not Thru3D's. Its depth range is narrower than the app's own ZipDepth.
- The build also needs two folders beside this one. `arctrl-hiai` is a checkout of lc700x/arctrl (commit ee0e79f4) for
  the HiAI headers, libraries and graph builder. `hiai-model` holds the scripts below and the model files made with
  them, which are not in git. `hiai_private.py` renames the HiAI libraries so that the phone's older copies do not take
  their place, and needs Python 3 (`py -3`).

### Model files

Each model is `<name>.onnx` with its HiAI graph recipe `<name>.blob`. Run from the repository root in Git Bash, in a
Python environment with MNN 3.6.3, onnx 1.24.0, onnxruntime and numpy. `<work>` is an empty folder outside
`hiai-model`, because the build packs every `.onnx` and `.blob` in that folder.

```sh
unzip -j <Thru3D OpenXR apk> assets/depth-mnn/thru3d_depth.mnn assets/depth-mnn/thru3d_depth_cpu.mnn -d <work>
gh api "repos/lc700x/arctrl/contents/production/stereo-pipeline/src/main/assets/zipdepth_base_672x384_fp32.onnx?ref=ee0e79f43e166c365b3d341afa8bde27e606caea" \
    -H "Accept: application/vnd.github.raw" > <work>/zipdepth_672.onnx

for v in thru3d-384:thru3d_depth thru3d-320:thru3d_depth_cpu; do
    mnnconvert -f MNN --modelFile <work>/${v#*:}.mnn --JsonFile <work>/${v%:*}.json
    python hiai-model/mnn2onnx.py <work>/${v%:*}.json hiai-model/${v%:*}.onnx
    python hiai-model/cmp.py <work>/${v#*:}.mnn hiai-model/${v%:*}.onnx    # should differ by 0.00001 at most
done
python hiai-model/zipdepth_resize.py <work>/zipdepth_672.onnx hiai-model/zipdepth-384.onnx 384 224
python hiai-model/zipdepth_resize.py <work>/zipdepth_672.onnx hiai-model/zipdepth-320.onnx 320 192
for n in thru3d-384 thru3d-320 zipdepth-384 zipdepth-320; do
    python arctrl-hiai/scripts/export-hiai-ir-blob.py --onnx hiai-model/$n.onnx --output hiai-model/$n.blob
done
```

## Speed

Measured on 2026-12-31 with a 1080p film at 24 fps, 2D to 3D on the NPU, the display's 70 Hz, and the GPU limit at or
near 600 MHz:

| | Before | With the readback copy |
|---|---|---|
| Frame rate | 37-40 fps | 41-47 fps |
| Depth maps a second | 23 | 23 |

- **Readback copy** (`mapForReading` in `shim.cpp`): for each video frame the app reads the depth model's input out of a
  mapped GL buffer byte by byte, on the thread that draws. That memory is slow to read on this Mali, so the shim hands
  the app a normal copy. It saves about 5 ms for each video frame and the picture is the same.
- When the phone is hot it holds the GPU at 166 MHz, and then the GPU is the limit: 27 fps before the change. The final
  version was not measured in that state.
- `quietHuawei` drops the log lines of Huawei's SDK, which had grown to about 1000 a second again.
- **App scripts** (`faster_scripts.py`): playback is limited by the app's own scripts, which also worked for things that
  were not on screen. While a film plays with no menu, pointer or button in use, the pointer and hover checks run on every
  second frame. The hidden library, the closed photo viewer and other unused parts run on every fourth frame. A further
  film frame no longer lays the screen out again and redoes the background. How the picture is drawn is unchanged.
  The app's log no longer holds `render_cpu_ms` and `render_gpu_ms`, because timing the drawing costs time itself.

  | Film, GPU limit 600 MHz | Before | After |
  |---|---|---|
  | Flat, old and new taking turns every 12 s in one run | 37 fps | 50 fps |
  | Flat, one run each | about 42 fps | about 52 fps |
  | 2D to 3D, one run each | 43 fps | 56 fps |

  The first and last rows come from test builds with frame timers in the shim. The frame rate varies from run to run:
  in one run the new version held 70 fps, the display's limit, and in another it stayed between 45 and 62.
- Tried and not kept: 2x MSAA instead of 4x (about 1 fps, within the variation between runs), asking Huawei for the field
  of view only once (no gain), a smaller final image (no clear gain at 600 MHz, and less sharp), and moving the drawing
  thread to the fastest cores (the phone undoes it).
- To compare two versions, look at `/sys/class/devfreq/gpufreq/max_freq` during both runs. Just after an install the
  phone scans the APK for a minute or more, which takes a whole core.

## Install

The signature differs from the official app's, so Android refuses to install one over the other. Uninstalling the
official app deletes its data.

```sh
adb shell pm list packages com.wapok.thru3d    # is it there already?
adb install Thru3D-HUAWEI-0.20.15.apk
adb logcat -s HvrShim AndroidRuntime DEBUG     # do not add *:V
```

Start it from Huawei's VR home with the glasses connected.

## Controls

| | 6DoF kit | CF20 | Phone |
|---|---|---|---|
| Trigger | trigger | trigger | tap |
| A | A | touchpad click | - |
| B | B | back | back |
| Stick | stick | swipe | swipe |
| Grip, stick click, left hand | yes | - | - |

## Limits

- No passthrough: the glasses have no camera.
- Video is drawn into the eye images, because the runtime has no video layers.
- `kAppEyeSize` and `kEyeSize` at the top of `shim.cpp` set sharpness against speed. They are first guesses.
- Huawei's decoder has too few buffers for the app to keep its pictures, so the shim has mpv copy each one out
  (`mediacodec-copy`) and keeps the player to its RGBA copy. A video the decoder cannot play is decoded in software.
- For private use: the APK holds Huawei's loader and HiAI libraries and Thru3D assets that are not under the GPL.
