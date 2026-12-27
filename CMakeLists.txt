cmake_minimum_required(VERSION 3.20)
cmake_policy(SET CMP0091 NEW)

project(ArkDLSSMod LANGUAGES C CXX ASM_MASM)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ArkDLSSMod requires MSVC x64 compiler.")
endif()

# Statically link MSVC runtime (/MT) so proxy DLL never conflicts with ARK's VS2017 msvcp140.dll
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

# Fetch MinHook v1.3.3 (v1.3.3 has no CMakeLists.txt, build static library directly)
FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        v1.3.3
)
FetchContent_MakeAvailable(minhook)

add_library(minhook_static STATIC
    ${minhook_SOURCE_DIR}/src/buffer.c
    ${minhook_SOURCE_DIR}/src/hook.c
    ${minhook_SOURCE_DIR}/src/trampoline.c
    ${minhook_SOURCE_DIR}/src/hde/hde64.c
)
target_include_directories(minhook_static PUBLIC
    ${minhook_SOURCE_DIR}/include
)

# Fetch Dear ImGui v1.91.8
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.8
)
FetchContent_MakeAvailable(imgui)

# Build ImGui DX11 + Win32 static library
add_library(imgui_dx11 STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui_dx11 PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_compile_definitions(imgui_dx11 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(imgui_dx11 PUBLIC d3d11 dxgi user32 gdi32)

# Target 1: Mod Proxy DLL (compiled as xinput1_3.dll)
add_library(ark_dlss_mod SHARED
    src/core/dllmain.cpp
    src/core/logger.cpp
    src/core/config.cpp
    src/core/xinput_proxy.asm
    src/core/xinput1_3.def

    src/hooks/dx11_hooks.cpp
    src/hooks/ue4_hooks.cpp
    src/hooks/ue4_pdb_scanner.cpp

    src/pipeline/frame_inspector.cpp
    src/pipeline/jitter_controller.cpp
    src/pipeline/resource_tracker.cpp
    src/pipeline/velocity_combine.cpp

    src/upscaler/sl_dx11_backend.cpp
    src/upscaler/sl_dx12_backend.cpp

    src/interop/fake_swapchain.cpp
    src/interop/dx12_companion.cpp
    src/interop/shared_surface.cpp

    src/ui/overlay.cpp
)

set_target_properties(ark_dlss_mod PROPERTIES
    OUTPUT_NAME "xinput1_3"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>"
)

target_include_directories(ark_dlss_mod PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline/include
)

target_compile_definitions(ark_dlss_mod PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    ARK_DLSS_STAGE=3
)

target_compile_options(ark_dlss_mod PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /EHsc /utf-8 /MP>
)

target_link_libraries(ark_dlss_mod PRIVATE
    minhook_static
    imgui_dx11
    d3d11
    d3d12
    dxgi
    d3dcompiler
    dbghelp
    user32
    gdi32
    dwmapi
)

# Target 2: Standalone Offline PDB Symbol Inspector CLI
add_executable(ark_pdb_inspector
    src/tools/pdb_inspector_main.cpp
    src/hooks/ue4_pdb_scanner.cpp
    src/core/logger.cpp
)

set_target_properties(ark_pdb_inspector PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>"
)

target_include_directories(ark_pdb_inspector PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(ark_pdb_inspector PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

target_compile_options(ark_pdb_inspector PRIVATE
    /W4 /permissive- /EHsc /utf-8 /MP
)

target_link_libraries(ark_pdb_inspector PRIVATE
    dbghelp
)

set(ARK_SL_BIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline/bin/x64")
set(ARK_PAYLOAD_FILE "${CMAKE_BINARY_DIR}/payload.lzms")

if(EXISTS "${ARK_SL_BIN_DIR}/sl.interposer.dll" AND EXISTS "${ARK_SL_BIN_DIR}/nvngx_dlssg.dll")
    # Target 3: Build-time LZMS payload packer for single-file installer
    add_executable(ark_payload_packer
        src/installer/payload_packer_main.cpp
    )

    set_target_properties(ark_payload_packer PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>"
    )

    target_include_directories(ark_payload_packer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )

    target_compile_definitions(ark_payload_packer PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
    )

    target_compile_options(ark_payload_packer PRIVATE
        /W4 /permissive- /EHsc /utf-8 /MP
    )

    target_link_libraries(ark_payload_packer PRIVATE
        cabinet
    )

    add_custom_command(
        OUTPUT "${ARK_PAYLOAD_FILE}"
        COMMAND "$<TARGET_FILE:ark_payload_packer>"
                "${ARK_PAYLOAD_FILE}"
                "$<TARGET_FILE:ark_dlss_mod>"
                "${ARK_SL_BIN_DIR}"
        DEPENDS
            ark_payload_packer
            ark_dlss_mod
            "${ARK_SL_BIN_DIR}/sl.interposer.dll"
            "${ARK_SL_BIN_DIR}/sl.common.dll"
            "${ARK_SL_BIN_DIR}/sl.dlss.dll"
            "${ARK_SL_BIN_DIR}/sl.dlss_g.dll"
            "${ARK_SL_BIN_DIR}/sl.pcl.dll"
            "${ARK_SL_BIN_DIR}/sl.reflex.dll"
            "${ARK_SL_BIN_DIR}/nvngx_dlss.dll"
            "${ARK_SL_BIN_DIR}/nvngx_dlssg.dll"
        COMMENT "Packing xinput1_3.dll + Streamline/NGX DLLs into LZMS payload..."
        VERBATIM
    )

    add_custom_target(ark_payload_gen DEPENDS "${ARK_PAYLOAD_FILE}")

    # Target 4: Standalone single-file Native Win32 GUI Installer with GitHub Auto-Update
    add_executable(ark_dlss_installer WIN32
        src/installer/installer_main.cpp
        src/installer/installer.rc
    )

    set_target_properties(ark_dlss_installer PROPERTIES
        OUTPUT_NAME "ArkDLSS_Installer"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>"
    )

    add_dependencies(ark_dlss_installer ark_payload_gen)

    target_include_directories(ark_dlss_installer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_BINARY_DIR}
    )

    target_compile_definitions(ark_dlss_installer PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        ARK_MOD_VERSION="v1.0.0"
    )

    target_compile_options(ark_dlss_installer PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /EHsc /utf-8 /MP>
    )

    target_link_libraries(ark_dlss_installer PRIVATE
        cabinet
        winhttp
        dxgi
        comctl32
        ole32
        shell32
        advapi32
        user32
        gdi32
    )
else()
    message(STATUS "Streamline runtime DLLs not found in ${ARK_SL_BIN_DIR}; skipping ArkDLSS_Installer target.")
endif()
