# Thru3D for the Huawei VR Glass

Repackages the official Thru3D OpenXR APK so that it runs on Huawei's OpenXR 1.0.3 runtime. `shim.cpp` replaces the
app's `libopenxr_loader.so` and translates between Godot 4.7 and Huawei's own loader.

**Status (2026-12-31): first start on a P40 Pro with VR Glass and the 6DoF kit works.** The library shows correctly in both
eyes (seen in a screenshot) and both controllers are detected. Not tested yet: wearing it, button use, playback, web, photos,
AI features, CF20, phone control.

- **Start Huawei VR Home first.** Otherwise the 6DoF kit is not found and the shim falls back to CF20 mode.
- **Heat is the main limit.** At 1440/1920 pixels per eye (app/output) it ran at about 42 fps. After about 8 minutes the
  battery was at 41 °C and Android held the GPU at its lowest speed. The sizes are now 1152/1552; their frame rate has not
  been measured on a cool phone.

## Build

From Git Bash:

```sh
sh build.sh <Thru3D OpenXR apk> <APKEditor.jar> <work dir>    # writes ../Thru3D-HUAWEI-<version>.apk
sh check.sh <Thru3D OpenXR apk> ../Thru3D-HUAWEI-<version>.apk
```

- APKEditor 1.4.9 is from https://github.com/REAndroid/APKEditor/releases
- Huawei's loader and `hvrbridge.jar` are taken from `F:/vr-sdks/HuaweiVR`, the OpenXR headers from
  `F:/HUAWEI_CV10_EVO/ports/Monado_CV10`, the compiler from the Android SDK (NDK 27.0.12077973, build-tools 36.0.0).
- The APK is signed with this PC's Android debug key.

What changes in the APK: the OpenXR loader, the manifest (Huawei launch action, metadata and permissions, target SDK 30),
and added files: Huawei's loader, `classes5.dex` and the 576x324 `assets/vr_icon*.png` that VR Home draws (without them it
stretches the phone icon). `check.sh` confirms that everything else is identical.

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
- The mpv build asks for 10 decoder images. ALVR got only 3 on this phone, so watch for playback that freezes.
- For private use: the APK holds Huawei's loader and Thru3D assets that are not under the GPL.
