# The Android build (64-bit ARM, Android 8 and later), included by
# CMakeLists.txt in place of the desktop targets.  See build_android.sh.
if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "SVMS on Android needs arm64-v8a, not ${ANDROID_ABI}")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include_directories("${SVMS_THIRD_PARTY_DIR}")
# Clang fuses a * b + c by itself on ARM, which rounds differently from the
# desktop builds; the kernels fuse where they mean to.
add_compile_options(-ffp-contract=off)

add_library(svms_core STATIC
    core/Core.cpp core/Launch.cpp core/KernelScalar.cpp core/KernelNEON.cpp core/Gpu.cpp
    synth/Config.cpp synth/SoundFont.cpp synth/SfzLoader.cpp)

# The library the players load: the KDMAPI functions and SVMS_GetInterface, the
# same ones as the Linux libsvmsapi.so.  It plays through AAudio on the v4 core.
add_library(svmsapi SHARED
    frontends/LinuxKDMAPI.cpp driver/ControlServer.cpp
    render/RenderKernels.cpp render/RenderWorkersPosix.cpp render/RenderDispatch.cpp)
target_compile_definitions(svmsapi PRIVATE SVMS_NO_GPU_STAGE)
target_compile_options(svmsapi PRIVATE -fvisibility=hidden)
target_link_libraries(svmsapi PRIVATE svms_core aaudio log)
target_link_options(svmsapi PRIVATE -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,max-page-size=16384)

if(BUILD_TESTING)
    add_executable(svms_v4_core_tests tests/V4CoreTests.cpp)
    target_link_libraries(svms_v4_core_tests PRIVATE svms_core)
    add_executable(svms_v4_core_bench tests/V4CoreBench.cpp)
    target_link_libraries(svms_v4_core_bench PRIVATE svms_core)
    add_executable(svms_android_live_smoke tests/AndroidLiveSmoke.cpp)
endif()
