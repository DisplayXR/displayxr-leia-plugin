# Copyright 2026, Leia Inc / DisplayXR
# SPDX-License-Identifier: Apache-2.0
#
# DisplayXR Leia CNSDK plug-in (Android).
#
# Builds the CNSDK-backed display-processor as a shared library named
# `libdxrp050_leia_cnsdk.so`, matching the runtime's Android plug-in
# discovery convention (libdxrp<NNN>_<id>.so, where NNN is the
# probe-order and <id> matches the iface's `id` field). See
# `docs/specs/runtime/plugin-discovery.md` §3.2 in the runtime tree.
#
# The .so is meant to be dropped into the runtime APK's
# `jniLibs/<ABI>/` so the runtime's target_plugin_loader.c (PR #309)
# discovers it via dladdr-of-self + dirname enumeration at
# `xrCreateInstance` time.

if(NOT ANDROID)
    message(FATAL_ERROR "drv_leia_android is Android-only.")
endif()

# --- CNSDK ----------------------------------------------------------------
#
# CNSDK ships as an AAR + extracted SDK tree (headers + .so + cmake
# config). The expected layout matches what was previously consumed by
# the runtime POC's openxr_android/build.gradle CNSDK_AAR rule:
#
#   ${CNSDK_ROOT}/VERSION.txt
#   ${CNSDK_ROOT}/android/sdk-<ver>.aar
#   ${CNSDK_ROOT}/include/leia/{common,device,headTracking,sdk}/*.h
#   ${CNSDK_ROOT}/share/cmake/CNSDK/CNSDKConfig.cmake
#   ${CNSDK_ROOT}/lib/<ABI>/{libleiaCore-loader.so,libleiaSDK-jni.so}
#
# CI / dev set CNSDK_ROOT to the extracted release tree. Minimum 0.10.54:
# 0.7.28 predates the loader architecture below and fails at runtime with
# "Missing required service: InterlacingService".

if(NOT DEFINED CNSDK_ROOT)
    if(DEFINED ENV{CNSDK_ROOT})
        set(CNSDK_ROOT "$ENV{CNSDK_ROOT}")
    else()
        message(FATAL_ERROR
            "CNSDK_ROOT not set. Extract a CNSDK 0.10.54+ android release tree "
            "and set CNSDK_ROOT (CMake var or env var) to it.\n"
            "Source (private; needs LeiaInc org read access):\n"
            "  gh release download <tag> -R LeiaInc/CNSDK -p 'cnsdk-android-*.zip'\n"
            "The public leiainc.github.io copy is 0.7.28 and no longer works.")
    endif()
endif()
# Android NDK toolchain defaults CMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY,
# which restricts find_package to NDK sysroot dirs and ignores
# CMAKE_PREFIX_PATH outside that. Flip it to BOTH so the CNSDK install
# at ${CNSDK_ROOT} is searchable (matches the runtime APK's gradle
# cmake.arguments setup).
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
list(APPEND CMAKE_PREFIX_PATH "${CNSDK_ROOT}")
# Version-gated on purpose. The SDK ships CNSDKConfigVersion.cmake with
# AnyNewerVersion semantics, so this is a real, zero-cost minimum check:
# 0.7.28 is rejected (7 < 10), 0.10.54+ accepted. Cheaper and more accurate
# than parsing VERSION.txt, which is only the fallback below for zips that
# ever ship without it.
find_package(CNSDK 0.10.62 CONFIG REQUIRED)
if(EXISTS "${CNSDK_ROOT}/VERSION.txt")
    file(READ "${CNSDK_ROOT}/VERSION.txt" _cnsdk_ver)
    string(STRIP "${_cnsdk_ver}" _cnsdk_ver)
    if(_cnsdk_ver VERSION_LESS "0.10.62")
        message(FATAL_ERROR
            "CNSDK ${_cnsdk_ver} at ${CNSDK_ROOT} is too old. The loader "
            "architecture needs 0.10.54+, and the window-independent device-orientation "
            "detection (CNSDK #716) needs 0.10.62+ — without it a core hosted in a "
            "non-fullscreen window mis-detects orientation and the DP's weave "
            "framebuffer faults inside vkCreateFramebuffer.")
    endif()
    message(STATUS "Leia CNSDK ${_cnsdk_ver} at ${CNSDK_ROOT}")
else()
    message(STATUS "Leia CNSDK at ${CNSDK_ROOT} (no VERSION.txt)")
endif()

# CNSDK 0.10.x uses a loader architecture: CNSDK::leiaCore (umbrella) links
# the loader .so (libleiaCore-loader.so) which carries the public C-ABI +
# include dirs and dlopens the real core (which talks to the on-device Leia
# service). No more faceTrackingInApp/InService variant split — the runtime
# selects in-service via leia_core_init_configuration_set_face_tracking_runtime.
# (libleiaSDK-jni.so is loaded by the Java/service side at runtime; we bundle
# it into the runtime APK's jniLibs but don't link it here.)

# --- Plug-in target -------------------------------------------------------

set(DRV_LEIA_ANDROID_SOURCES
    leia_cnsdk.cpp
    leia_cnsdk.h
    leia_display_processor_cnsdk.cpp
    leia_display_processor_cnsdk.h
    leia_plugin_android.c
    # Stereo camera source (runtime ADR-043, XR_DXR_stereo_camera): the
    # tablet's logical stereo pair over NDK Camera2. The calib half is pure C
    # and host-tested (tests/test_stereo_camera_android_calib.c, Linux CI).
    leia_stereo_camera_android.cpp
    leia_stereo_camera_android.h
    leia_stereo_camera_android_calib.c
    leia_stereo_camera_android_calib.h
    # Spec v8 (modes, controls, stills): mode list, metering mapping, control
    # caps / request plan, capture results. Pure C, host-tested
    # (tests/test_stereo_camera_android_modes.c, Linux CI).
    leia_stereo_camera_android_modes.c
    leia_stereo_camera_android_modes.h
    # Spec v9 GPU frames: budget, eye rectangle vs the CPU pack, buffer-set /
    # token ledger. Pure C, host-tested (tests/test_stereo_camera_android_gpu.c,
    # Linux CI) against the CPU packer it shares (_pack.h).
    leia_stereo_camera_android_gpu.c
    leia_stereo_camera_android_gpu.h
    leia_stereo_camera_android_pack.h
    # The JPEG still's RGBA -> NV12 (NEON). Pure C, host-tested
    # (tests/test_stereo_camera_android_still.c, Linux CI); always -O2 (below).
    leia_stereo_camera_android_still.c
    leia_stereo_camera_android_still.h
    # The calibration app's user rotation (schema-1 record): parse, SHA-256 of
    # the factory block, checks. Pure C, host-tested
    # (tests/test_stereo_camera_android_user_calib.c, Linux CI).
    leia_stereo_camera_android_user_calib.c
    leia_stereo_camera_android_user_calib.h
    # The lens phase re-lock: the pairing shift follows the lenses' gap after
    # the lock decided. Pure C, host-tested
    # (tests/test_stereo_camera_android_relock.c, Linux CI).
    leia_stereo_camera_android_relock.c
    leia_stereo_camera_android_relock.h
    # The front pair on two separate capture sessions: route, failure policy,
    # pairing of two free-running streams, exposure follower. Pure C,
    # host-tested (tests/test_scam_separate.c, Linux CI).
    leia_scam_separate.c
    leia_scam_separate.h
    # Rate accounting for the in-app tracking feed (10 s WARN). Pure C,
    # host-tested (tests/test_tracking_feed_stats.c, Linux CI).
    leia_tracking_feed_stats.c
    leia_tracking_feed_stats.h
    # Wait-or-estimate policy of the fed frame's stamp. Pure C, host-tested
    # (tests/test_track_stamp_policy.c, Linux CI).
    leia_track_stamp_policy.c
    leia_track_stamp_policy.h
    # How long the viewer query reuses a "nobody is there" answer. Pure C,
    # host-tested (tests/test_noface_hold.c, Linux CI).
    leia_noface_hold.c
    leia_noface_hold.h
    # The head-roll fallback's quarter turn, measured per orientation. Pure C,
    # host-tested (tests/test_roll_frame.c, Linux CI).
    leia_roll_frame.c
    leia_roll_frame.h
    # How long the frame listener's last face is served after its detection.
    # Pure C, host-tested (tests/test_listener_fresh.c, Linux CI).
    leia_listener_fresh.c
    leia_listener_fresh.h
    # Hold the stereo camera's open while the runtime says the platform would
    # refuse it. Pure C, host-tested (tests/test_camera_access_gate.c, Linux CI).
    leia_camera_access_gate.c
    leia_camera_access_gate.h
    # Recorder of the fed tracking frames, in CNSDK's camera-trace formats (the
    # mirror latency rig's input for a take whose camera is the front pair).
    leia_stereo_camera_android_rec.cpp
    leia_stereo_camera_android_rec.h
    # Phase 2 of the front pair's pairing: the capture-gap estimate (gyroscope
    # ring, the eyes' band shift, the estimator, frame motion). The pure-C
    # halves are host-tested (tests/test_gyro_ring.c, test_scam_eye_shift.c,
    # test_scam_gap_est.c, test_scam_phase_gap.c, Linux CI); the two .cpp are
    # the sensor thread and the worker.
    leia_gyro_ring.c
    leia_gyro_ring.h
    leia_scam_eye_shift.c
    leia_scam_eye_shift.h
    leia_scam_gap_est.c
    leia_scam_gap_est.h
    leia_scam_frame_motion.c
    leia_scam_frame_motion.h
    leia_gyro_android.cpp
    leia_gyro_android.h
    leia_scam_gap_engine.cpp
    leia_scam_gap_engine.h
)

# Post-weave alpha-gate (#568) + pre-weave compose-under-bg (runtime#1073 T0)
# shaders compiled to SPIR-V headers. Ported
# verbatim from the desktop driver (src/drv_leia/shaders/). The runtime tree
# owns the spirv_shaders macro; it's available because the runtime is added as
# a subdirectory above (and glslangValidator runs on the host, not the target).
spirv_shaders(
    LEIA_ANDROID_SHADER_HEADERS
    SPIRV_VERSION 1.0
    SOURCES
        shaders/fullscreen_tri.vert
        shaders/alpha_gate.frag
        shaders/compose_under_bg.frag
)
list(APPEND DRV_LEIA_ANDROID_SOURCES ${LEIA_ANDROID_SHADER_HEADERS})

# --- Display-config bridge (stereo camera calibration) ---------------------
#
# The stereo camera reads the display config's "stereoCalibrations" from the
# display-config service itself (bind + readDisplayConfig, as the CNSDK core
# does) and watches the calibration app's DISPLAY_CONFIG_CHANGED broadcast.
# Both need a little Java (a ServiceConnection, a BroadcastReceiver): it is
# compiled here (javac + d8 from an Android SDK) into a dex the .so carries
# and loads with InMemoryDexClassLoader. Without the tools the plug-in builds
# without the bridge and logs why at run time (it then only sees the record
# through a CNSDK core of its process). DXR_LEIA_DCFG_BRIDGE=OFF forces that.
option(DXR_LEIA_DCFG_BRIDGE "Build the display-config bridge dex (needs javac + an Android SDK)" ON)
set(_dcfg_ok FALSE)
if(DXR_LEIA_DCFG_BRIDGE)
    find_package(Java COMPONENTS Development QUIET)
    set(_sdk_cands "$ENV{ANDROID_SDK_ROOT}" "$ENV{ANDROID_HOME}")
    if(DEFINED ANDROID_NDK)
        get_filename_component(_ndk_parent "${ANDROID_NDK}/../.." ABSOLUTE)
        list(APPEND _sdk_cands "${_ndk_parent}")
    endif()
    set(_android_jar "")
    set(_d8 "")
    foreach(_sdk IN LISTS _sdk_cands)
        if(_sdk STREQUAL "" OR NOT IS_DIRECTORY "${_sdk}/platforms" OR NOT IS_DIRECTORY "${_sdk}/build-tools")
            continue()
        endif()
        file(GLOB _jars "${_sdk}/platforms/android-*/android.jar")
        file(GLOB _d8s "${_sdk}/build-tools/*/d8")
        if(_jars AND _d8s)
            list(SORT _jars COMPARE NATURAL ORDER DESCENDING)
            list(SORT _d8s COMPARE NATURAL ORDER DESCENDING)
            list(GET _jars 0 _android_jar)
            list(GET _d8s 0 _d8)
            break()
        endif()
    endforeach()
    if(Java_JAVAC_EXECUTABLE AND _android_jar AND _d8)
        set(_dcfg_ok TRUE)
    else()
        message(WARNING "drv_leia_android: no javac / Android SDK (android.jar + d8) found "
                        "(javac='${Java_JAVAC_EXECUTABLE}', android.jar='${_android_jar}', d8='${_d8}'): "
                        "building WITHOUT the display-config bridge. Set ANDROID_SDK_ROOT to an SDK with "
                        "platforms/ and build-tools/.")
    endif()
endif()
if(_dcfg_ok)
    set(_dcfg_java "${CMAKE_CURRENT_SOURCE_DIR}/java/com/leia/displayxr/scam/DisplayConfigBridge.java")
    set(_dcfg_dir "${CMAKE_CURRENT_BINARY_DIR}/dcfg_bridge")
    set(_dcfg_c "${_dcfg_dir}/leia_dcfg_dex.c")
    add_custom_command(
        OUTPUT "${_dcfg_c}"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${_dcfg_dir}/classes" "${_dcfg_dir}/dex"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_dcfg_dir}/classes" "${_dcfg_dir}/dex"
        COMMAND "${Java_JAVAC_EXECUTABLE}" -source 1.8 -target 1.8 -Xlint:-options
                -bootclasspath "${_android_jar}" -d "${_dcfg_dir}/classes" "${_dcfg_java}"
        COMMAND ${CMAKE_COMMAND} "-DCLASSES=${_dcfg_dir}/classes" "-DD8=${_d8}" "-DJAR=${_android_jar}"
                "-DOUTDIR=${_dcfg_dir}/dex" -P "${CMAKE_CURRENT_SOURCE_DIR}/run_d8.cmake"
        COMMAND ${CMAKE_COMMAND} "-DIN=${_dcfg_dir}/dex/classes.dex" "-DOUT=${_dcfg_c}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_dex.cmake"
        DEPENDS "${_dcfg_java}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_dex.cmake"
                "${CMAKE_CURRENT_SOURCE_DIR}/run_d8.cmake"
        COMMENT "Building the display-config bridge dex"
        VERBATIM)
    list(APPEND DRV_LEIA_ANDROID_SOURCES "${_dcfg_c}")
    message(STATUS "drv_leia_android: display-config bridge ON (d8 ${_d8}, ${_android_jar})")
endif()
list(APPEND DRV_LEIA_ANDROID_SOURCES
    leia_display_config_android.cpp
    leia_display_config_android.h
)

# The still conversion runs over two 12.6 MP eyes: at -O0 (a Debug plug-in,
# paired with a Debug runtime) it took seconds. Optimise this one file in every
# build type; it holds no struct the runtime's ABI checks see.
set_source_files_properties(leia_stereo_camera_android_still.c PROPERTIES COMPILE_OPTIONS "-O2")
# The band shift (phase 2) runs about 12 times a second on its worker: same reason.
set_source_files_properties(leia_scam_eye_shift.c PROPERTIES COMPILE_OPTIONS "-O2")

add_library(dxrp050_leia_cnsdk SHARED ${DRV_LEIA_ANDROID_SOURCES})

# Build identity for the iface's .version (#47).
target_compile_definitions(dxrp050_leia_cnsdk PRIVATE DXR_PLUGIN_GIT_DESC="${DXR_PLUGIN_GIT_DESC}")
if(_dcfg_ok)
    target_compile_definitions(dxrp050_leia_cnsdk PRIVATE DXR_LEIA_HAVE_DCFG_DEX=1)
endif()

target_include_directories(dxrp050_leia_cnsdk PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}    # generated spirv headers (#568 alpha-gate)
)

target_link_libraries(dxrp050_leia_cnsdk
    PRIVATE
        # Runtime aux surface (consumed via FetchContent or local
        # checkout per top-level CMakeLists.txt).
        xrt-interfaces
        aux_util
        aux_os
        aux_math
        aux_vk
        # CNSDK 0.10.x umbrella target — pulls the loader .so + headers.
        # Face-tracking runs in the device's licensed Leia service (selected
        # via set_face_tracking_runtime(IN_SERVICE)); matching the device's
        # CNSDK 0.10.54 is what makes the service connection actually work
        # (0.7.28 mismatched: "Missing required service: InterlacingService").
        CNSDK::leiaCore
        # Android system libs. camera2ndk + mediandk: the stereo camera source
        # (NDK Camera2 + AImageReader); both are in every system image >= 24 and
        # the vendor core links them too.
        log
        android
        vulkan
        camera2ndk
        mediandk
        # dlopen of libjnigraphics.so (AImageDecoder, API 30+) for the JPEG stills.
        dl
)

# Debug-log + ATrace gating: when XRT_DEBUG_ANDROID_VERBOSE is defined,
# DXR_HW_DBG / DXR_ATRACE blocks compile in. Release builds drop them
# all. The runtime APK's Gradle Debug variant sets this; Release does
# not. For standalone CMake builds, pass -DXRT_DEBUG_ANDROID_VERBOSE=1
# on the cmake command line.

set_target_properties(dxrp050_leia_cnsdk PROPERTIES
    OUTPUT_NAME "dxrp050_leia_cnsdk"
    PREFIX "lib"            # libdxrp050_leia_cnsdk.so (matches discovery convention)
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# Single-symbol export discipline (plug-in discovery contract §4):
# only xrtPluginNegotiate should be in the dynamic symbol table.
# C_/CXX_VISIBILITY_PRESET=hidden only affects this target's own
# sources, not symbols pulled in from linked static libs (aux_util,
# aux_vk, jni glue, etc.). --exclude-libs,ALL applies a "hidden"
# visibility filter to ALL static libs, so their symbols stay
# private to this .so even if compiled with default visibility.
# XRT_PLUGIN_EXPORT on xrtPluginNegotiate keeps it explicitly visible.
if(ANDROID OR UNIX)
    target_link_options(dxrp050_leia_cnsdk PRIVATE "LINKER:--exclude-libs,ALL")
endif()
