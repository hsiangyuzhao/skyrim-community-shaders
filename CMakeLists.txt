cmake_minimum_required(VERSION 3.21)
cmake_policy(SET CMP0116 NEW)
set(CMAKE_POLICY_WARNING_CMP0116 OFF)

if(CMAKE_VERSION VERSION_GREATER_EQUAL "4.0.0")
    message(
        ERROR
        "EASTL will fail to install with vcpkg using cmake 4.0+, remove this line if the port get fixed."
    )
endif()

project(
    # gersemi: ignore
    CommunityShaders
    VERSION 1.4.6
    LANGUAGES CXX
)

# default install path
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set_property(
        CACHE CMAKE_INSTALL_PREFIX
        PROPERTY VALUE "${CMAKE_CURRENT_BINARY_DIR}/aio"
    )
endif()

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

# ########################################################################################################################
# ## Build options
# ########################################################################################################################
message("Options:")
option(
    AUTO_PLUGIN_DEPLOYMENT
    "Copy the build output and addons to env:CommunityShadersOutputDir."
    OFF
)
option(
    ZIP_TO_DIST
    "Zip the base mod and addons to their own 7z file in dist."
    ON
)
option(
    AIO_ZIP_TO_DIST
    "Zip the base mod and addons to a AIO 7z file in dist."
    ON
)
option(TRACY_SUPPORT "Enable support for tracy profiler" OFF)
message("\tAuto plugin deployment: ${AUTO_PLUGIN_DEPLOYMENT}")
message("\tZip to dist: ${ZIP_TO_DIST}")
message("\tAIO Zip to dist: ${AIO_ZIP_TO_DIST}")
message("\tTracy profiler: ${TRACY_SUPPORT}")

# #######################################################################################################################
# # Add CMake features
# #######################################################################################################################
include(XSEPlugin)

# #######################################################################################################################
# # Find dependencies
# #######################################################################################################################
find_path(BSHOSHANY_THREAD_POOL_INCLUDE_DIRS "BS_thread_pool.hpp")
find_package(magic_enum CONFIG REQUIRED)
find_package(xbyak CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(EASTL CONFIG REQUIRED)
find_package(directxtk CONFIG REQUIRED)
find_package(directxtex CONFIG REQUIRED)
find_path(CLIB_UTIL_INCLUDE_DIRS "ClibUtil/utils.hpp")
find_package(pystring CONFIG REQUIRED)
find_package(cppwinrt CONFIG REQUIRED)
find_package(unordered_dense CONFIG REQUIRED)
find_package(efsw CONFIG REQUIRED)
find_package(Tracy CONFIG REQUIRED)
find_package(directx-headers CONFIG REQUIRED)
add_subdirectory(${CMAKE_SOURCE_DIR}/cmake/Streamline)

# NRD — NVIDIA Real-time Denoisers (DX11 via embedded DXBC shaders, no NRI).
# Vendored copy of NRD v4.17.3 (NVIDIA-RTX/NRD @ 66e616c); build options mirror
# the reference integration: static library, DXBC-only shader embedding compiled
# with fxc at build time, R10G10B10A2 normal encoding, linear roughness.
set(NRD_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
set(NRD_NRI OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_SPIRV_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXIL_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXBC_SHADERS ON CACHE BOOL "" FORCE)
set(NRD_NORMAL_ENCODING "2" CACHE STRING "" FORCE)
set(NRD_ROUGHNESS_ENCODING "1" CACHE STRING "" FORCE)
set(REBLUR_PERFORMANCE_MODE ON CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_SOURCE_DIR}/extern/NRD EXCLUDE_FROM_ALL)

find_path(DETOURS_INCLUDE_DIRS "detours/detours.h")
find_library(DETOURS_LIBRARY detours REQUIRED)
include(FidelityFX-SDK)

target_compile_definitions(
    ${PROJECT_NAME}
    PRIVATE "$<$<BOOL:${TRACY_SUPPORT}>:TRACY_SUPPORT>"
)

file(
    GLOB FEATURE_SHADER_DIRS
    RELATIVE "${CMAKE_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/features/*/Shaders"
)

foreach(_dir IN LISTS FEATURE_SHADER_DIRS)
    target_include_directories(
        ${PROJECT_NAME}
        PRIVATE "${CMAKE_SOURCE_DIR}/${_dir}"
    )
endforeach()

target_include_directories(
    ${PROJECT_NAME}
    PRIVATE
        ${BSHOSHANY_THREAD_POOL_INCLUDE_DIRS}
        ${CLIB_UTIL_INCLUDE_DIRS}
        "${CMAKE_SOURCE_DIR}/package/Shaders"
        ${DETOURS_INCLUDE_DIRS}
        "${CMAKE_SOURCE_DIR}/extern/NRD/Include"
        # NGX headers, for the Neural Rendering feature. They ride along inside the Streamline
        # submodule rather than being a package of their own, and Streamline only exports its
        # own include directory, so this one has to be named explicitly.
        "${CMAKE_SOURCE_DIR}/extern/Streamline-DX12/external/ngx-sdk/include"
        # NVAPI headers (MIT), for Variable Rate Shading. Types only: the functions are resolved
        # at runtime from the driver's nvapi64.dll, so no NVAPI library is linked.
        "${CMAKE_SOURCE_DIR}/extern/Streamline-DX12/external/nvapi"
)

target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE
        Microsoft::CppWinRT
        magic_enum::magic_enum
        xbyak::xbyak
        nlohmann_json::nlohmann_json
        imgui::imgui
        EASTL
        Microsoft::DirectXTK
        Microsoft::DirectXTex
        pystring::pystring
        unordered_dense::unordered_dense
        efsw::efsw
        Tracy::TracyClient
        Streamline
        NRD
        d3d12.lib
        bcrypt.lib
        Microsoft::DirectX-Headers
        ${DETOURS_LIBRARY}
)

# (45) Ray Tracing: the D3D12 ray query shader (cs_6_5) is compiled at build time with the
# Windows SDK's own dxc.exe (its dxil.dll in the same folder signs the DXIL) and embedded in the
# DLL, so nothing new is shipped and no shader compiler is needed at runtime. Only the Windows
# SDK is searched; no DXC is downloaded.
find_program(
    CS_SDK_DXC
    dxc
    PATHS "$ENV{WindowsSdkVerBinPath}/x64"
    NO_DEFAULT_PATH
)
if(NOT CS_SDK_DXC)
    file(
        GLOB _cs_sdk_dxcs
        "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64/dxc.exe"
    )
    if(_cs_sdk_dxcs)
        list(SORT _cs_sdk_dxcs COMPARE NATURAL ORDER DESCENDING)
        list(GET _cs_sdk_dxcs 0 _cs_sdk_dxc)
        set(CS_SDK_DXC "${_cs_sdk_dxc}" CACHE FILEPATH "Windows SDK dxc.exe" FORCE)
    endif()
endif()
if(NOT CS_SDK_DXC)
    message(
        FATAL_ERROR
        "Ray Tracing needs dxc.exe from the Windows 10/11 SDK (bin/<version>/x64)."
    )
endif()
message("\tRay Tracing DXIL compiler: ${CS_SDK_DXC}")
# (S1.3) The RayLib headers (C0: the replay-only coverage counters RayLibCover.hlsli, every trace kernel but the fog; C1: the alpha test
# RayLibAlpha.hlsli, every trace kernel; C2: the policy rows RayLib.hlsli and the traversal RayLibTrace.inl; C3: the named filters RayLibFilters.inl).
set(CS_RT_RAYLIB_INCLUDE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLibCover.hlsli"
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLibAlpha.hlsli"
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLib.hlsli"
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLibTrace.inl"
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLibFilters.inl"
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLibLight.hlsli"  # (S3.1a) receiver classes, light rows
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLibLight.inl"  # (S3.1a) LightVisibility
    "${CMAKE_SOURCE_DIR}/package/Shaders/Common/HistoryReproject.hlsli"  # (stage C) the one same-surface test
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayOrigin.hlsli"  # (A2) the one ray start: every kernel includes it
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/SurfaceHit.hlsli"  # (U1-2) the receiving surface's one entry (every kernel that asks for it)
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharacterNormals.hlsli"  # (U1-1) the character surface table and its deformation versions
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharVersionRule.hlsli"  # (54r F1 / F3) the version entry's rule (included by CharacterNormals.hlsli and the C++)
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayOriginTable.hlsli"  # (A2) its table (included by RayOrigin.hlsli and Visibility.hlsli)
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayLibConstants.hlsli"  # (A2 r9) the shared kernel constants
    "${CMAKE_SOURCE_DIR}/package/Shaders/Common/SurfaceNormal.hlsli"  # (A2) the one depth normal (included by RayOrigin.hlsli)
    "${CMAKE_SOURCE_DIR}/package/Shaders/Common/OctNormal.hlsli"  # (A2) the octahedral decoders
)
# (53ac) The shared character / surface visibility rules (included by TraceShadowsCS RT_CHARACTERS and TracePointLightsCS).
set(CS_RT_VISIBILITY_INCLUDE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/Visibility.hlsli"
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayOrigin.hlsli"  # (R1) the one ray start
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharacterNormals.hlsli"  # (S1.2) included by Visibility.hlsli
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharVersionRule.hlsli"  # (54r F1 / F3) included by CharacterNormals.hlsli
    ${CS_RT_RAYLIB_INCLUDE}
)
set(CS_RT_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/TraceShadowsCS.hlsl"
)
set(CS_RT_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceShadowsCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_SHADER_HEADER}" -Vn g_TraceShadowsCS "${CS_RT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceShadowsCS, cs_6_5)"
    VERBATIM
)
# (45h) The same shader with RT_ALPHA: alpha-tested (non-opaque) casters tested against their cut-out.
set(CS_RT_ALPHA_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceShadowsAlphaCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_ALPHA_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_ALPHA=1 -Fh "${CS_RT_ALPHA_SHADER_HEADER}" -Vn g_TraceShadowsAlphaCS
        "${CS_RT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceShadowsCS with RT_ALPHA, cs_6_5)"
    VERBATIM
)
# (45i) With RT_CHARACTERS (and RT_ALPHA): skinned characters traced by a second, character-only ray.
set(CS_RT_CHAR_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceShadowsCharCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_CHAR_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_CHARACTERS=1 -Fh "${CS_RT_CHAR_SHADER_HEADER}" -Vn
        g_TraceShadowsCharCS "${CS_RT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceShadowsCS with RT_CHARACTERS, cs_6_5)"
    VERBATIM
)
set(CS_RT_CHAR_ALPHA_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceShadowsCharAlphaCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_CHAR_ALPHA_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_CHARACTERS=1 -D RT_ALPHA=1 -Fh "${CS_RT_CHAR_ALPHA_SHADER_HEADER}" -Vn
        g_TraceShadowsCharAlphaCS "${CS_RT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceShadowsCS with RT_CHARACTERS and RT_ALPHA, cs_6_5)"
    VERBATIM
)
set(CS_RT_SKIN_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/SkinCharactersCS.hlsl"
)
set(CS_RT_SKIN_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/SkinCharactersCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SKIN_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_SKIN_SHADER_HEADER}" -Vn g_SkinCharactersCS
        "${CS_RT_SKIN_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SKIN_SHADER_SOURCE}" "${CMAKE_SOURCE_DIR}/package/Shaders/Common/OctNormal.hlsli" "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharVersionRule.hlsli"  # (F6-2) the record scale word
    COMMENT "Compiling Ray Tracing DXIL (SkinCharactersCS, cs_6_5)"
    VERBATIM
)
# (53v) The surface record pass (Smooth-Surface Ray Start): the same source with SKIN_SURFACE.
set(CS_RT_SKIN_SURFACE_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/SkinSurfaceCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SKIN_SURFACE_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        SKIN_SURFACE=1 -Fh "${CS_RT_SKIN_SURFACE_SHADER_HEADER}" -Vn
        g_SkinSurfaceCS "${CS_RT_SKIN_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SKIN_SHADER_SOURCE}" "${CMAKE_SOURCE_DIR}/package/Shaders/Common/OctNormal.hlsli" "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharVersionRule.hlsli"
    COMMENT "Compiling Ray Tracing DXIL (SkinCharactersCS with SKIN_SURFACE, cs_6_5)"
    VERBATIM
)
# (S1.4a C4) Merged skinning: one dispatch for every shape of the frame (SkinMergedCS) and one for every surface record (SKIN_SURFACE).
set(CS_RT_SKIN_MERGED_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/SkinMergedCS.hlsl"
)
set(CS_RT_SKIN_MERGED_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/SkinMergedCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SKIN_MERGED_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_SKIN_MERGED_SHADER_HEADER}" -Vn g_SkinMergedCS
        "${CS_RT_SKIN_MERGED_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SKIN_MERGED_SHADER_SOURCE}" "${CMAKE_SOURCE_DIR}/package/Shaders/Common/OctNormal.hlsli" "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharVersionRule.hlsli"
    COMMENT "Compiling Ray Tracing DXIL (SkinMergedCS, cs_6_5)"
    VERBATIM
)
set(CS_RT_SKIN_SURFACE_MERGED_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/SkinSurfaceMergedCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SKIN_SURFACE_MERGED_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        SKIN_SURFACE=1 -Fh "${CS_RT_SKIN_SURFACE_MERGED_SHADER_HEADER}" -Vn
        g_SkinSurfaceMergedCS "${CS_RT_SKIN_MERGED_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SKIN_MERGED_SHADER_SOURCE}" "${CMAKE_SOURCE_DIR}/package/Shaders/Common/OctNormal.hlsli" "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/CharVersionRule.hlsli"
    COMMENT "Compiling Ray Tracing DXIL (SkinMergedCS with SKIN_SURFACE, cs_6_5)"
    VERBATIM
)
# (54n E) Smooth Coarse Heads in RT (Phong 1->4): the edge points and the recomputed normals of tessellated head / face parts.
set(CS_RT_SKIN_TESS_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/SkinTessCS.hlsl"
)
set(CS_RT_SKIN_TESS_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/SkinTessCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SKIN_TESS_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_SKIN_TESS_SHADER_HEADER}" -Vn g_SkinTessCS
        "${CS_RT_SKIN_TESS_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SKIN_TESS_SHADER_SOURCE}" "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/VertexNormalRule.hlsli" "${CMAKE_SOURCE_DIR}/package/Shaders/Common/OctNormal.hlsli"
    COMMENT "Compiling Ray Tracing DXIL (SkinTessCS, cs_6_5)"
    VERBATIM
)
set(CS_RT_SKIN_TESS_NORMALS_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/SkinTessNormalsCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SKIN_TESS_NORMALS_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        TESS_NORMALS=1 -Fh "${CS_RT_SKIN_TESS_NORMALS_SHADER_HEADER}" -Vn
        g_SkinTessNormalsCS "${CS_RT_SKIN_TESS_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SKIN_TESS_SHADER_SOURCE}" "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/VertexNormalRule.hlsli" "${CMAKE_SOURCE_DIR}/package/Shaders/Common/OctNormal.hlsli"
    COMMENT "Compiling Ray Tracing DXIL (SkinTessCS with TESS_NORMALS, cs_6_5)"
    VERBATIM
)
# (47l) Foliage sway: tree-animated meshes posed on the RT queue (the game's wind formula), their BLASes refit in place.
set(CS_RT_WIND_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/WindFoliageCS.hlsl"
)
set(CS_RT_WIND_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/WindFoliageCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_WIND_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_WIND_SHADER_HEADER}" -Vn g_WindFoliageCS
        "${CS_RT_WIND_SHADER_SOURCE}"
    DEPENDS "${CS_RT_WIND_SHADER_SOURCE}"
    COMMENT "Compiling Ray Tracing DXIL (WindFoliageCS, cs_6_5)"
    VERBATIM
)
# (46b) Point-light shadows: traced right after the sun, same list and TLAS.
set(CS_RT_POINT_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/TracePointLightsCS.hlsl"
)
set(CS_RT_POINT_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TracePointLightsCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_POINT_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_POINT_SHADER_HEADER}" -Vn g_TracePointLightsCS
        "${CS_RT_POINT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_POINT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TracePointLightsCS, cs_6_5)"
    VERBATIM
)
# (46c) The same with RT_ALPHA: alpha-tested instances (window masks) tested against their cut-out.
set(CS_RT_POINT_ALPHA_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TracePointLightsAlphaCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_POINT_ALPHA_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_ALPHA=1 -Fh "${CS_RT_POINT_ALPHA_SHADER_HEADER}" -Vn
        g_TracePointLightsAlphaCS "${CS_RT_POINT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_POINT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TracePointLightsCS with RT_ALPHA, cs_6_5)"
    VERBATIM
)
# (50i) The capture-only near-skip record (PL_NEARSKIP), with and without RT_ALPHA: used only while a point-light capture runs.
set(CS_RT_POINT_NEARSKIP_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TracePointLightsNearSkipCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_POINT_NEARSKIP_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        PL_NEARSKIP=1 -Fh "${CS_RT_POINT_NEARSKIP_SHADER_HEADER}" -Vn
        g_TracePointLightsNearSkipCS "${CS_RT_POINT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_POINT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TracePointLightsCS with PL_NEARSKIP, cs_6_5)"
    VERBATIM
)
set(CS_RT_POINT_NEARSKIP_ALPHA_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TracePointLightsNearSkipAlphaCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_POINT_NEARSKIP_ALPHA_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_ALPHA=1 -D PL_NEARSKIP=1 -Fh "${CS_RT_POINT_NEARSKIP_ALPHA_SHADER_HEADER}" -Vn
        g_TracePointLightsNearSkipAlphaCS "${CS_RT_POINT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_POINT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TracePointLightsCS with RT_ALPHA and PL_NEARSKIP, cs_6_5)"
    VERBATIM
)
# (53aj) Hair: Own Shadow Rays: the hair pass (TraceHairCS includes TracePointLightsCS for its helpers; always RT_ALPHA).
set(CS_RT_HAIR_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/TraceHairCS.hlsl"
)
set(CS_RT_HAIR_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceHairCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_HAIR_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_ALPHA=1 -Fh "${CS_RT_HAIR_SHADER_HEADER}" -Vn g_TraceHairCS
        "${CS_RT_HAIR_SHADER_SOURCE}"
    DEPENDS "${CS_RT_HAIR_SHADER_SOURCE}" "${CS_RT_POINT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceHairCS, cs_6_5)"
    VERBATIM
)
# (A2) The hair pass's new-rules twin (RT_NEW_RULES): its receiver starts and TMin from RayOriginTable.hlsli (the old variant keeps its literal ones).
set(CS_RT_HAIR_RULES_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceHairRulesCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_HAIR_RULES_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_ALPHA=1 -DRT_NEW_RULES=1 -Fh "${CS_RT_HAIR_RULES_SHADER_HEADER}" -Vn g_TraceHairRulesCS
        "${CS_RT_HAIR_SHADER_SOURCE}"
    DEPENDS "${CS_RT_HAIR_SHADER_SOURCE}" "${CS_RT_POINT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceHairCS RT_NEW_RULES, cs_6_5)"
    VERBATIM
)
list(APPEND CS_RT_RULES_SHADER_HEADERS "${CS_RT_HAIR_RULES_SHADER_HEADER}")
# (53z) Diagnostics-only variants (PL_DEBUG / SUN_DEBUG): the same production trace code with the blocker /
# geometry / ray-probe recorders compiled in; dispatched only while a 53z debug tool is active.
set(CS_RT_DEBUG_TOOLS_INCLUDE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/DebugTools.hlsli"
)
set(CS_RT_DEBUG_SHADER_HEADERS)
foreach(
    _cs_dbg_variant
    "TracePointLightsDebug;POINT;-DPL_DEBUG=1"
    "TracePointLightsDebugAlpha;POINT;-DPL_DEBUG=1;-DRT_ALPHA=1"
    "TraceShadowsDebug;SUN;-DSUN_DEBUG=1"
    "TraceShadowsDebugAlpha;SUN;-DSUN_DEBUG=1;-DRT_ALPHA=1"
    "TraceShadowsDebugChar;SUN;-DSUN_DEBUG=1;-DRT_CHARACTERS=1"
    "TraceShadowsDebugCharAlpha;SUN;-DSUN_DEBUG=1;-DRT_CHARACTERS=1;-DRT_ALPHA=1"
)
    list(GET _cs_dbg_variant 0 _cs_dbg_name)
    list(GET _cs_dbg_variant 1 _cs_dbg_kind)
    list(SUBLIST _cs_dbg_variant 2 -1 _cs_dbg_defines)
    if(_cs_dbg_kind STREQUAL "POINT")
        set(_cs_dbg_source "${CS_RT_POINT_SHADER_SOURCE}")
    else()
        set(_cs_dbg_source "${CS_RT_SHADER_SOURCE}")
    endif()
    set(_cs_dbg_header "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/${_cs_dbg_name}CS.dxil.h")
    add_custom_command(
        OUTPUT "${_cs_dbg_header}"
        COMMAND
            "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect ${_cs_dbg_defines} -Fh
            "${_cs_dbg_header}" -Vn g_${_cs_dbg_name}CS "${_cs_dbg_source}"
        DEPENDS "${_cs_dbg_source}" "${CS_RT_DEBUG_TOOLS_INCLUDE}" ${CS_RT_VISIBILITY_INCLUDE}
        COMMENT "Compiling Ray Tracing DXIL (${_cs_dbg_name}CS, cs_6_5)"
        VERBATIM
    )
    list(APPEND CS_RT_DEBUG_SHADER_HEADERS "${_cs_dbg_header}")
endforeach()
# (46f) RTAO: short cosine-weighted occlusion rays, its own list after the sun trace (second fence).
set(CS_RT_AO_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/TraceAOCS.hlsl"
)
set(CS_RT_AO_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceAOCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_AO_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_AO_SHADER_HEADER}" -Vn g_TraceAOCS "${CS_RT_AO_SHADER_SOURCE}"
    DEPENDS "${CS_RT_AO_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceAOCS, cs_6_5)"
    VERBATIM
)
set(CS_RT_AO_ALPHA_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceAOAlphaCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_AO_ALPHA_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_ALPHA=1 -Fh "${CS_RT_AO_ALPHA_SHADER_HEADER}" -Vn g_TraceAOAlphaCS
        "${CS_RT_AO_SHADER_SOURCE}"
    DEPENDS "${CS_RT_AO_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceAOCS with RT_ALPHA, cs_6_5)"
    VERBATIM
)
# (48a) RT reflections step 1: closest-hit reflection rays (trace only), in the RTAO list.
set(CS_RT_REFLECT_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/TraceReflectCS.hlsl"
)
set(CS_RT_REFLECT_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceReflectCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_REFLECT_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_REFLECT_SHADER_HEADER}" -Vn g_TraceReflectCS
        "${CS_RT_REFLECT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_REFLECT_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceReflectCS, cs_6_5)"
    VERBATIM
)
set(CS_RT_REFLECT_ALPHA_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceReflectAlphaCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_REFLECT_ALPHA_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_ALPHA=1 -Fh "${CS_RT_REFLECT_ALPHA_SHADER_HEADER}" -Vn
        g_TraceReflectAlphaCS "${CS_RT_REFLECT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_REFLECT_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceReflectCS with RT_ALPHA, cs_6_5)"
    VERBATIM
)
# (48f) RT reflections, Capture Materials: the variants that also write the hit surface record (RT_MATERIAL).
set(CS_RT_REFLECT_MAT_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceReflectMatCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_REFLECT_MAT_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_MATERIAL=1 -Fh "${CS_RT_REFLECT_MAT_SHADER_HEADER}" -Vn
        g_TraceReflectMatCS "${CS_RT_REFLECT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_REFLECT_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceReflectCS with RT_MATERIAL, cs_6_5)"
    VERBATIM
)
set(CS_RT_REFLECT_MAT_ALPHA_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceReflectMatAlphaCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_REFLECT_MAT_ALPHA_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -D
        RT_MATERIAL=1 -D RT_ALPHA=1 -Fh "${CS_RT_REFLECT_MAT_ALPHA_SHADER_HEADER}"
        -Vn g_TraceReflectMatAlphaCS "${CS_RT_REFLECT_SHADER_SOURCE}"
    DEPENDS "${CS_RT_REFLECT_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
    COMMENT "Compiling Ray Tracing DXIL (TraceReflectCS with RT_MATERIAL and RT_ALPHA, cs_6_5)"
    VERBATIM
)
# (R1 / R2) The new rules' twins of the reflection kernel (RT_NEW_RULES): the old rules' DXIL stays as it was.
foreach(_cs_rules_variant "Rules;" "AlphaRules;-DRT_ALPHA=1" "MatRules;-DRT_MATERIAL=1" "MatAlphaRules;-DRT_MATERIAL=1;-DRT_ALPHA=1")
    list(GET _cs_rules_variant 0 _cs_rules_name)
    list(SUBLIST _cs_rules_variant 1 -1 _cs_rules_defines)
    list(REMOVE_ITEM _cs_rules_defines "")
    set(_cs_rules_header "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceReflect${_cs_rules_name}CS.dxil.h")
    add_custom_command(
        OUTPUT "${_cs_rules_header}"
        COMMAND
            "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect ${_cs_rules_defines} -DRT_NEW_RULES=1 -Fh
            "${_cs_rules_header}" -Vn g_TraceReflect${_cs_rules_name}CS "${CS_RT_REFLECT_SHADER_SOURCE}"
        DEPENDS "${CS_RT_REFLECT_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
                "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/RayOrigin.hlsli"
        COMMENT "Compiling Ray Tracing DXIL (TraceReflectCS ${_cs_rules_name}, cs_6_5)"
        VERBATIM
    )
    list(APPEND CS_RT_RULES_SHADER_HEADERS "${_cs_rules_header}")
endforeach()
# (D9-56) The new rules' twins of the sun and RTAO kernels (RT_NEW_RULES), as the reflection kernel's: each variant compiles one arm only.
foreach(_cs_rules_variant "ShadowsRules;Shadows;" "ShadowsAlphaRules;Shadows;-DRT_ALPHA=1" "ShadowsCharRules;Shadows;-DRT_CHARACTERS=1"
        "ShadowsCharAlphaRules;Shadows;-DRT_CHARACTERS=1;-DRT_ALPHA=1" "AORules;AO;" "AOAlphaRules;AO;-DRT_ALPHA=1"
        "PointLightsRules;Point;" "PointLightsAlphaRules;Point;-DRT_ALPHA=1")  # (D9-56) + the point-light kernel's twins (after R6's merge)
    list(GET _cs_rules_variant 0 _cs_rules_name)
    list(GET _cs_rules_variant 1 _cs_rules_kernel)
    list(SUBLIST _cs_rules_variant 2 -1 _cs_rules_defines)
    list(REMOVE_ITEM _cs_rules_defines "")
    if(_cs_rules_kernel STREQUAL "AO")
        set(_cs_rules_source "${CS_RT_AO_SHADER_SOURCE}")
    elseif(_cs_rules_kernel STREQUAL "Point")
        set(_cs_rules_source "${CS_RT_POINT_SHADER_SOURCE}")
    else()
        set(_cs_rules_source "${CS_RT_SHADER_SOURCE}")
    endif()
    set(_cs_rules_header "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/Trace${_cs_rules_name}CS.dxil.h")
    add_custom_command(
        OUTPUT "${_cs_rules_header}"
        COMMAND
            "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect ${_cs_rules_defines} -DRT_NEW_RULES=1 -Fh
            "${_cs_rules_header}" -Vn g_Trace${_cs_rules_name}CS "${_cs_rules_source}"
        DEPENDS "${_cs_rules_source}" ${CS_RT_VISIBILITY_INCLUDE}
        COMMENT "Compiling Ray Tracing DXIL (Trace${_cs_rules_name}CS, cs_6_5)"
        VERBATIM
    )
    list(APPEND CS_RT_RULES_SHADER_HEADERS "${_cs_rules_header}")
endforeach()
# (49b) RT fog: one occlusion ray per froxel toward the sun (and, with FOG_LIGHTS, per half-resolution froxel toward its four
# strongest point-light sources), its own list after the reflection list (fourth fence); read by the volumetric fog a frame later.
set(CS_RT_FOG_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/TraceFogCS.hlsl"
)
foreach(_cs_fog_variant "Sun;" "SunAlpha;-DRT_ALPHA=1" "Lights;-DFOG_LIGHTS=1" "LightsAlpha;-DFOG_LIGHTS=1;-DRT_ALPHA=1"
        "Water;-DFOG_WATER=1;-DFOG_LIGHTS=1" "WaterAlpha;-DFOG_WATER=1;-DFOG_LIGHTS=1;-DRT_ALPHA=1")  # (R8) water lights this frame
    list(GET _cs_fog_variant 0 _cs_fog_name)
    list(SUBLIST _cs_fog_variant 1 -1 _cs_fog_defines)
    list(REMOVE_ITEM _cs_fog_defines "")
    set(_cs_fog_header "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/TraceFog${_cs_fog_name}CS.dxil.h")
    add_custom_command(
        OUTPUT "${_cs_fog_header}"
        COMMAND
            "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect ${_cs_fog_defines} -Fh
            "${_cs_fog_header}" -Vn g_TraceFog${_cs_fog_name}CS "${CS_RT_FOG_SHADER_SOURCE}"
        DEPENDS "${CS_RT_FOG_SHADER_SOURCE}" ${CS_RT_RAYLIB_INCLUDE}
        COMMENT "Compiling Ray Tracing DXIL (TraceFogCS ${_cs_fog_name}, cs_6_5)"
        VERBATIM
    )
    list(APPEND CS_RT_FOG_SHADER_HEADERS "${_cs_fog_header}")
endforeach()
# (S3.1a C5) Count Unanswered Lights: the count variants (production defines + RT_COUNT_UNANSWERED; Diagnostics switch, PSOs on first use).
foreach(_cs_count_variant
    "TracePointLightsCountCS;POINT;"
    "TracePointLightsAlphaCountCS;POINT;-DRT_ALPHA=1"
    "TracePointLightsNearSkipCountCS;POINT;-DPL_NEARSKIP=1"
    "TracePointLightsNearSkipAlphaCountCS;POINT;-DRT_ALPHA=1;-DPL_NEARSKIP=1"
    "TraceHairCountCS;HAIR;-DRT_ALPHA=1"
    "TraceReflectMatCountCS;REFLECT;-DRT_MATERIAL=1"
    "TraceReflectMatAlphaCountCS;REFLECT;-DRT_MATERIAL=1;-DRT_ALPHA=1"
    "TraceReflectMatRulesCountCS;REFLECT;-DRT_MATERIAL=1;-DRT_NEW_RULES=1"
    "TraceReflectMatAlphaRulesCountCS;REFLECT;-DRT_MATERIAL=1;-DRT_ALPHA=1;-DRT_NEW_RULES=1")
    list(GET _cs_count_variant 0 _cs_count_name)
    list(GET _cs_count_variant 1 _cs_count_kind)
    list(SUBLIST _cs_count_variant 2 -1 _cs_count_defines)
    list(REMOVE_ITEM _cs_count_defines "")
    set(_cs_count_header "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/${_cs_count_name}.dxil.h")
    if(_cs_count_kind STREQUAL "REFLECT")
        set(_cs_count_source "${CS_RT_REFLECT_SHADER_SOURCE}")
    elseif(_cs_count_kind STREQUAL "HAIR")
        set(_cs_count_source "${CS_RT_HAIR_SHADER_SOURCE}")
    else()
        set(_cs_count_source "${CS_RT_POINT_SHADER_SOURCE}")
    endif()
    add_custom_command(
        OUTPUT "${_cs_count_header}"
        COMMAND
            "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect ${_cs_count_defines} -DRT_COUNT_UNANSWERED=1 -Fh
            "${_cs_count_header}" -Vn g_${_cs_count_name} "${_cs_count_source}"
        DEPENDS "${_cs_count_source}" "${CS_RT_POINT_SHADER_SOURCE}" ${CS_RT_VISIBILITY_INCLUDE}
        COMMENT "Compiling Ray Tracing DXIL (${_cs_count_name}, cs_6_5)"
        VERBATIM
    )
    list(APPEND CS_RT_COUNT_SHADER_HEADERS "${_cs_count_header}")
endforeach()
# (54e) S0.4 device self-test: the known-answer trace (one triangle, one hit ray, one miss ray; Backend::SelfTest).
set(CS_RT_SELFTEST_SHADER_SOURCE
    "${CMAKE_SOURCE_DIR}/src/Features/RayTracing/Shaders/SelfTestCS.hlsl"
)
set(CS_RT_SELFTEST_SHADER_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/generated/RayTracing/SelfTestCS.dxil.h"
)
add_custom_command(
    OUTPUT "${CS_RT_SELFTEST_SHADER_HEADER}"
    COMMAND
        "${CS_SDK_DXC}" -nologo -T cs_6_5 -E main -O3 -WX -Qstrip_reflect -Fh
        "${CS_RT_SELFTEST_SHADER_HEADER}" -Vn g_SelfTestCS
        "${CS_RT_SELFTEST_SHADER_SOURCE}"
    DEPENDS "${CS_RT_SELFTEST_SHADER_SOURCE}"
    COMMENT "Compiling Ray Tracing DXIL (SelfTestCS, cs_6_5)"
    VERBATIM
)
target_sources(
    "${PROJECT_NAME}"
    PRIVATE
        "${CS_RT_SELFTEST_SHADER_HEADER}"
        "${CS_RT_REFLECT_SHADER_HEADER}"
        ${CS_RT_FOG_SHADER_HEADERS}
        ${CS_RT_COUNT_SHADER_HEADERS}
        ${CS_RT_RULES_SHADER_HEADERS}
        ${CS_RT_DEBUG_SHADER_HEADERS}
        "${CS_RT_REFLECT_ALPHA_SHADER_HEADER}"
        "${CS_RT_REFLECT_MAT_SHADER_HEADER}"
        "${CS_RT_REFLECT_MAT_ALPHA_SHADER_HEADER}"
        "${CS_RT_AO_SHADER_HEADER}"
        "${CS_RT_AO_ALPHA_SHADER_HEADER}"
        "${CS_RT_POINT_SHADER_HEADER}"
        "${CS_RT_POINT_ALPHA_SHADER_HEADER}"
        "${CS_RT_POINT_NEARSKIP_SHADER_HEADER}"
        "${CS_RT_POINT_NEARSKIP_ALPHA_SHADER_HEADER}"
        "${CS_RT_HAIR_SHADER_HEADER}"
        "${CS_RT_SHADER_HEADER}"
        "${CS_RT_ALPHA_SHADER_HEADER}"
        "${CS_RT_CHAR_SHADER_HEADER}"
        "${CS_RT_CHAR_ALPHA_SHADER_HEADER}"
        "${CS_RT_SKIN_SHADER_HEADER}"
        "${CS_RT_SKIN_SURFACE_SHADER_HEADER}"
        "${CS_RT_SKIN_MERGED_SHADER_HEADER}"
        "${CS_RT_SKIN_SURFACE_MERGED_SHADER_HEADER}"
        "${CS_RT_SKIN_TESS_SHADER_HEADER}"
        "${CS_RT_SKIN_TESS_NORMALS_SHADER_HEADER}"
        "${CS_RT_WIND_SHADER_HEADER}"
)
target_include_directories(
    "${PROJECT_NAME}"
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

# https://gitlab.kitware.com/cmake/cmake/-/issues/24922#note_1371990
if(MSVC_VERSION GREATER_EQUAL 1936 AND MSVC_IDE) # 17.6+
    # When using /std:c++latest, "Build ISO C++23 Standard Library Modules" defaults to "Yes".
    # Default to "No" instead.
    #
    # As of CMake 3.26.4, there isn't a way to control this property
    # (https://gitlab.kitware.com/cmake/cmake/-/issues/24922),
    # We'll use the MSBuild project system instead
    # (https://learn.microsoft.com/en-us/cpp/build/reference/vcxproj-file-structure)
    file(
        CONFIGURE
        OUTPUT "${CMAKE_BINARY_DIR}/Directory.Build.props"
        CONTENT
            [==[
<Project>
  <ItemDefinitionGroup>
    <ClCompile>
      <BuildStlModules>false</BuildStlModules>
    </ClCompile>
  </ItemDefinitionGroup>
</Project>
]==]
        @ONLY
    )
endif()

# #######################################################################################################################
# # Feature version detection
# #######################################################################################################################
file(
    GLOB_RECURSE FEATURE_CONFIG_FILES
    LIST_DIRECTORIES false
    CONFIGURE_DEPENDS
    "features/*/Shaders/Features/*.ini"
)

foreach(FEATURE_PATH ${FEATURE_CONFIG_FILES})
    get_filename_component(FEATURE ${FEATURE_PATH} NAME_WE)
    file(READ "${FEATURE_PATH}" CONFIG_VALUE)
    string(STRIP "${CONFIG_VALUE}" CONFIG_VALUE)
    if(CONFIG_VALUE)
        string(
            REGEX MATCH
            "Version = ([0-9]+)-([0-9]+)-([0-9]+)"
            _
            "${CONFIG_VALUE}"
        )
        if(
            DEFINED CMAKE_MATCH_1
            AND DEFINED CMAKE_MATCH_2
            AND DEFINED CMAKE_MATCH_3
        )
            set(ver_major ${CMAKE_MATCH_1})
            set(ver_minor ${CMAKE_MATCH_2})
            set(ver_patch ${CMAKE_MATCH_3})
            list(
                APPEND
                FEATURE_VERSIONS
                "\t\t{\"${FEATURE}\"sv, {${ver_major},${ver_minor},${ver_patch}}}"
            )
        else()
            message(
                WARNING
                "Feature config file '${FEATURE_PATH}' does not contain a valid version string. Skipping."
            )
        endif()
    else()
        message(
            WARNING
            "Feature config file '${FEATURE_PATH}' is empty or contains only whitespace. Skipping version detection for this feature."
        )
    endif()
endforeach()

set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${FEATURE_CONFIG_FILES}"
)

string(REPLACE ";" ",\n" FEATURE_VERSIONS "${FEATURE_VERSIONS}")

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/FeatureVersions.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmake/FeatureVersions.h
    @ONLY
)

target_sources(
    "${PROJECT_NAME}"
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/cmake/FeatureVersions.h
)

# #######################################################################################################################
# # clang-format
# #######################################################################################################################

find_program(CLANG_FORMAT_PATH clang-format)
if(CLANG_FORMAT_PATH)
    add_custom_target(
        FORMAT_CODE
        COMMAND ${CLANG_FORMAT_PATH} -i -style=file ${CPP_SOURCES};${HLSL_FILES}
        COMMENT "Running clang format for cpp and hlsl files"
    )
endif()

# #######################################################################################################################
# # HLSL additional include directories for VS intellisense
# #######################################################################################################################

set(HLSL_INCLUDE_DIRS ${FEATURE_SHADER_DIRS} "package/Shaders")

set(HLSL_INCLUDE_JSON "")
foreach(dir IN LISTS HLSL_INCLUDE_DIRS)
    if(HLSL_INCLUDE_JSON STREQUAL "")
        set(HLSL_INCLUDE_JSON "    \"${dir}\"")
    else()
        set(HLSL_INCLUDE_JSON "${HLSL_INCLUDE_JSON},\n    \"${dir}\"")
    endif()
endforeach()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/shadertoolsconfig.json.in"
    "${CMAKE_CURRENT_SOURCE_DIR}/shadertoolsconfig.json"
    @ONLY
)

# #######################################################################################################################
# # Shader validation config generation
# #######################################################################################################################

# Add target to generate shader validation configuration files
# This requires hlslkit and valid Skyrim installations with recent log files
find_program(POWERSHELL_PATH pwsh powershell)
if(POWERSHELL_PATH)
    add_custom_target(
        generate_shader_configs
        COMMAND
            ${POWERSHELL_PATH} -ExecutionPolicy Bypass -File
            "${CMAKE_SOURCE_DIR}/.github/configs/generate-shader-configs.ps1"
            -OutputDir "${CMAKE_SOURCE_DIR}/.github/configs"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT
            "Generating shader validation configuration files from Skyrim log files"
    )
endif()

# #######################################################################################################################
# # Automatic deployment
# #######################################################################################################################
file(GLOB FEATURE_PATHS LIST_DIRECTORIES true ${CMAKE_SOURCE_DIR}/features/*)
string(TIMESTAMP UTC_NOW "%Y-%m-%dT%H-%MZ" UTC)

# Set AIO directory path used by multiple targets below
set(AIO_DIR "${CMAKE_CURRENT_BINARY_DIR}/aio")

# #######################################################################################################################
# # CMake install() infrastructure for manual packaging
# #######################################################################################################################

# Append a '/' to the end of each feature path for installation all its contents but not itself
set(FEATURE_PATHS_SLASH ${FEATURE_PATHS})
list(TRANSFORM FEATURE_PATHS_SLASH APPEND /)

# Install logic for AIO package
# To copy AIO package at a folder do `${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --prefix ${AIO_DIR}`
install(CODE "file(REMOVE_RECURSE \${CMAKE_INSTALL_PREFIX})")
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION SKSE/Plugins COMPONENT SKSE)
install(
    FILES $<TARGET_PDB_FILE:${PROJECT_NAME}>
    DESTINATION SKSE/Plugins
    COMPONENT SKSE
)
install(
    DIRECTORY ${CMAKE_SOURCE_DIR}/package/ ${FEATURE_PATHS_SLASH}
    DESTINATION .
    COMPONENT Shaders
)
install(CODE "file(REMOVE \${CMAKE_INSTALL_PREFIX}/Core)" COMPONENT Shaders)
install(
    FILES ${CMAKE_SOURCE_DIR}/extern/NRD/LICENSE.txt
    DESTINATION Shaders/NRD
    RENAME nrd.license.txt
    COMPONENT Shaders
)

# #######################################################################################################################
# # Automatic AIO preparation (incremental copy system)
# #######################################################################################################################

if(AUTO_PLUGIN_DEPLOYMENT OR AIO_ZIP_TO_DIST)
    message("Preparing AIO package in ${AIO_DIR}")

    # Prepare AIO only when sources change. Gather package + feature files as
    # inputs so the prepare step runs only when something actually changed.
    file(
        GLOB_RECURSE _AIO_PACKAGE_FILES
        LIST_DIRECTORIES FALSE
        "${CMAKE_SOURCE_DIR}/package/*"
    )
    foreach(_fpath IN LISTS FEATURE_PATHS)
        file(GLOB_RECURSE _tmp LIST_DIRECTORIES FALSE "${_fpath}/*")
        list(APPEND _AIO_PACKAGE_FILES ${_tmp})
    endforeach()

    # Prepare AIO by copying files only when different. This avoids updating
    # timestamps for unchanged files and prevents downstream incremental
    # deploys from copying everything every build.
    set(_prepare_aio_cmds)

    # Ensure SKSE/Plugins dir exists and copy built plugin files
    list(
        APPEND
        _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        make_directory
        "${AIO_DIR}/SKSE/Plugins"
    )
    list(
        APPEND
        _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        copy_if_different
        $<TARGET_FILE:${PROJECT_NAME}>
        "${AIO_DIR}/SKSE/Plugins/$<TARGET_FILE_NAME:${PROJECT_NAME}>"
    )
    list(
        APPEND
        _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        copy_if_different
        $<TARGET_PDB_FILE:${PROJECT_NAME}>
        "${AIO_DIR}/SKSE/Plugins/$<TARGET_PDB_FILE_NAME:${PROJECT_NAME}>"
    )

    # Copy package files
    file(
        GLOB_RECURSE _AIO_PACKAGE_SOURCE_FILES
        LIST_DIRECTORIES FALSE
        "${CMAKE_SOURCE_DIR}/package/*"
    )
    foreach(_src IN LISTS _AIO_PACKAGE_SOURCE_FILES)
        file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}/package" "${_src}")
        set(_dst "${AIO_DIR}/${_rel}")
        get_filename_component(_dst_dir "${_dst}" DIRECTORY)
        list(
            APPEND
            _prepare_aio_cmds
            COMMAND
            ${CMAKE_COMMAND}
            -E
            make_directory
            "${_dst_dir}"
            COMMAND
            ${CMAKE_COMMAND}
            -E
            copy_if_different
            "${_src}"
            "${_dst}"
        )
    endforeach()

    # Copy feature folders (only files, preserve existing files in AIO)
    foreach(_fpath IN LISTS FEATURE_PATHS)
        if(EXISTS "${_fpath}")
            file(
                GLOB_RECURSE _feature_files
                LIST_DIRECTORIES FALSE
                "${_fpath}/*"
            )
            foreach(_src IN LISTS _feature_files)
                file(RELATIVE_PATH _rel "${_fpath}" "${_src}")
                set(_dst "${AIO_DIR}/${_rel}")
                get_filename_component(_dst_dir "${_dst}" DIRECTORY)
                list(
                    APPEND
                    _prepare_aio_cmds
                    COMMAND
                    ${CMAKE_COMMAND}
                    -E
                    make_directory
                    "${_dst_dir}"
                    COMMAND
                    ${CMAKE_COMMAND}
                    -E
                    copy_if_different
                    "${_src}"
                    "${_dst}"
                )
            endforeach()
        endif()
    endforeach()

    # Remove CORE from AIO if it exists (keep rest intact)
    list(
        APPEND
        _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        remove
        "${AIO_DIR}/CORE"
    )
    list(
        APPEND
        _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        touch
        ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
    )

    add_custom_command(
        OUTPUT
            ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
            ${_prepare_aio_cmds}
        DEPENDS ${_AIO_PACKAGE_FILES} ${PROJECT_NAME}
    )

    add_custom_target(
        PREPARE_AIO
        ALL
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
    )

    # Only copy shaders when HLSL files change; copy individually so unchanged
    # files do not get their timestamps updated.
    file(
        GLOB_RECURSE _package_shaders
        LIST_DIRECTORIES FALSE
        "${CMAKE_SOURCE_DIR}/package/Shaders/*"
    )
    set(_shader_copy_cmds)
    foreach(_src IN LISTS _package_shaders)
        file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}/package/Shaders" "${_src}")
        set(_dst "${AIO_DIR}/Shaders/${_rel}")
        get_filename_component(_dst_dir "${_dst}" DIRECTORY)
        list(
            APPEND
            _shader_copy_cmds
            COMMAND
            ${CMAKE_COMMAND}
            -E
            make_directory
            "${_dst_dir}"
            COMMAND
            ${CMAKE_COMMAND}
            -E
            copy_if_different
            "${_src}"
            "${_dst}"
        )
    endforeach()
    # feature shader folders
    foreach(_fpath IN LISTS FEATURE_PATHS)
        if(EXISTS "${_fpath}/Shaders")
            file(
                GLOB_RECURSE _feat_shaders
                LIST_DIRECTORIES FALSE
                "${_fpath}/Shaders/*"
            )
            get_filename_component(_feat_name "${_fpath}" NAME)
            foreach(_src IN LISTS _feat_shaders)
                file(RELATIVE_PATH _rel "${_fpath}/Shaders" "${_src}")
                # Place feature shader files directly under AIO_DIR/Shaders to preserve expected include paths
                # This matches the package shader layout and ensures includes like "TerrainShadows/..." resolve correctly
                set(_dst "${AIO_DIR}/Shaders/${_rel}")
                get_filename_component(_dst_dir "${_dst}" DIRECTORY)
                list(
                    APPEND
                    _shader_copy_cmds
                    COMMAND
                    ${CMAKE_COMMAND}
                    -E
                    make_directory
                    "${_dst_dir}"
                    COMMAND
                    ${CMAKE_COMMAND}
                    -E
                    copy_if_different
                    "${_src}"
                    "${_dst}"
                )
            endforeach()
        endif()
    endforeach()

    add_custom_command(
        OUTPUT copy_shaders.stamp
        COMMAND
            ${CMAKE_COMMAND} -E make_directory "${AIO_DIR}/Shaders"
            ${_shader_copy_cmds}
        COMMAND ${CMAKE_COMMAND} -E touch copy_shaders.stamp
        DEPENDS ${HLSL_FILES}
        COMMENT "Copying changed shaders into AIO/Shaders"
    )

    # Standalone target for preparing shaders for CI validation
    # This allows shader validation to run without waiting for the full build
    add_custom_target(
        prepare_shaders
        DEPENDS copy_shaders.stamp
        COMMENT "Preparing shaders for validation"
    )
endif()

# Automatic deployment to CommunityShaders output directory.
if(AUTO_PLUGIN_DEPLOYMENT)
    set(DEPLOY_TARGET_HASHES)
    if(WIN32)
        # Write a small wrapper once at configure time to normalize robocopy exit codes.
        set(ROBOCOPY_WRAPPER "${CMAKE_BINARY_DIR}/robocopy_wrapper.cmd")
        file(
            WRITE
            ${ROBOCOPY_WRAPPER}
            "@echo off\r\nrem Robocopy wrapper: forwards all args to robocopy and normalizes exit codes\r\nrobocopy %*\r\nset rc=%ERRORLEVEL%\r\nif %rc% GEQ 8 exit /b %rc%\r\nexit /b 0\r\n"
        )

        foreach(DEPLOY_TARGET $ENV{CommunityShadersOutputDir})
            message("Deploying AIO to ${DEPLOY_TARGET} (incremental)")

            # Ensure destination root exists
            add_custom_command(
                TARGET ${PROJECT_NAME}
                POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_TARGET}"
            )

            string(MD5 DEPLOY_TARGET_HASH ${DEPLOY_TARGET})

            # Incremental copy (non-shaders) - produce a stamp so the COPY_SHADERS
            # target can depend on both shader and non-shader deploy steps.
            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}_deploy.stamp
                COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_TARGET}"
                COMMAND
                    ${ROBOCOPY_WRAPPER} "${AIO_DIR}" "${DEPLOY_TARGET}" "/E"
                    "/XD" "${AIO_DIR}/Shaders" "/COPY:DAT" "/XO" "/R:1" "/W:1"
                    "/NFL" "/NDL" "/NJH" "/NJS"
                COMMAND
                    ${CMAKE_COMMAND} -E touch ${DEPLOY_TARGET_HASH}_deploy.stamp
                DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
                COMMENT
                    "Incremental deploy (excluding Shaders) to ${DEPLOY_TARGET} (robocopy-wrapper)"
            )

            # Ensure plugin DLL/PDB are copied directly to the target SKSE/Plugins
            # folder in case robocopy rules do not copy them as expected.
            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}_plugin.stamp
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${DEPLOY_TARGET}/SKSE/Plugins"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:${PROJECT_NAME}>
                    "${DEPLOY_TARGET}/SKSE/Plugins/$<TARGET_FILE_NAME:${PROJECT_NAME}>"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_PDB_FILE:${PROJECT_NAME}>
                    "${DEPLOY_TARGET}/SKSE/Plugins/$<TARGET_PDB_FILE_NAME:${PROJECT_NAME}>"
                COMMAND
                    ${CMAKE_COMMAND} -E touch ${DEPLOY_TARGET_HASH}_plugin.stamp
                DEPENDS
                    ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
                    ${PROJECT_NAME}
                COMMENT "Copy plugin DLL/PDB to ${DEPLOY_TARGET}/SKSE/Plugins"
            )

            list(APPEND DEPLOY_TARGET_HASHES ${DEPLOY_TARGET_HASH}_plugin.stamp)

            # Incremental shader copy (only changed/new shader files are copied)
            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}.stamp
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${DEPLOY_TARGET}/Shaders"
                COMMAND
                    ${ROBOCOPY_WRAPPER} "${AIO_DIR}/Shaders"
                    "${DEPLOY_TARGET}/Shaders" "/E" "/COPY:DAT" "/XO" "/R:1"
                    "/W:1" "/NFL" "/NDL" "/NJH" "/NJS"
                COMMAND ${CMAKE_COMMAND} -E touch ${DEPLOY_TARGET_HASH}.stamp
                DEPENDS
                    copy_shaders.stamp
                    ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
                COMMENT
                    "Incremental shader copy to ${DEPLOY_TARGET}/Shaders (robocopy-wrapper)"
            )

            list(APPEND DEPLOY_TARGET_HASHES ${DEPLOY_TARGET_HASH}_deploy.stamp)
            list(APPEND DEPLOY_TARGET_HASHES ${DEPLOY_TARGET_HASH}.stamp)
        endforeach()
    else()
        # AUTO_PLUGIN_DEPLOYMENT is enabled but the host is not Windows. Do
        # not attempt to deploy to local Skyrim directories on non-Windows
        # systems; instead provide a minimal COPY_SHADERS target so CI jobs
        # that only prepare shaders still work.
        message(
            WARNING
            "AUTO_PLUGIN_DEPLOYMENT is enabled but not supported on this platform; skipping deployment to CommunityShadersOutputDir"
        )
    endif()

    add_custom_target(
        COPY_SHADERS
        ALL
        DEPENDS copy_shaders.stamp ${DEPLOY_TARGET_HASHES}
        COMMENT "Prepare and copy AIO/shaders to CommunityShadersOutputDir"
    )
endif()

if(NOT DEFINED ENV{CommunityShadersOutputDir})
    message(
        "When using AUTO_PLUGIN_DEPLOYMENT option, you need to set environment variable 'CommunityShadersOutputDir'"
    )
endif()

# Zip base CommunityShaders and all addons as their own 7z in dist folder
if(ZIP_TO_DIST)
    set(ZIP_DIR "${CMAKE_CURRENT_BINARY_DIR}/zip")
    message("Copying base CommunityShader into ${ZIP_DIR}.")
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND
            ${CMAKE_COMMAND} -E remove_directory "${ZIP_DIR}"
            ${CMAKE_SOURCE_DIR}/dist
        COMMAND
            ${CMAKE_COMMAND} -E make_directory "${ZIP_DIR}/SKSE/Plugins"
            ${CMAKE_SOURCE_DIR}/dist
        COMMAND
            ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/package
            "${ZIP_DIR}"
        COMMAND
            ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${PROJECT_NAME}>
            "${ZIP_DIR}/SKSE/Plugins/"
        COMMAND
            ${CMAKE_COMMAND} -E copy $<TARGET_PDB_FILE:${PROJECT_NAME}>
            "${ZIP_DIR}/SKSE/Plugins/"
    )
    foreach(FEATURE_PATH ${FEATURE_PATHS})
        if(EXISTS "${FEATURE_PATH}/CORE")
            add_custom_command(
                TARGET ${PROJECT_NAME}
                POST_BUILD
                COMMAND
                    ${CMAKE_COMMAND} -E copy_directory ${FEATURE_PATH}
                    "${ZIP_DIR}"
            )
        endif()
    endforeach()
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E remove "${ZIP_DIR}/CORE"
    )

    set(TARGET_ZIP "${PROJECT_NAME}-${UTC_NOW}.7z")
    message("Zipping ${ZIP_DIR} to ${CMAKE_SOURCE_DIR}/dist/${TARGET_ZIP}")
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND
            ${CMAKE_COMMAND} -E tar cf ${CMAKE_SOURCE_DIR}/dist/${TARGET_ZIP}
            --format=7zip -- .
        WORKING_DIRECTORY ${ZIP_DIR}
    )

    foreach(FEATURE_PATH ${FEATURE_PATHS})
        if(EXISTS "${FEATURE_PATH}/CORE")
            continue()
        endif()
        get_filename_component(FEATURE ${FEATURE_PATH} NAME)
        message(
            "Zipping ${FEATURE_PATH} to ${CMAKE_SOURCE_DIR}/dist/${FEATURE}-${UTC_NOW}.7z"
        )
        add_custom_command(
            TARGET ${PROJECT_NAME}
            POST_BUILD
            COMMAND
                ${CMAKE_COMMAND} -E tar cf
                ${CMAKE_SOURCE_DIR}/dist/${FEATURE}-${UTC_NOW}.7z --format=7zip
                -- .
            WORKING_DIRECTORY ${FEATURE_PATH}
        )
    endforeach()
endif()

# Create a AIO zip for easier testing
if(AIO_ZIP_TO_DIST)
    if(NOT ZIP_TO_DIST)
        add_custom_command(
            TARGET ${PROJECT_NAME}
            POST_BUILD
            COMMAND
                ${CMAKE_COMMAND} -E remove_directory ${CMAKE_SOURCE_DIR}/dist
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/dist
        )
    endif()

    # Create a stamp-producing custom command for the AIO archive so CMake
    # only rebuilds the archive when its inputs change. The archive filename
    # keeps the UTC timestamp as before, but the command writes a stable
    # stamp file that CMake can track as OUTPUT.
    set(TARGET_AIO_ZIP "${PROJECT_NAME}_AIO-${UTC_NOW}.7z")
    set(AIO_ARCHIVE "${CMAKE_SOURCE_DIR}/dist/${TARGET_AIO_ZIP}")
    set(AIO_ZIP_STAMP "${CMAKE_CURRENT_BINARY_DIR}/aio_package.stamp")

    message("Zipping ${AIO_DIR} to ${AIO_ARCHIVE}")

    add_custom_command(
        OUTPUT ${AIO_ZIP_STAMP}
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/dist"
        COMMAND ${CMAKE_COMMAND} -E tar cf ${AIO_ARCHIVE} --format=7zip -- .
        COMMAND ${CMAKE_COMMAND} -E touch ${AIO_ZIP_STAMP}
        WORKING_DIRECTORY ${AIO_DIR}
        DEPENDS PREPARE_AIO
        COMMENT "Creating AIO archive ${AIO_ARCHIVE}"
    )

    add_custom_target(AIO_ZIP_PACKAGE ALL DEPENDS ${AIO_ZIP_STAMP})
endif()

if(NOT DEFINED ENV{CommunityShadersOutputDir})
    message(
        "When using AUTO_PLUGIN_DEPLOYMENT option, you need to set environment variable 'CommunityShadersOutputDir'"
    )
endif()

# #######################################################################################################################
# # Manual packaging targets (Package-XXX)
# #######################################################################################################################

set(DIST_PATH "${CMAKE_SOURCE_DIR}/dist")
file(MAKE_DIRECTORY "${CMAKE_SOURCE_DIR}/dist")

set(CORE_PACKAGE "${DIST_PATH}/${PROJECT_NAME}-${UTC_NOW}.7z")

# CORE_SOURCES = all content copied to the AIO directory + the SKSE plugin dll
file(
    GLOB_RECURSE CORE_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/package/*"
)
# Add SKSE plugin dll as dependency (use target-file generator expression so CMake
# knows the actual output path of the target at build time)
list(APPEND CORE_SOURCES "$<TARGET_FILE:${PROJECT_NAME}>")

set(CORE_FEATURE_PATHS "${CMAKE_SOURCE_DIR}/package/")

foreach(FEATURE_PATH ${FEATURE_PATHS})
    if(EXISTS "${FEATURE_PATH}/CORE")
        list(APPEND CORE_FEATURE_PATHS "${FEATURE_PATH}/")
        file(GLOB_RECURSE FEATURE_SOURCES CONFIGURE_DEPENDS "${FEATURE_PATH}/*")
        list(APPEND CORE_SOURCES ${FEATURE_SOURCES})
    endif()
endforeach()

# Core package
set(FEATURE_PATH "${CMAKE_BINARY_DIR}/Core")
file(MAKE_DIRECTORY ${FEATURE_PATH})
add_custom_command(
    OUTPUT ${CORE_PACKAGE}
    DEPENDS ${CORE_SOURCES}
    COMMAND
        ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --prefix ${FEATURE_PATH}
        --component SKSE
    COMMAND
        ${CMAKE_COMMAND} -E copy_directory ${CORE_FEATURE_PATHS} ${FEATURE_PATH}
    COMMAND ${CMAKE_COMMAND} -E rm -f -- ${FEATURE_PATH}/Core
    COMMAND ${CMAKE_COMMAND} -E tar cfv ${CORE_PACKAGE} --format=7zip -- .
    WORKING_DIRECTORY ${FEATURE_PATH}
    COMMENT "Creating Core zip package"
)
add_custom_target("Package-Core" DEPENDS ${CORE_PACKAGE})

# Feature packages
foreach(FEATURE_PATH ${FEATURE_PATHS})
    if(EXISTS "${FEATURE_PATH}/CORE")
        continue()
    endif()

    list(APPEND CORE_FEATURE_PATHS "${FEATURE_PATH}/")
    file(GLOB_RECURSE FEATURE_SOURCES CONFIGURE_DEPENDS "${FEATURE_PATH}/*")
    list(APPEND CORE_SOURCES ${FEATURE_SOURCES})

    get_filename_component(FEATURE ${FEATURE_PATH} NAME)
    set(FEATURE_PACKAGE "${DIST_PATH}/${FEATURE}-${UTC_NOW}.7z")

    add_custom_command(
        OUTPUT ${FEATURE_PACKAGE}
        COMMAND
            ${CMAKE_COMMAND} -E tar cfv ${FEATURE_PACKAGE} --format=7zip -- .
        WORKING_DIRECTORY "${FEATURE_PATH}"
        DEPENDS ${FEATURE_SOURCES}
        COMMENT "Creating ${FEATURE} zip package"
    )

    string(REPLACE " " "" FEATURE ${FEATURE})
    string(REPLACE "-" "" FEATURE ${FEATURE})
    add_custom_target("Package-${FEATURE}" DEPENDS ${FEATURE_PACKAGE})
endforeach()

# AIO Folder target
add_custom_command(
    OUTPUT ${AIO_DIR}/SKSE/Plugins/${PROJECT_NAME}.dll
    DEPENDS ${CORE_SOURCES}
    COMMAND ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --prefix ${AIO_DIR}
    COMMENT "Installing to AIO folder"
)
add_custom_target("AIO" DEPENDS ${AIO_DIR}/SKSE/Plugins/${PROJECT_NAME}.dll)

# Manual AIO package target
set(AIO_PACKAGE "${DIST_PATH}/${PROJECT_NAME}_AIO-${UTC_NOW}.7z")
add_custom_command(
    OUTPUT ${AIO_PACKAGE}
    DEPENDS ${CORE_SOURCES}
    COMMAND ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --prefix ${AIO_DIR}
    COMMAND ${CMAKE_COMMAND} -E tar cfv ${AIO_PACKAGE} --format=7zip -- .
    WORKING_DIRECTORY ${AIO_DIR}
    COMMENT "Creating AIO zip package (manual)"
)
add_custom_target("Package-AIO-Manual" DEPENDS ${AIO_PACKAGE})

message("*************************************************************")
message("Community Shaders configuration complete")
message("To prepare a ZIP package of AIO, Core, or Features")
message("  Build cmake targets:")
message("    - Package-Core: Core package")
message("    - Package-AIO-Manual: AIO package (manual)")
message("    - Package-<Feature>: Individual feature packages")
message("  Or use cmake --install for custom deployment:")
message("    cmake --install ./build/ALL --prefix <TARGET_DIR>")
message("Try switching to build preset 'Dev' for faster iteration time")
message("*************************************************************")
