# Copyright 2026, Leia Inc / DisplayXR
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.22)
project(
    DisplayXR-LeiaSR
    VERSION 1.0.6
    LANGUAGES C CXX
    DESCRIPTION "DisplayXR Leia SR display-processor plug-in"
)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Four targets: Windows / Leia SR (drv_leia), Android / Leia CNSDK
# (drv_leia_android), Linux desktop (drv_leia_linux, stub or srSDK Vulkan
# weaver, see docs/leia-linux-sdk-contract.md) and macOS (drv_leia_macos,
# srSDK Metal weaver). The Android arm was accidentally dropped by the v1.17.0
# re-pin (29fabc7) — restored here.
set(DXR_LINUX_DESKTOP FALSE)
if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT WIN32)
    set(DXR_LINUX_DESKTOP TRUE) # CMake-side twin of the XRT_OS_LINUX && !XRT_OS_ANDROID code gate
endif()
set(DXR_MACOS FALSE)
if(APPLE AND NOT IOS)
    set(DXR_MACOS TRUE)
endif()
if(NOT WIN32 AND NOT ANDROID AND NOT DXR_LINUX_DESKTOP AND NOT DXR_MACOS)
    message(FATAL_ERROR
        "The Leia plug-in supports four targets:\n"
        "  - Windows / Leia SR (DisplayXR-LeiaSR.dll, drv_leia)\n"
        "  - Android / Leia CNSDK (libdxrp050_leia_cnsdk.so, drv_leia_android)\n"
        "  - Linux desktop (DisplayXR-LeiaSR.so, drv_leia_linux)\n"
        "  - macOS / Leia SR Metal weaver (DisplayXR-LeiaSR.dylib, drv_leia_macos)\n"
        "Configured platform is none of these.")
endif()

if(NOT DEFINED BUILD_NUM)
    set(BUILD_NUM "0")
endif()

# --- Plug-in build identity (#47) ----------------------------------------
#
# git-describe baked into the iface's `.version` so every consumer — the
# runtime's loader log, `displayxr-cli info`, the Android diagnostics
# dashboard (runtime#558) — can tell WHICH plug-in build is loaded. The
# Android .so is hand-dropped into the runtime's untracked jniLibs, so a
# stale binary is otherwise invisible (it cost a debugging session when a
# pre-#522 .so silently reported MANAGED-only eye tracking).
# List uncommitted files so a FATAL below can say WHAT was dirty rather than
# just that something was -- the v2.6.3 investigation had to infer it.
execute_process(
    COMMAND git status --porcelain
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE DXR_PLUGIN_DIRTY_FILES
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
#
# OVERRIDE (#203). A caller that KNOWS the identity may supply it via the
# `DXR_PLUGIN_GIT_DESC` environment variable, and we take it verbatim.
#
# This exists because the release path cannot use `git describe` here: the
# signing runner patches this file's `VERSION` line from the tag *before*
# configuring, so by the time CMake runs the tree is legitimately modified and
# `--dirty` fires on a build that IS the tag. That shipped as `v2.6.3-dirty` --
# an identity that cannot be traced to a commit, which is the one job this
# field has. The runner now captures the describe BEFORE patching and passes it
# in here.
if(DEFINED ENV{DXR_PLUGIN_GIT_DESC} AND NOT "$ENV{DXR_PLUGIN_GIT_DESC}" STREQUAL "")
    set(DXR_PLUGIN_GIT_DESC "$ENV{DXR_PLUGIN_GIT_DESC}")
    message(STATUS "Plug-in version (iface .version): ${DXR_PLUGIN_GIT_DESC} [from DXR_PLUGIN_GIT_DESC]")
else()
    execute_process(
        COMMAND git describe --tags --always --dirty
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE DXR_PLUGIN_GIT_DESC
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(NOT DXR_PLUGIN_GIT_DESC)
        set(DXR_PLUGIN_GIT_DESC "v${PROJECT_VERSION}")
    endif()
    message(STATUS "Plug-in version (iface .version): ${DXR_PLUGIN_GIT_DESC}")
endif()

# FAIL CLOSED on a release build (#203). A dirty identity is normal and useful
# locally, so it is only a warning there -- but a released artifact whose
# version says "does not correspond to any commit" is not shippable, and the
# v2.6.3 one survived CI, a signing run, a bundle build and an install without
# anyone reading the string. `DXR_RELEASE_BUILD=1` is set by the signing runner.
if(DXR_PLUGIN_GIT_DESC MATCHES "-dirty$")
    if(DEFINED ENV{DXR_RELEASE_BUILD} AND NOT "$ENV{DXR_RELEASE_BUILD}" STREQUAL "0")
        message(FATAL_ERROR
            "refusing to build a RELEASE from a dirty tree: plug-in identity would ship as "
            "'${DXR_PLUGIN_GIT_DESC}', which cannot be traced to a commit (#203). Either build "
            "from a clean checkout, or pass the true identity in DXR_PLUGIN_GIT_DESC. "
            "Uncommitted changes:
${DXR_PLUGIN_DIRTY_FILES}")
    else()
        message(WARNING
            "plug-in identity is '${DXR_PLUGIN_GIT_DESC}' -- this build does not correspond to "
            "any commit. Fine for local work; it must never reach a release (#203).")
    endif()
endif()

# --- Runtime dependency -------------------------------------------------
#
# The plug-in DLL consumes the runtime's public ABI (xrt/xrt_plugin.h,
# xrt/xrt_api.h, aux/util/*, aux/math/*, aux/os/*, aux/vk/*) and links
# against DisplayXRClient.lib (the runtime DLL's import lib).
#
# Two modes:
#   - DXR_RUNTIME_SOURCE_DIR set to a local checkout: fast dev iteration
#     and the user's joint-test path (issue #263 plan A6).
#   - Otherwise, FetchContent fetches DXR_RUNTIME_GIT_TAG from GitHub.
#
# Post-#263 the runtime tree no longer carries any drv_leia source, so
# there's no conflict to gate against here — the runtime always builds
# vendor-source-clean.

if(DXR_MACOS)
    # macOS runtime defaults — the set the runtime's own scripts/build_macos.sh
    # passes, as cache defaults so the runtime subdir configures identically.
    # CLI stays ON: displayxr-cli selftest / info / displays is the headless
    # validation vehicle for this arm too.
    set(XRT_MODULE_CLI ON CACHE BOOL "displayxr-cli selftest vehicle (leia-plugin macOS default)")
    set(XRT_BUILD_DRIVER_QWERTY ON CACHE BOOL "macOS default (leia-plugin, matches build_macos.sh)")
    foreach(_dxr_off
            XRT_FEATURE_SERVICE
            XRT_FEATURE_DEBUG_GUI
            XRT_FEATURE_WINDOW_PEEK
            XRT_HAVE_SDL2
            XRT_HAVE_OPENCV
            XRT_HAVE_LIBUSB
            XRT_BUILD_DRIVER_EUROC)
        set(${_dxr_off} OFF CACHE BOOL "macOS default (leia-plugin, matches build_macos.sh)")
    endforeach()
endif()

if(DXR_LINUX_DESKTOP)
    # Headless-Linux runtime defaults — the exact set the runtime's own
    # scripts/build_linux.sh passes, as cache defaults so any invocation
    # (CI container, dev box, bare cmake) configures the runtime subdir
    # identically. CLI stays ON: displayxr-cli selftest is the Track A
    # validation vehicle.
    set(XRT_MODULE_CLI ON CACHE BOOL "displayxr-cli selftest vehicle (leia-plugin Linux default)")
    foreach(_dxr_off
            XRT_FEATURE_SERVICE
            XRT_BUILD_DRIVER_QWERTY
            XRT_FEATURE_DEBUG_GUI
            XRT_FEATURE_WINDOW_PEEK
            XRT_HAVE_SDL2
            XRT_HAVE_OPENCV
            XRT_HAVE_LIBUSB
            XRT_BUILD_DRIVER_EUROC)
        set(${_dxr_off} OFF CACHE BOOL "headless Linux default (leia-plugin)")
    endforeach()
endif()

# Runtime ABI pins. Declared OUTSIDE the fetch/local-checkout branch below
# because they are the plug-in's ABI pairing statement, not merely a
# FetchContent argument: installer/CMakeLists.txt derives the installer's
# minimum-runtime floor from DXR_RUNTIME_GIT_TAG, and that floor must exist
# in both build shapes (fetched pin AND local DXR_RUNTIME_SOURCE_DIR).
# Keep both as literal quoted strings — the rule-5 CI self-check greps for
# `DXR_RUNTIME_GIT_TAG\s+"([^"]+)"` and a computed value would defeat it.
#
# Pinned to displayxr-runtime v2.8.0. That tag is the first runtime that ships the
# append-only D3D11 DP vtable slot 21 `get_backend_state` (runtime#1062/#1064)
# whose implementation is guarded on XRT_DP_D3D11_HAS_BACKEND_STATE: built
# against an older runtime the guard compiles the slot OUT, and the SR-restart
# self-heal still works (the ~1 Hz poll in process_atlas arms it) but the
# runtime cannot SEE the backend state — no `dp=` in the service [HEALTH] line
# and no forced DP recreate for a plug-in that reports STALE. v2.8.0 also
# carries slot 20 `set_window` (runtime#1008, XRT_DP_D3D11_HAS_SET_WINDOW),
# which the previous v2.7.0 pin existed for and which keeps the in-place weaver
# re-bind on focus changes. Both slots are appended, and v2.8.0 reports the same
# plug-in ABI major (v5) as v2.7.0, so this re-pin adds capability without
# moving a single existing slot. The ABI floor it encodes is plugin ABI
# v5 (vk_bundle ABI-parity layout + the Linux dma-buf device-extension
# guarantee, runtime#802) which this plug-in's bg-capture producer needs.
# The DP vtables carry a struct_size header; the runtime's loader rejects
# any plug-in whose XRT_PLUGIN_API_VERSION_CURRENT differs from its own.
# This plug-in MUST be built against headers that ship the matching major,
# or the runtime will log "ABI major mismatch — plugin_api=N, runtime
# expects M ... skipping (ADR-020 rule 3)" and fall back to sim_display.
# v2.25.4 (from v2.25.2): the first runtime with the D3D11 DP slot
# set_overlay_2d_filter_strength (XRT_DP_D3D11_HAS_OVERLAY_2D_FILTER_STRENGTH, runtime#1822,
# XR_DXR_weave v15): an older pin compiles the app filter-strength forward OUT.
# v2.25.2 (from v2.24.0): the first runtime with the D3D11 DP 2D over-layer slot
# set_overlay_2d (XRT_DP_D3D11_HAS_OVERLAY_2D, runtime#1814, ADR-027 Amendment) +
# XR_DXR_weave v14; an older pin compiles the SR weaver 2D-compose forward OUT.
# v2.24.0 (from v2.22.0): the first runtime with the plug-in platform-state slot
# (XRT_PLUGIN_HAS_PLATFORM_STATE, ADR-045) and the Restart-Manager-aware service;
# the installer floor follows. v2.22.0 was the first runtime with the D3D11 DP lift slots
# (XRT_DP_D3D11_HAS_LIFT, runtime#1781) and the lift-only factory
# (XRT_PLUGIN_IFACE_HAS_D3D11_LIFT_FACTORY). Appended and struct_size-gated,
# plug-in ABI still v5. This plug-in no longer fills them (they stay NULL; 2D->3D
# conversion is the separate conversion provider, docs/conversion-moved.md), so
# no pin is ever moved for lift or for the conversion-provider ABI again.
# v2.70.9 (from v2.66.8): the declared rendering-mode list (runtime ADR-066 C1,
# ADR-047 Amendment 10), first released in v2.70.7: the per-monitor list slot
# (XRT_PLUGIN_IFACE_HAS_RENDERING_MODES_FOR_MONITOR), the DP set_output_entry
# slots (XRT_DP_{D3D11,D3D12,GL,VK}_HAS_OUTPUT_ENTRY) and the device's
# CONFIGURED_3D_MODE property. The "LeiaSR multi-viewer" 3D mode
# (src/drv_leia/leia_multi_viewer.h) needs them; an older pin compiles it OUT
# and the plug-in declares 2D + LeiaSR only. The installer's minimum runtime
# follows the pin: 2.70.9 (it was the 2.70.5 behaviour floor of
# installer/CMakeLists.txt). Plug-in ABI still v5.
# The rule-5 CI self-check below asserts this value equals the workflow's
# runtime checkout ref so the two can't drift.
set(DXR_RUNTIME_GIT_TAG "v2.70.13" CACHE STRING
    "Runtime git ref to fetch. Must equal the workflow's runtime checkout ref (rule-5 CI check enforces).")
# Linux carries its own pin so it can move independently of the Windows
# installer's derived MIN_RUNTIME_VERSION (same reason as _ANDROID below).
# build-linux.yml's rule-5 self-check asserts this value equals its
# RUNTIME_REF so the two can't drift.
#
# FLOOR IS v2.14.6 (from v2.2.0): the first tag whose xrt_plugin.h carries
# the #1243/#1244 vk_bundle ABI fingerprint fields (vk_bundle_abi_size +
# vk_bundle_fn_table_offset), which src/drv_leia_linux now sets. Unlike the
# guarded slots documented elsewhere in this file there is NO announcing
# feature macro for these — they are discovered at runtime via struct_size
# — so an older pin does not silently omit them, it fails to COMPILE. That
# is why this one is a real floor rather than a capability hint.
#
# The old comment justified v2.2.0 by when Linux support first landed
# (v1.26.2 / v1.28.0). That reasoning was satisfied long ago and the pin
# had simply stopped moving; the Windows arm is on v2.16.9.
#
# v2.17.1 (from v2.14.6), for two reasons:
#  - The rear-depth-budget background preview (struct xrt_dp_background_preview
#    + the VK get_background_preview slot, announced by
#    XRT_DP_VK_HAS_BACKGROUND_PREVIEW) first ships in v2.17.0. src/drv_leia_linux
#    guards it on that macro, so an older pin still builds — it just ships a
#    plug-in with no preview, and the runtime clips at the display plane
#    forever. The DP logs once at startup which way it was built.
#  - The vk_bundle ABI FINGERPRINT above is an exact-match check: the loader
#    refuses the VK DP factory (session runs UNWOVEN) unless sizeof(vk_bundle)
#    and its fn-table offset equal the runtime's. vk_bundle changed layout at
#    v2.16.0 (one PFN appended) and is identical from v2.16.0 through main, so
#    a v2.14.6-built plug-in is refused by every runtime >= v2.16.0, and a
#    v2.17.1-built one by every runtime < v2.16.0. The pin therefore decides
#    which runtimes WEAVE with this plug-in — move it with the runtime.
# Not in v2.17.1: the VK snap_window_rect slot (runtime#1592,
# XRT_DP_VK_HAS_SNAP_WINDOW_RECT), so drag phase-snap compiles out at this pin
# (expected; it compiles in automatically at the first pin that carries it).
# v2.29.0 (from v2.27.0), multi-screen M4 review: the Vulkan weaver is now
# windowless on every path (window = 0), which drops the LeiaSR SDK's own
# refusal to weave into a resampled X11 window. The runtime took that refusal
# over in v2.27.1 (#1831: X11 on a fractionally scaled panel presents 2D), so
# the Linux pin moves past it (to the current tag), and the .deb now Depends
# on displayxr-runtime (>= 2.27.1) (scripts/package_deb_leia.sh) — an older
# runtime would weave a scaled X11 window into a double image. vk_bundle /
# os_mutex / xrt_plugin.h are unchanged v2.27.0..v2.29.0.
set(DXR_RUNTIME_GIT_TAG_LINUX "v2.66.8" CACHE STRING
    "Runtime git ref for Linux builds. Must equal build-linux.yml's RUNTIME_REF (rule-5 CI check enforces).")

# macOS carries its own pin for the same reason as _LINUX / _ANDROID: the Metal
# arm can move without dragging the Windows installer's derived
# MIN_RUNTIME_VERSION along. The _MACOS suffix is invisible to the runtime's
# check_plugin_abi.py regex (DXR_RUNTIME_GIT_TAG\s+") for the same reason
# _LINUX is. Dev builds point DXR_RUNTIME_SOURCE_DIR at a local checkout instead
# (scripts/build-macos.sh).
#
# FLOOR IS v2.39.0: the first tag carrying every feature macro
# src/drv_leia_macos compiles against -- XRT_PLUGIN_HAS_CLAIM_PRESENT_NOT_READY
# and XRT_PLUGIN_HOST_HAS_DISPLAY_RESCAN (v2.39.0), the per-screen Metal slots
# XRT_PLUGIN_IFACE_HAS_CREATE_DP_METAL_FOR_SCREEN / XRT_DP_METAL_HAS_PRESENT_ORIGIN
# / XRT_DP_METAL_HAS_SNAP_WINDOW_RECT (v2.32.0) and
# XRT_PLUGIN_IFACE_HAS_DISPLAY_INFO_FOR_MONITOR (v2.30.0). All are #ifdef-guarded,
# so an older pin still COMPILES but silently drops per-screen DPs, hotplug
# rescan and the not-ready claim. This pin is also the .pkg's runtime floor
# (installer/macos/build_pkg.sh), so move it only when the code needs a newer
# macro, never to chase a release.
set(DXR_RUNTIME_GIT_TAG_MACOS "v2.39.0" CACHE STRING
    "Runtime git ref for macOS builds.")

# Android carries its own pin too, and as of the get_last_frame_dropped repin it
# is AHEAD of the Windows tag (v2.16.19 vs v2.16.9) -- which is the whole reason
# the suffixed key exists: the Android arm moves independently without dragging
# the Windows installer's derived MIN_RUNTIME_VERSION up with it.
#
# FLOOR IS v2.7.2. That is the first tag carrying BOTH
# XRT_PLUGIN_HOST_HAS_CLASS_HOST_CONTEXT (runtime#1037 / ADR-036 D2) and
# XRT_DP_VK_HAS_WINDOW_SCREEN_RECT (runtime#1033), which src/drv_leia_android
# compiles against. Both are #ifdef-guarded, so an older pin still COMPILES --
# it just silently ships a plug-in whose CNSDK DexClassLoader cannot reach the
# runtime APK's com.leia.* glue. That failure is a black screen on device, not
# a build error, which is why build-android.yml also asserts the guard actually
# compiled IN by reading a witness string back out of the .so.
#
# The _ANDROID suffix is invisible to the runtime's scripts/check_plugin_abi.py
# regex (DXR_RUNTIME_GIT_TAG\s+") because \s+ cannot match an underscore --
# the same reason _LINUX above is already safe.
# v2.16.19 (from v2.16.0): first tag shipping the appended VK DP slot
# `get_last_frame_dropped` (runtime#1394/#1411), announced by
# XRT_DP_VK_HAS_FRAME_DROPPED. src/drv_leia_android compiles the slot ONLY when
# that macro is present, so an older pin still builds and still loads -- it just
# silently ships a plug-in that cannot tell the compositor a weave was dropped,
# and the runtime presents a target the weaver never wrote. Same silent-omission
# shape as the CLASS_HOST_CTX case above; the difference is that this one has no
# witness string in CI, so verify it in the .so's symbol table:
#   llvm-nm libdxrp050_leia_cnsdk.so | grep get_last_frame_dropped_cnsdk
# Appended slot, struct_size-gated: plugin ABI is v5 at BOTH v2.16.0 and
# v2.16.19, so a plug-in built here still runs on an older runtime (the runtime
# reads the slot only when struct_size covers it). That is also why the runtime's
# ABI-gated runtime-pin-bump.yml SKIPS this track -- an appended slot is
# invisible to an ABI comparison, so the repin is human-driven.
# v2.71.1 (from v2.41.0): the stereo camera's frame_orientation
# (XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION, first in v2.58.1). At
# v2.41.0 it compiled OUT, so release builds reported UNKNOWN and a consumer
# mis-rotated the pair on a portrait-natural phone while every dev build (against
# runtime main) was right. leia_stereo_camera_android.cpp now #errors without
# it, so the EFFECTIVE floor of any pin that announces the stereo camera is
# v2.58.1. The same move compiles in the stereo camera v8 slots (modes, controls,
# stills, calibration source/generation; v2.70.13) and the Android camera-access
# host slot (v2.71.1). All appended + struct_size-gated: plugin ABI is v5 at
# both tags and vk_bundle is byte-identical, so the .so still loads into older
# runtimes. The runtime's downstream-pins.json gates this track on `features`
# from here on, so the next such macro opens a repin PR by itself.
# v2.74.0 (from v2.71.1): the stereo camera v9 GPU-frame slots
# (XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES: get_gpu_caps, set_delivery,
# take_gpu_frame, release_gpu_frame), the only new feature macro in this range.
# At v2.71.1 they compiled OUT and the camera stayed CPU-only. Appended +
# struct_size-gated as before: plugin ABI is v5 at both tags and vk_bundle is
# byte-identical, so the .so still loads into older runtimes, which ignore the
# four slots and get the v8 camera.
set(DXR_RUNTIME_GIT_TAG_ANDROID "v2.74.0" CACHE STRING
    "Runtime git ref for Android builds (floor v2.7.2). Must equal build-android.yml's RUNTIME_REF_ANDROID (rule-5 CI check enforces).")

if(DXR_RUNTIME_SOURCE_DIR)
    message(STATUS "Using local runtime checkout: ${DXR_RUNTIME_SOURCE_DIR}")
    add_subdirectory("${DXR_RUNTIME_SOURCE_DIR}" runtime-build EXCLUDE_FROM_ALL)
else()
    include(FetchContent)
    if(DXR_LINUX_DESKTOP)
        set(_dxr_runtime_ref "${DXR_RUNTIME_GIT_TAG_LINUX}")
        if(_dxr_runtime_ref MATCHES "^v1\\.([0-9]|1[0-9]|2[0-7])\\.")
            message(FATAL_ERROR
                "Runtime ${_dxr_runtime_ref} predates usable Linux support (first complete in v1.28.0). "
                "Set DXR_RUNTIME_GIT_TAG_LINUX to a Linux-capable ref, or point DXR_RUNTIME_SOURCE_DIR "
                "at a local runtime checkout.")
        endif()
    elseif(DXR_MACOS)
        set(_dxr_runtime_ref "${DXR_RUNTIME_GIT_TAG_MACOS}")
    elseif(ANDROID)
        set(_dxr_runtime_ref "${DXR_RUNTIME_GIT_TAG_ANDROID}")
        string(REGEX REPLACE "^v" "" _dxr_android_ver "${_dxr_runtime_ref}")
        if(_dxr_android_ver MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$"
           AND _dxr_android_ver VERSION_LESS "2.7.2")
            message(FATAL_ERROR
                "Runtime ${_dxr_runtime_ref} predates the Android class-host Context slot "
                "(runtime#1037, first tagged v2.7.2). Set DXR_RUNTIME_GIT_TAG_ANDROID to v2.7.2 "
                "or newer, or point DXR_RUNTIME_SOURCE_DIR at a local runtime checkout.")
        endif()
    else()
        set(_dxr_runtime_ref "${DXR_RUNTIME_GIT_TAG}")
    endif()
    message(STATUS "Fetching runtime via FetchContent @ ${_dxr_runtime_ref}")
    # EXCLUDE_FROM_ALL: build only the runtime targets the plug-in links, as the
    # DXR_RUNTIME_SOURCE_DIR path above already does. Without it the fetched
    # runtime's own test suite joins the default build, and any test that is not
    # subproject-safe breaks a plug-in build that never needed it. Supported by
    # FetchContent_Declare from CMake 3.28; older CMake keeps the previous behaviour.
    set(_dxr_runtime_fc_exclude "")
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.28)
        set(_dxr_runtime_fc_exclude EXCLUDE_FROM_ALL)
    endif()
    FetchContent_Declare(
        displayxr_runtime
        GIT_REPOSITORY https://github.com/DisplayXR/displayxr-runtime.git
        GIT_TAG "${_dxr_runtime_ref}"
        ${_dxr_runtime_fc_exclude}
    )
    FetchContent_MakeAvailable(displayxr_runtime)
endif()

if(WIN32)
    # --- SR SDK (Windows / Leia SR plug-in) ----------------------------
    if(NOT DEFINED ENV{LEIASR_SDKROOT})
        message(FATAL_ERROR
            "LEIASR_SDKROOT env var not set. Point at an extracted LeiaSR-SDK-*-win64 directory. "
            "scripts/build-windows.bat fetches it from the sr-sdk-v* release on LeiaInc/SR-SDK-Windows-Releases-Internal-Public (private).")
    endif()
    set(SR_PATH "$ENV{LEIASR_SDKROOT}")
    list(APPEND CMAKE_PREFIX_PATH "${SR_PATH}")
    find_package(simulatedreality CONFIG REQUIRED GLOBAL)
    find_package(srDirectX CONFIG REQUIRED GLOBAL)
    message(STATUS "Leia SR SDK at ${SR_PATH}")

    add_subdirectory(src/drv_leia)
    add_subdirectory(installer)
elseif(ANDROID)
    # --- CNSDK (Android / Leia CNSDK plug-in) --------------------------
    # CNSDK setup (find_package(CNSDK CONFIG)) lives inside
    # src/drv_leia_android/CMakeLists.txt — it consumes CNSDK_ROOT,
    # which the build environment supplies. No NSIS installer on
    # Android; the .so ships in the runtime APK's jniLibs/<ABI>/.
    add_subdirectory(src/drv_leia_android)
elseif(DXR_LINUX_DESKTOP)
    # --- Linux desktop (Track A: stub weaver, no SR SDK) ----------------
    # Interface = docs/leia-linux-sdk-contract.md (PROPOSED, #81);
    # implementation = stub passthrough until the SR Linux SDK ships
    # (Track B swaps the backend via DXR_LEIA_LINUX_WEAVER=sdk). No
    # find_package, no installer — the .so is discovered via a JSON
    # manifest (XRT_PLUGIN_SEARCH_PATH / XDG DisplayProcessors roots).
    add_subdirectory(src/drv_leia_linux)
elseif(DXR_MACOS)
    # --- macOS (LeiaSR srSDK Metal weaver) ------------------------------
    # The runtime's Metal compositor calls create_dp_metal; the DP drives the
    # srSDK v2 C API's Metal weaver (sr/sr_metal.h) through the static loader
    # (libsrSDK_loader.a), which resolves libLeiaSR_runtime.dylib at run time
    # (SR_RUNTIME_PATH overrides). Discovery is a JSON manifest
    # (XRT_PLUGIN_SEARCH_PATH / ~/Library/Application Support/DisplayXR/
    # DisplayProcessors), generated next to the dylib at build time.
    add_subdirectory(src/drv_leia_macos)
endif()
