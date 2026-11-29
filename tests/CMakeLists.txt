cmake_minimum_required(VERSION 3.22)

# ---------------------------------------------------------------------------
# Catch2 v3 — pinned for build hermeticism; no system install assumed
# ---------------------------------------------------------------------------
FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG        v3.7.1
)
FetchContent_MakeAvailable(Catch2)

# Make catch_discover_tests available (lives in Catch2's extras/ directory)
list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)

# ---------------------------------------------------------------------------
# flam-tests executable — core engine sources only, no VST3/AU wrapper
# ---------------------------------------------------------------------------
juce_add_console_app(flam-tests PRODUCT_NAME "FLAM Tests")

# FLAM_ENGINE_SOURCES is the absolute-path list defined in the root
# CMakeLists.txt; it excludes Source/Plugin/ (the VST3/AU ABI wrapper).
target_sources(flam-tests
    PRIVATE
        smoke_test.cpp
        determinism_test.cpp    # FLA-53 / CTEST-2
        GoldenRenderTest.cpp    # FLA-56 / CTEST-5
        kit_demo_test.cpp       # flam-demo role mapping + sequence generation
        repository_variants_test.cpp   # repo index variants, selection, installs
        ${CMAKE_SOURCE_DIR}/Source/Repository/RepositoryManager.cpp
        engine_streaming_test.cpp   # streaming, sample-accurate timing, one-shot hits
        sample_rate_converter_test.cpp   # converter quality per tier, exactness, determinism
        dsp_test.cpp                # mixer DSP: block-size invariance, channels, heap calls
        AudioThreadAllocations.cpp  # heap-call counter for audio-thread scopes
        ${FLAM_DEMO_SOURCES}
        ${FLAM_ENGINE_SOURCES})

target_include_directories(flam-tests PRIVATE ${CMAKE_SOURCE_DIR}/Source)

target_compile_definitions(flam-tests
    PRIVATE
        JUCE_DISPLAY_SPLASH_SCREEN=0
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_STANDALONE_FILTER_WINDOW_USE_KIOSK_MODE=0
        # Engine sources compiled here count blocking waits and file opens on the render
        # path (Source/Core/RealtimeProbe.h); every other build compiles the probes out.
        FLAM_RT_PROBES=1
        # Lets the repository tests pump the message loop (runDispatchLoopUntil).
        JUCE_MODAL_LOOPS_PERMITTED=1
        # Path to Tests/Fixtures/ baked at compile time so GoldenRenderTest can
        # locate fixture assets regardless of working directory at runtime.
        FLAM_TEST_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/L1Tests/Fixtures")

# juce_audio_processors → juce_gui_extra → juce_gui_basics (transitive chain);
# all modules except juce_audio_plugin_client (the VST3/AU ABI wrapper).
target_link_libraries(flam-tests
    PRIVATE
        Catch2::Catch2WithMain
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_audio_formats
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_core
        juce::juce_cryptography     # RepositoryManager: SHA-256 of downloads
        juce::juce_data_structures
        juce::juce_dsp
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_gui_extra
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)

# Mirror yaml-cpp support from the main target when present
if(YAML_CPP_FOUND)
    target_include_directories(flam-tests PRIVATE ${YAML_CPP_INCLUDE_DIRS})
    target_compile_definitions(flam-tests PRIVATE FLAM_YAML_SUPPORT=1)
    if(DEFINED YAML_CPP_FETCHED)
        target_link_libraries(flam-tests PRIVATE yaml-cpp::yaml-cpp)
    else()
        target_link_libraries(flam-tests PRIVATE ${YAML_CPP_LIBRARIES})
    endif()
endif()

# Linux: juce_gui_basics pulls in X11 at link time
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(flam-tests PRIVATE JUCE_USE_PIPEWIRE=1)
    find_package(X11 REQUIRED)
    target_link_libraries(flam-tests PRIVATE
        ${X11_LIBRARIES}
        ${X11_Xrandr_LIB}
        ${X11_Xinerama_LIB}
        ${X11_Xext_LIB}
        ${X11_Xcursor_LIB})
endif()

catch_discover_tests(flam-tests)

# ---------------------------------------------------------------------------
# Kit variant tooling (tools/kit_resample.py, scripts/package_kit.py): Python
# unittest on small generated WAVs. Needs python3 >= 3.10 and ffmpeg.
# ---------------------------------------------------------------------------
find_package(Python3 3.10 COMPONENTS Interpreter QUIET)
find_program(FLAM_FFMPEG ffmpeg)
if(Python3_Interpreter_FOUND AND FLAM_FFMPEG)
    add_test(NAME kit_variant_tools
             COMMAND ${Python3_EXECUTABLE} -I -m unittest discover
                     -s ${CMAKE_CURRENT_SOURCE_DIR}/python -p "test_*.py" -v)
    set_tests_properties(kit_variant_tools PROPERTIES TIMEOUT 300)
else()
    message(STATUS "kit_variant_tools test skipped (needs python3 >= 3.10 and ffmpeg)")
endif()

# ---------------------------------------------------------------------------
# flam-plugin-tests — FlamAudioProcessor session save/restore, headless.
#
# The processor and editor translation units are compiled straight into a console app
# (no juce_audio_plugin_client), so tests construct FlamAudioProcessor directly and drive it
# like a host. The JucePlugin_* values below are the ones juce_add_plugin generates for the
# FLAM target; the editor is linked (createEditor references it) but never instantiated.
# ---------------------------------------------------------------------------
juce_add_console_app(flam-plugin-tests PRODUCT_NAME "FLAM Plugin Tests")

target_sources(flam-plugin-tests
    PRIVATE
        MixerStateTest.cpp
        PluginStateTest.cpp
        KitVariantSessionTest.cpp
        PluginRenderTest.cpp        # block splitting, layouts, offline rate rebuild, render mode
        AudioThreadAllocations.cpp  # heap-call counter for audio-thread scopes
        ${CMAKE_SOURCE_DIR}/Source/Plugin/PluginProcessor.cpp
        ${CMAKE_SOURCE_DIR}/Source/Plugin/PluginEditor.cpp
        ${CMAKE_SOURCE_DIR}/Source/Plugin/KitSession.cpp
        ${CMAKE_SOURCE_DIR}/Source/Plugin/KitLifecycle.cpp
        ${CMAKE_SOURCE_DIR}/Source/Repository/RepositoryManager.cpp
        ${FLAM_ENGINE_SOURCES})

target_include_directories(flam-plugin-tests PRIVATE ${CMAKE_SOURCE_DIR}/Source)

target_compile_definitions(flam-plugin-tests
    PRIVATE
        JUCE_DISPLAY_SPLASH_SCREEN=0
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_STANDALONE_FILTER_WINDOW_USE_KIOSK_MODE=0
        JucePlugin_Name="FLAM"
        JucePlugin_WantsMidiInput=1
        JucePlugin_ProducesMidiOutput=0
        JucePlugin_IsMidiEffect=0
        JucePlugin_Build_Standalone=0
        # Lets the listener test pump the message loop (runDispatchLoopUntil).
        JUCE_MODAL_LOOPS_PERMITTED=1)

target_link_libraries(flam-plugin-tests
    PRIVATE
        Catch2::Catch2WithMain
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_audio_formats
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_core
        juce::juce_cryptography
        juce::juce_data_structures
        juce::juce_dsp
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_gui_extra
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)

if(YAML_CPP_FOUND)
    target_include_directories(flam-plugin-tests PRIVATE ${YAML_CPP_INCLUDE_DIRS})
    target_compile_definitions(flam-plugin-tests PRIVATE FLAM_YAML_SUPPORT=1)
    if(DEFINED YAML_CPP_FETCHED)
        target_link_libraries(flam-plugin-tests PRIVATE yaml-cpp::yaml-cpp)
    else()
        target_link_libraries(flam-plugin-tests PRIVATE ${YAML_CPP_LIBRARIES})
    endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(flam-plugin-tests PRIVATE JUCE_USE_PIPEWIRE=1)
    target_link_libraries(flam-plugin-tests PRIVATE
        ${X11_LIBRARIES}
        ${X11_Xrandr_LIB}
        ${X11_Xinerama_LIB}
        ${X11_Xext_LIB}
        ${X11_Xcursor_LIB})
endif()

catch_discover_tests(flam-plugin-tests)
