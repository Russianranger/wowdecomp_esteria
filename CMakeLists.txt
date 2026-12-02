cmake_minimum_required(VERSION 3.24)

if (${CMAKE_SOURCE_DIR} STREQUAL ${CMAKE_BINARY_DIR})
    message(FATAL_ERROR
        "In-source builds not allowed.
        Please make a new directory (called a build directory) and run CMake from there.
        You may need to remove CMakeCache.txt."
    )
endif ()

project(wowdecomp CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(cmake/TargetArchitecture.cmake)
include(cmake/ExtendedLimits.cmake)

if (MSVC AND WOWDECOMP_CPU_ARM64)
    # Reconstructed Storm locks publish/release through volatile fields, relying
    # on the desktop MSVC acquire/release contract. ARM64 defaults to ISO volatile
    # (no ordering); retain that contract until the locks use explicit atomics.
    add_compile_options(/volatile:ms)
    # MSVC's ARM64 shrink wrapping (14.52) restored x19/x20 right before a call in the Lua parser's statement()
    # and described that restore as an epilog ending in ret. Windows and Wine unwind a caller at its call
    # instruction, so a Lua error's longjmp through it made no progress: native Windows raises
    # STATUS_BAD_FUNCTION_TABLE, the device's Wine looped forever (the Thor froze at its first add-on Lua error).
    # Build without shrink wrapping (c2's -shrink-wrapping-); arm64-client.yml still checks the linked binaries
    # with Tools/WowClient/arm64_unwind_fix.py.
    add_compile_options(/d2shrink-wrapping-)
endif ()

option(WOWDECOMP_RETAIL_ASSETS "Read Retail assets from local CASC or Blizzard's CDN" OFF)
if (WOWDECOMP_RETAIL_ASSETS)
    include(cmake/RetailAssets.cmake)
endif ()

if (NOT CMAKE_SYSTEM_NAME MATCHES "Windows")
    message(FATAL_ERROR "wowdecomp targets Windows only.")
endif ()

# x64 and ARM64 share 64-bit layouts. Win32 stays buildable: it is the configuration whose struct layouts can be
# checked against Wow.exe 3.3.5a (12340).
if (CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(WOWDECOMP_ARCH_64 1)
    add_compile_definitions(WOWDECOMP_ARCH_64=1)
elseif (CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(WOWDECOMP_ARCH_32 1)
    add_compile_definitions(WOWDECOMP_ARCH_32=1)
    # x87 floating point like the VS2005 original; keeps Win32 code comparable with the binary (re/tools/verify.py).
    if (MSVC)
        add_compile_options(/arch:IA32 /fp:fast)
    endif ()
    # 32-bit time_t like the original build: time/localtime/mktime resolve to _time32/_localtime32/_mktime32.
    add_compile_definitions(_USE_32BIT_TIME_T)
else ()
    message(FATAL_ERROR "Unsupported pointer size.")
endif ()

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Preserve desktop tooling's output path; ARM64 must not overwrite the x64
# executable or its ABI-specific movie DLL when both build trees share a checkout.
if (WOWDECOMP_CPU_ARM64)
    set(_wow_runtime_default "${CMAKE_SOURCE_DIR}/bin/Win/ARM64")
else ()
    set(_wow_runtime_default "${CMAKE_SOURCE_DIR}/bin/Win")
endif ()
set(WOWDECOMP_RUNTIME_OUTPUT_DIRECTORY "${_wow_runtime_default}" CACHE PATH
    "Directory for matching client executables and runtime DLLs")
unset(_wow_runtime_default)

add_compile_definitions(
    WIN32
    _WINDOWS
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)

# Off by default: the client checks MPQ file MD5s (signaturefile) and GlueXML/FrameXML/AddOn .toc.sig files like the
# original. ON accepts unsigned or modified game data and interface files.
option(WOWDECOMP_DISABLE_SIGNATURE_CHECKS "Skip MPQ file signature and .toc signature checks" OFF)
if (WOWDECOMP_DISABLE_SIGNATURE_CHECKS)
    add_compile_definitions(DISABLE_SIGNATURE_CHECKS=1)
endif ()

# Third-party code is linked, not decompiled, for now.
if (EXISTS ${CMAKE_SOURCE_DIR}/ThirdParty/CMakeLists.txt)
    add_subdirectory(ThirdParty)
endif ()

add_subdirectory(Engine/Source/BLPFile)
add_subdirectory(Engine/Source/Base)
add_subdirectory(Engine/Source/BlizzardCore)
add_subdirectory(Engine/Source/ComSat)
add_subdirectory(Engine/Source/ConsoleBase)
add_subdirectory(Engine/Source/Event)
add_subdirectory(Engine/Source/FFX)
add_subdirectory(Engine/Source/Frame)
add_subdirectory(Engine/Source/FrameScript)
add_subdirectory(Engine/Source/FrameXML)
add_subdirectory(Engine/Source/Gx)
add_subdirectory(Engine/Source/Gxu)
add_subdirectory(Engine/Source/Images)
add_subdirectory(Engine/Source/jpeg)
add_subdirectory(Engine/Source/lua-5.1)
add_subdirectory(Engine/Source/Model2)
add_subdirectory(Engine/Source/Os)
add_subdirectory(Engine/Source/pcre)
add_subdirectory(Engine/Source/Scrn)
add_subdirectory(Engine/Source/Services)
add_subdirectory(Engine/Source/ShaderEffect)
add_subdirectory(Engine/Source/SoundEngine)
add_subdirectory(Engine/Source/SteelseriesMouse)
add_subdirectory(Engine/Source/Storm)
add_subdirectory(Engine/Source/Tempest)
add_subdirectory(Engine/Source/Lumenveil)
add_subdirectory(Engine/Source/UnitOutline)
add_subdirectory(WoW/Common)
add_subdirectory(WoW/Source/Battlenet)
add_subdirectory(WoW/Source/Console)
add_subdirectory(WoW/Source/ConsoleDevice)
add_subdirectory(WoW/Source/DB)
add_subdirectory(WoW/Source/Extension)
add_subdirectory(WoW/Source/Game)
add_subdirectory(WoW/Source/Glue)
add_subdirectory(WoW/Source/Magic)
add_subdirectory(WoW/Source/LiquidSystem)
add_subdirectory(WoW/Source/Minigame)
add_subdirectory(WoW/Source/Net)
add_subdirectory(WoW/Source/Object)
add_subdirectory(WoW/Source/ObjectAlloc)
add_subdirectory(WoW/Source/ObjectMgrClient)
add_subdirectory(WoW/Source/SoundInterface)
add_subdirectory(WoW/Source/UIUtil)
add_subdirectory(WoW/Source/Ui)
add_subdirectory(WoW/Source/WorldClient)
add_subdirectory(WoW/Source/WowServices)
add_subdirectory(WoW/Source/WowSvcs)
add_subdirectory(WoW/Source)
# Compiled-in extensions (Extensions/<Name>/src/), discovered by their own CMakeLists.
add_subdirectory(Extensions)
if (WIN32)
    add_subdirectory(Tools/WowClient)
endif ()
if(TARGET EclipseNative AND TARGET WowClient)
    get_target_property(ECLIPSE_UI_RESOURCE EclipseNative ECLIPSE_UI_RESOURCE)
    target_sources(WowClient PRIVATE "${ECLIPSE_UI_RESOURCE}")
endif()
if (WOWDECOMP_ARCH_64)
    add_subdirectory(Tools/XvidDecoder)
endif ()

foreach (target Wow WowClient MapViewer M2Viewer GxTest MpqTest BlpTest DbcTest AssetCheck)
    if (TARGET ${target})
        target_sources(${target} PRIVATE ${CMAKE_SOURCE_DIR}/waystone.rc)
    endif ()
endforeach ()

# Embed the native cursor art: release clients intentionally disable loose-file reads.
configure_file(Addons/Cursors/CursorThemes.rc.in CursorThemes.rc @ONLY)
foreach (target Wow WowClient)
    if (TARGET ${target})
        target_sources(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/CursorThemes.rc")
    endif ()
endforeach ()
