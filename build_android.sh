#!/usr/bin/env sh
# Builds SVMS for Android phones:
#   ANDROID_NDK=/path/to/ndk ./build_android.sh        64-bit, Android 5+ -> build/android
#   ANDROID_NDK=/path/to/ndk ./build_android.sh arm32  32-bit, Android 4.1+ -> build/android32
# The 32-bit build needs NDK r22 or r23: later ones left Android 4.1 behind,
# earlier ones have no C++ filesystem.
set -eu

: "${ANDROID_NDK:?set ANDROID_NDK to the NDK folder (r22 or r23 for arm32, r27 or later otherwise)}"
out=build/android; abi=arm64-v8a; platform=android-21; neon=TRUE
if [ "${1:-}" = arm32 ]; then
    # NEON stays off outside the kernel, for the few ARMv7 chips without it.
    out=build/android32; abi=armeabi-v7a; platform=android-16; neon=FALSE
fi
cmake -S src -B "$out" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$abi" -DANDROID_PLATFORM="$platform" -DANDROID_ARM_NEON="$neon" \
    -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release
cmake --build "$out" --parallel "${SVMS_JOBS:-4}"
