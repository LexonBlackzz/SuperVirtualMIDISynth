cmake_minimum_required(VERSION 3.22)
project(SVMSPlugin VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Pass -DFETCHCONTENT_SOURCE_DIR_JUCE=<a JUCE checkout> to skip the download.
include(FetchContent)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.17-security
    GIT_SHALLOW ON)
FetchContent_MakeAvailable(JUCE)

# The plugin drives the engine through SVMSAPI.dll's offline sessions and
# loads it from its own folder at run time, so the engine is not compiled here.
set(SVMS_API_DLL "${CMAKE_CURRENT_SOURCE_DIR}/../../build/V3/bin/SVMSAPI.dll"
    CACHE FILEPATH "SVMSAPI.dll copied into the VST3 bundle")

juce_add_plugin(SVMS
    COMPANY_NAME "SVMS"
    PLUGIN_MANUFACTURER_CODE Svms
    PLUGIN_CODE Svmi
    FORMATS VST3
    PRODUCT_NAME "SuperVirtualMIDISynth"
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT FALSE
    VST3_CATEGORIES Instrument Synth)

target_sources(SVMS PRIVATE SvmsPlugin.cpp)
target_include_directories(SVMS PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_definitions(SVMS PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    NOMINMAX)
target_link_libraries(SVMS PRIVATE
    juce::juce_audio_utils
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)

if(EXISTS "${SVMS_API_DLL}")
    # A target of its own so a rebuilt engine is copied even when the plugin
    # does not relink; the host check depends on it, so build.bat runs it.
    add_custom_target(svms_api_copy
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${SVMS_API_DLL}"
                "$<TARGET_FILE_DIR:SVMS_VST3>/SVMSAPI.dll"
        VERBATIM)
    add_dependencies(svms_api_copy SVMS_VST3)
else()
    message(WARNING "SVMSAPI.dll not found at ${SVMS_API_DLL}: build the engine first "
                    "or copy it into the VST3 bundle by hand.")
endif()

# Headless host check: loads the built VST3, plays notes, checks onset timing and automation.
juce_add_console_app(svms_vst_check PRODUCT_NAME "svms_vst_check")
target_sources(svms_vst_check PRIVATE HostCheck.cpp)
target_compile_definitions(svms_vst_check PRIVATE
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 NOMINMAX)
if(TARGET svms_api_copy)
    add_dependencies(svms_vst_check svms_api_copy)
endif()
target_link_libraries(svms_vst_check PRIVATE
    juce::juce_audio_processors juce::juce_recommended_config_flags)
