#!/usr/bin/env sh
# Builds SVMS for Android phones (arm64-v8a, Android 8+) into build/android.
#   ANDROID_NDK=/path/to/ndk ./build_android.sh
set -eu

: "${ANDROID_NDK:?set ANDROID_NDK to the NDK folder (r27 or later)}"
cmake -S src -B build/android -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 \
    -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release
cmake --build build/android --parallel "${SVMS_JOBS:-4}"
