#!/bin/sh
# Checks a built APK against the official one:  sh check.sh <Thru3D OpenXR apk> <built apk>
HERE=$(cd "$(dirname "$0")" && pwd -W)
SDK="$LOCALAPPDATA/Android/Sdk"; BT="$SDK/build-tools/36.0.0"
NM="$SDK/ndk/27.0.12077973/toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-nm.exe"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; T=$(cygpath -m "$T"); FAIL=0
ok() { if [ "$1" = 0 ]; then echo "ok    $2"; else echo "FAIL  $2"; FAIL=1; fi; }

"$BT/apksigner.bat" verify --min-sdk-version 29 "$2" >"$T/sign" 2>&1 & P1=$!
"$BT/zipalign.exe" -c -p 4 "$2" >/dev/null & P2=$!
"$BT/aapt.exe" dump xmltree "$1" AndroidManifest.xml | sed 's/ (line=[0-9]*)//' >"$T/old"
"$BT/aapt.exe" dump xmltree "$2" AndroidManifest.xml | sed 's/ (line=[0-9]*)//' >"$T/new"
"$BT/aapt.exe" dump badging "$2" >"$T/badging" 2>/dev/null
py -3 -I - "$1" "$2" "$T" "$HERE" <<'PY'
import re, sys, zipfile
old, new, tmp = zipfile.ZipFile(sys.argv[1]), zipfile.ZipFile(sys.argv[2]), sys.argv[3]
fail = []
def ok(good, what):
    print('ok   ' if good else 'FAIL ', what)
    if not good: fail.append(what)
LIB = 'lib/arm64-v8a/'
entries = lambda z: {i.filename: (i.CRC, i.file_size) for i in z.infolist() if not re.match(r'META-INF/[^/]+\.(SF|RSA|MF)$', i.filename)}
a, b = entries(old), entries(new)
ok(len(b) == len([i for i in new.infolist() if not re.match(r'META-INF/[^/]+\.(SF|RSA|MF)$', i.filename)]), 'no entry twice')
changed = sorted(n for n in a if n in b and b[n] != a[n])
added = sorted(set(b) - set(a))
removed = sorted(set(a) - set(b))
sys.path.insert(0, sys.argv[4])
sys.dont_write_bytecode = True
from faster_scripts import CHANGES
SCRIPTS = ['assets/scripts/' + n for n in ['depth_backend.gd', *CHANGES]]
ok(removed == sorted(n + e for n in SCRIPTS for e in ('c', '.remap')), f'removed entries: {removed}')
ok(changed == ['AndroidManifest.xml', LIB + 'libopenxr_loader.so', 'resources.arsc'], f'changed entries: {changed}')
ok(new.getinfo('resources.arsc').compress_type == zipfile.ZIP_STORED, 'resource table stored uncompressed')
ICONS = ['assets/vr_icon' + n + '.png' for n in ('', '_background', '_foreground')]
HIAI = ['assets/hiai/' + m + s + e for m in ('thru3d', 'zipdepth') for s in ('-320', '-384') for e in ('.blob', '.onnx')]
HIAI += [LIB + 'libt3ai' + n + '.so' for n in ('', '_enhance', '_ir', '_ir_build', '_ir_build_aipp', '_ir_infershape', '_model_compatible', '_tensor_impl')]
ok(added == sorted(ICONS + HIAI + ['classes5.dex', LIB + 'libopenxr_loader_hvr.so', LIB + 'libthru3d_hiai.so'] + SCRIPTS), f'added entries: {added}')
dex = b''.join(new.read(n) for n in added if n.endswith('.dex'))
for c in (b'Lcom/huawei/hvr/LibUpdateClient;', b'Lcom/thru3d/hvr/HvrWindow;'): ok(c in dex, c.decode())
open(tmp + '/shim.so', 'wb').write(new.read(LIB + 'libopenxr_loader.so'))
manifest = open(tmp + '/new', encoding='utf-8', errors='replace').read()
ok(manifest.count('com.huawei.android.vr.action.MAIN" (Raw') == 1, 'one component for the Huawei launch action')
for v in ('com.huawei.android.vr.application.mode', 'com.huawei.vr.application.freeDegree', 'com.huawei.android.permission.VR',
          'com.huawei.vrhandle.permission.DEVICE_MANAGER', 'com.huawei.hvrsdkserverapp', 'com.huawei.vrhandle'):
    ok(f'"{v}" (Raw' in manifest, v)
badging = open(tmp + '/badging', encoding='utf-8', errors='replace').read()
ok("targetSdkVersion:'30'" in badging and "sdkVersion:'29'" in badging, 'min SDK 29, target SDK 30')
lines = lambda n: [l.strip() for l in open(f'{tmp}/{n}', encoding='utf-8', errors='replace')]
from collections import Counter
gone = Counter(lines('old')) - Counter(lines('new'))
ok(sum(gone.values()) == 1 and 'targetSdkVersion' in next(iter(gone)), f'manifest lines lost: {dict(gone)}')
sys.exit(bool(fail))
PY
ok $? "contents and manifest"
"$NM" -D --defined-only "$T/shim.so" | sed 's/.* //' | sort >"$T/exports"
# What Godot 4.7 looks up in openxr_api.cpp and gives up without.
for f in AcquireSwapchainImage ApplyHapticFeedback AttachSessionActionSets BeginFrame BeginSession CreateAction CreateActionSet \
    CreateActionSpace CreateInstance CreateReferenceSpace CreateSession CreateSwapchain DestroyAction DestroyActionSet \
    DestroyInstance DestroySession DestroySpace DestroySwapchain EndFrame EndSession EnumerateApiLayerProperties \
    EnumerateEnvironmentBlendModes EnumerateInstanceExtensionProperties EnumerateReferenceSpaces EnumerateSwapchainFormats \
    EnumerateSwapchainImages EnumerateViewConfigurations EnumerateViewConfigurationViews GetActionStateBoolean \
    GetActionStateFloat GetActionStateVector2f GetCurrentInteractionProfile GetInstanceProcAddr GetInstanceProperties \
    GetReferenceSpaceBoundsRect GetSystem GetSystemProperties LocateSpace LocateViews PathToString PollEvent \
    ReleaseSwapchainImage ResultToString StringToPath SuggestInteractionProfileBindings SyncActions WaitFrame WaitSwapchainImage; do
    grep -qx "xr$f" "$T/exports" && { [ $f = GetInstanceProcAddr ] || grep -q "F(xr$f)" "$HERE/shim.cpp"; } || { echo "missing xr$f"; echo 1 >"$T/missing"; }
done
[ ! -e "$T/missing" ]; ok $? "every function Godot requires"
wait $P1; ok $? "signature"; wait $P2; ok $? "zip alignment"
exit $FAIL
