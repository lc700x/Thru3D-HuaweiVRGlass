#pragma once
#include <android/asset_manager.h>

// Puts Thru3D's video depth models on the NPU. Call once, before the app uses them.
void hookDepth(AAssetManager *assets, const char *filesDir);
// Points one library's imported function at another.
bool hookImports(const char *library, const char *symbol, void *mine);
