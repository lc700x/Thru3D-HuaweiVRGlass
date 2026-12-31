#!/bin/sh
# Builds ../Thru3D-HUAWEI-<version>.apk from the official Thru3D OpenXR APK. Run from Git Bash:
#   sh build.sh <Thru3D OpenXR apk> <APKEditor.jar> <work dir>
# Everything but the manifest, the OpenXR loader and the signature is kept as it is.
set -e
SRC=$1; JAR=$2; W=$3
HERE=$(cd "$(dirname "$0")" && pwd -W)
HVR=F:/vr-sdks/HuaweiVR
# For depth on the NPU: arctrl's HiAI sources and libraries (lc700x/arctrl at ee0e79f4), and the models made from
# Thru3D's MNN files (see README.md).
ARCTRL="$(dirname "$0")/../arctrl-hiai/production/stereo-pipeline/src/main"
MODELS="$(dirname "$0")/../hiai-model"
OPENXR=F:/HUAWEI_CV10_EVO/ports/Monado_CV10/src/external/openxr_includes
SDK="$LOCALAPPDATA/Android/Sdk"
BT="$SDK/build-tools/36.0.0"
CXX="$SDK/ndk/27.0.12077973/toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe"
LIB=lib/arm64-v8a
VERSION=$("$BT/aapt.exe" dump badging "$SRC" | sed -n "s/^package:.* versionName='\([^']*\)'.*/\1/p")
OUT="$HERE/../Thru3D-HUAWEI-$VERSION.apk"

rm -rf "$W/add" "$W/classes" "$W/manifest"
mkdir -p "$W/add/$LIB" "$W/classes" "$W/manifest"

"$CXX" --target=aarch64-linux-android29 -shared -fPIC -O2 -std=c++17 -static-libstdc++ -Wall \
    -fvisibility=hidden -Wl,-Bsymbolic -Wl,--no-undefined -Wl,-soname,libopenxr_loader.so -I"$OPENXR" "$HERE/shim.cpp" "$HERE/depth.cpp" \
    -o "$W/add/$LIB/libopenxr_loader.so" -llog -lEGL -lGLESv3 -landroid -ldl
cp "$HVR/openXRsdk/jni/arm64-v8a/libxr_loader.so" "$W/add/$LIB/libopenxr_loader_hvr.so"

CPP="$(cd "$ARCTRL/cpp" && pwd -W)"
py -3 -I "$HERE/hiai_private.py" "$CPP/../jniLibs/arm64-v8a" "$W/add/$LIB"
"$CXX" --target=aarch64-linux-android29 -fPIE -pie -O2 -std=c++20 -fvisibility=hidden -Dhiai=t3ai -Dge=t3 \
    -I"$CPP" -I"$CPP/hiai/include" "$HERE/hiai.cpp" \
    "$CPP/hiai_ir_graph_builder.cpp" "$CPP/onnx_initializer_reader.cpp" -o "$W/add/$LIB/libthru3d_hiai.so" \
    -L"$W/add/$LIB" -lt3ai -lt3ai_ir -lt3ai_ir_build -lt3ai_tensor_impl -llog
mkdir -p "$W/add/assets/hiai"
cp "$MODELS"/*.onnx "$MODELS"/*.blob "$W/add/assets/hiai/"

# Huawei's LibUpdateClient with its helpers, and HvrWindow, in a dex of their own after the app's.
(cd "$W/classes" && unzip -q "$HVR/HVRSDK_XrDemo/libs/hvrbridge.jar" 'com/huawei/hvr/*' 'com/huawei/dfx/*' 'com/huawei/automation/*')
javac -d "$W/classes" -cp "$SDK/platforms/android-34/android.jar" --release 8 "$HERE/HvrWindow.java" 2>"$W/javac.log" || { cat "$W/javac.log"; exit 1; }
DEX=classes$(($(unzip -l "$SRC" 'classes*.dex' | grep -c 'classes[0-9]*\.dex$') + 1)).dex
(cd "$W/classes" && "$BT/d8.bat" --release --lib "$SDK/platforms/android-34/android.jar" --min-api 29 --output . $(find . -name '*.class'))
mv "$W/classes/classes.dex" "$W/add/$DEX"

# The manifest is edited in a small APK that holds only it and the resource table.
py -3 -I -c "
import sys, zipfile
a = zipfile.ZipFile(sys.argv[1])
with zipfile.ZipFile(sys.argv[2], 'w', zipfile.ZIP_DEFLATED) as o:
    for n in ('AndroidManifest.xml', 'resources.arsc'): o.writestr(n, a.read(n))
" "$SRC" "$W/manifest/in.apk"
java -jar "$JAR" d -i "$W/manifest/in.apk" -o "$W/manifest/xml" >"$W/manifest/log" 2>&1
py -3 -I - "$W/manifest/xml/AndroidManifest.xml" <<'PY'
import re, sys
path = sys.argv[1]
s = open(path, encoding='utf-8').read()
def once(pattern, text):
    global s
    s, n = re.subn(pattern, lambda m: m.group(0) + text if text[0] == '\n' else text, s, flags=re.S)
    assert n == 1, (pattern, n)
# Huawei's VR service asks for the phone call state; from target 31 that needs a permission and crashes the app.
once(r'android:targetSdkVersion="\d+"', 'android:targetSdkVersion="30"')
# Only on the exported alias: VR Home shows a dark screen when two components answer.
once(r'<activity-alias android:name="com\.godot\.game\.GodotAppLauncher"[^>]*>', '''
      <intent-filter>
        <action android:name="com.huawei.android.vr.action.MAIN" />
        <category android:name="android.intent.category.DEFAULT" />
      </intent-filter>''')
once(r'<queries>', '''
    <package android:name="com.huawei.hvrsdkserverapp" />
    <package android:name="com.huawei.vrhandle" />''')
once(r'<application\b[^>]*>', '''
    <meta-data android:name="com.huawei.android.vr.application.mode" android:value="vr_only" />
    <meta-data android:name="com.huawei.vr.application.freeDegree" android:value="3dof|6dof" />''')
once(r'</application>', '''
  <uses-permission android:name="com.huawei.android.permission.VR" />
  <uses-permission android:name="com.huawei.vrhandle.permission.DEVICE_MANAGER" />''')
open(path, 'w', encoding='utf-8', newline='\n').write(s)
PY
java -jar "$JAR" b -i "$W/manifest/xml" -o "$W/manifest/out.apk" -f >>"$W/manifest/log" 2>&1
(cd "$W/add" && unzip -q ../manifest/out.apk AndroidManifest.xml)

# VR Home draws these 576x324 images, like Steam Link's; without them it stretches the phone icon.
ICONS="assets/vr_icon.png assets/vr_icon_background.png assets/vr_icon_foreground.png"
LOGO=F:/HuaweiVR-Thru3D/Thru3D-Media-Player/app/godot/branding/thru3d-logo-transparent.png
py -3 -I - "$LOGO" "$W/add/assets" <<'PY'
import os, sys
from PIL import Image
logo = Image.open(sys.argv[1]).convert('RGBA')
logo = logo.crop(logo.getchannel('A').point(lambda a: 255 if a > 8 else 0).getbbox())
logo = logo.resize((420, round(420 * logo.height / logo.width)), Image.LANCZOS)
back = Image.new('RGBA', (576, 324), (6, 20, 69, 255))  # thru3d-icon-background.svg
front = Image.new('RGBA', back.size, (0, 0, 0, 0))
front.paste(logo, ((576 - logo.width) // 2, (324 - logo.height) // 2))
os.makedirs(sys.argv[2], exist_ok=True)
for name, image in (('', Image.alpha_composite(back, front)), ('_background', back), ('_foreground', front)):
    image.save(os.path.join(sys.argv[2], 'vr_icon' + name + '.png'))
PY

# The "Depth model runs on" menu with an NPU choice, in place of the app's compiled script.
mkdir -p "$W/add/assets/scripts"
cp "$HERE/depth_backend.gd" "$W/add/assets/scripts/"
# Thru3D's own scripts with less idle work during playback. Their source must be of the same version as the APK.
APP="$HERE/../Thru3D-Media-Player/app/godot"
[ -d "$APP" ] || APP="$HERE/../app/godot" # this repository's own copy
grep -q "config/version=\"$VERSION\"" "$APP/project.godot" || { echo "the Thru3D sources are not version $VERSION"; exit 1; }
py -3 -I "$HERE/faster_scripts.py" "$APP/scripts" "$W/add/assets/scripts"
SCRIPTS=$(cd "$W/add" && find assets/scripts -name '*.gd')

# The launch theme gives the splash screen an image as its background. Android 12 takes only a colour there and shows
# white instead, so the one value is changed to black.
py -3 -I - "$SRC" "$W/add/resources.arsc" <<'PY'
import struct, sys, zipfile
table = zipfile.ZipFile(sys.argv[1]).read('resources.arsc')
# android:windowSplashScreenBackground = @mipmap/icon_background -> #ff000000
old = struct.pack('<IHBBI', 0x0101062c, 8, 0, 0x01, 0x7f0c0001)
assert table.count(old) == 1
open(sys.argv[2], 'wb').write(table.replace(old, struct.pack('<IHBBI', 0x0101062c, 8, 0, 0x1c, 0xff000000)))
PY

cp "$SRC" "$W/unsigned.apk"
(cd "$W/add" && "$BT/aapt.exe" remove ../unsigned.apk AndroidManifest.xml $LIB/libopenxr_loader.so \
        $(for f in $SCRIPTS; do echo ${f}c $f.remap; done) resources.arsc &&
    "$BT/aapt.exe" add ../unsigned.apk AndroidManifest.xml $LIB/libopenxr_loader.so $LIB/libopenxr_loader_hvr.so $LIB/libthru3d_hiai.so \
        $LIB/libt3ai*.so assets/hiai/* $SCRIPTS $DEX $ICONS) >/dev/null
# aapt would compress the resource table, and Android then refuses the APK.
py -3 -I -c "
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], 'a') as z: z.write(sys.argv[2], 'resources.arsc', zipfile.ZIP_STORED)
" "$W/unsigned.apk" "$W/add/resources.arsc"
"$BT/zipalign.exe" -f -p 4 "$W/unsigned.apk" "$W/aligned.apk"
rm "$W/unsigned.apk"
"$BT/apksigner.bat" sign --ks "$USERPROFILE/.android/debug.keystore" --ks-pass pass:android --out "$OUT" "$W/aligned.apk"
rm -f "$W/aligned.apk" "$OUT.idsig"
echo "built $OUT"
