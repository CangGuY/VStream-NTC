cmake_minimum_required(VERSION 3.24)
project(VStream-NTC
    VERSION   0.1.0
    LANGUAGES CXX
)

# ── C++20 ───────────────────────────────────────────────────────────
set(CMAKE_CXX_STANDARD          20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS        OFF)

# Force x64 (this project is Windows x64 only)
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "VStream-NTC requires a 64-bit build (x64).")
endif()

# ── MASM for x64 trampoline exports ────────────────────────────────
enable_language(ASM_MASM)

# ── Third-party dependencies (vcpkg preferred, FetchContent fallback) ─
find_package(minhook CONFIG QUIET)
find_package(lz4     CONFIG QUIET)
find_package(xxHash  CONFIG QUIET)

if(minhook_FOUND AND lz4_FOUND AND xxHash_FOUND)
    set(VSTC_MINHOOK_TARGET minhook::minhook)
    set(VSTC_LZ4_TARGET     lz4::lz4)
    set(VSTC_XXHASH_TARGET  xxHash::xxhash)
else()
    include(FetchContent)

    if(NOT minhook_FOUND)
        FetchContent_Declare(minhook
            URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.4.tar.gz
        )
        FetchContent_MakeAvailable(minhook)
        set(VSTC_MINHOOK_TARGET minhook)
    else()
        set(VSTC_MINHOOK_TARGET minhook::minhook)
    endif()

    if(NOT lz4_FOUND)
        FetchContent_Declare(lz4_src
            URL https://github.com/lz4/lz4/archive/refs/tags/v1.10.0.tar.gz
        )
        FetchContent_MakeAvailable(lz4_src)
        add_library(lz4 STATIC "${lz4_src_SOURCE_DIR}/lib/lz4.c")
        target_include_directories(lz4 PUBLIC "${lz4_src_SOURCE_DIR}/lib")
        target_compile_definitions(lz4 PUBLIC LZ4_STATIC_LINKING_ONLY)
        set(VSTC_LZ4_TARGET lz4)
    else()
        set(VSTC_LZ4_TARGET lz4::lz4)
    endif()

    if(NOT xxHash_FOUND)
        FetchContent_Declare(xxhash_src
            URL https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.3.tar.gz
        )
        FetchContent_MakeAvailable(xxhash_src)
        add_library(xxhash INTERFACE)
        target_include_directories(xxhash INTERFACE "${xxhash_src_SOURCE_DIR}")
        target_compile_definitions(xxhash INTERFACE XXH_INLINE_ALL)
        set(VSTC_XXHASH_TARGET xxhash)
    else()
        set(VSTC_XXHASH_TARGET xxHash::xxhash)
    endif()
endif()

# ── Source file collection ─────────────────────────────────────────
set(VSTC_CORE_HEADERS
    src/core/vstc_config.h
    src/core/vstc_log.h
    src/core/vstc_settings.h
    src/core/bcn_utils.h
    src/core/managed_texture.h
    src/core/vstc_core.h
)

set(VSTC_DUMP_HEADERS
    src/dump/dds_io.h
    src/dump/texture_dumper.h
)

set(VSTC_PAK_HEADERS
    src/pak/ntcpak_format.h
    src/pak/ntcpak_archive.h
    src/pak/ntcpak_builder.h
    src/pak/zip_reader.h
)

set(VSTC_CODEC_HEADERS
    src/codec/cold_codec_backend.h
    src/codec/bcn_cpu_codec.h
    src/codec/neural_latent_codec.h
    src/codec/libntc_adapter.h
)

set(VSTC_GPU_HEADERS
    src/gpu/dx12_compute_shaders.h
    src/gpu/dx12_compute_backend.h
)

set(VSTC_PROXY_HEADERS
    src/proxy/texture2d_proxy.h
    src/proxy/device_proxy.h
    src/proxy/context_proxy.h
    src/proxy/swapchain_proxy.h
)

set(VSTC_MANAGER_HEADERS
    src/manager/srv_map.h
    src/manager/texture_registry.h
    src/manager/lru_scheduler.h
    src/manager/deferred_release.h
    src/manager/vram_monitor.h
)

set(VSTC_STREAMING_HEADERS
    src/streaming/spsc_ring.h
    src/streaming/pinned_pool.h
    src/streaming/staging_pool.h
    src/streaming/staging_shadow.h
    src/streaming/lz4_cache.h
    src/streaming/worker_thread.h
)

set(VSTC_HASH_HEADERS
    src/hash/texture_fingerprint.h
)

set(VSTC_ENTRY_HEADERS
    src/entry/d3d11_proxy_entry.h
    src/entry/process_filter.h
)

# Implementation files
set(VSTC_SOURCES
    src/core/vstc_settings.cpp
    src/core/vstc_core.cpp
    src/dump/dds_io.cpp
    src/dump/texture_dumper.cpp
    src/pak/ntcpak_archive.cpp
    src/pak/ntcpak_builder.cpp
    src/codec/bcn_cpu_codec.cpp
    src/codec/neural_latent_codec.cpp
    src/codec/libntc_adapter.cpp
    src/gpu/dx12_compute_backend.cpp
    src/streaming/staging_shadow.cpp
    src/streaming/worker_thread.cpp
    src/proxy/texture2d_proxy.cpp
    src/proxy/device_proxy.cpp
    src/proxy/context_proxy.cpp
    src/proxy/swapchain_proxy.cpp
    src/entry/dllmain.cpp
)

set(VSTC_ASM_SOURCES
    src/entry/trampoline_x64.asm
)

# ── Build target: d3d11.dll (proxy DLL) ────────────────────────────
add_library(d3d11_proxy SHARED
    ${VSTC_SOURCES}
    ${VSTC_ASM_SOURCES}
    ${VSTC_CORE_HEADERS}
    ${VSTC_DUMP_HEADERS}
    ${VSTC_PAK_HEADERS}
    ${VSTC_CODEC_HEADERS}
    ${VSTC_GPU_HEADERS}
    ${VSTC_PROXY_HEADERS}
    ${VSTC_MANAGER_HEADERS}
    ${VSTC_STREAMING_HEADERS}
    ${VSTC_HASH_HEADERS}
    ${VSTC_ENTRY_HEADERS}
    src/entry/exports.def
)

# Output as d3d11.dll
set_target_properties(d3d11_proxy PROPERTIES
    OUTPUT_NAME "d3d11"
    PREFIX      ""
    SUFFIX      ".dll"
)

target_include_directories(d3d11_proxy PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

set(VSTC_LIBNTC_INC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/RTXNTC/libraries/RTXNTC-Library/include")
if(EXISTS "${VSTC_LIBNTC_INC}/libntc/ntc.h")
    target_include_directories(d3d11_proxy SYSTEM PRIVATE "${VSTC_LIBNTC_INC}")
    target_compile_definitions(d3d11_proxy PRIVATE VSTC_HAS_LIBNTC_HEADERS=1)
endif()

target_link_libraries(d3d11_proxy PRIVATE
    ${VSTC_MINHOOK_TARGET}  # DXGI SwapChain creation fallback hook & injector mode
    ${VSTC_LZ4_TARGET}      # Mip0 cold-storage compression
    ${VSTC_XXHASH_TARGET}   # Texture fingerprinting
    dxgi.lib                # IDXGIAdapter3::QueryVideoMemoryInfo
    dxguid.lib              # COM GUIDs
    d3d12.lib               # Standalone DX12 Compute worker device
    d3dcompiler.lib         # In-memory HLSL CS 5.0 compilation
)

# ── Compiler flags ─────────────────────────────────────────────────
target_compile_definitions(d3d11_proxy PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    VSTC_VERSION="${PROJECT_VERSION}"
)

if(MSVC)
    target_compile_options(d3d11_proxy PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/W4>
        $<$<COMPILE_LANGUAGE:CXX>:/WX>
        $<$<COMPILE_LANGUAGE:CXX>:/GR->
        $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
        $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
        $<$<COMPILE_LANGUAGE:CXX>:/utf-8>
    )
    # Release-specific: favor speed, whole-program optimization (CXX only, not MASM)
    target_compile_options(d3d11_proxy PRIVATE
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/O2 /Ob2 /GL /Gw>
    )
    target_link_options(d3d11_proxy PRIVATE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    )
endif()

# ── Module definition file for export forwarding ───────────────────
# The .def file is already listed in sources; CMake picks it up for the linker.

# ── IDE source grouping ───────────────────────────────────────────
source_group("Core"      FILES ${VSTC_CORE_HEADERS})
source_group("Proxy"     FILES ${VSTC_PROXY_HEADERS})
source_group("Manager"   FILES ${VSTC_MANAGER_HEADERS})
source_group("Streaming" FILES ${VSTC_STREAMING_HEADERS})
source_group("Hash"      FILES ${VSTC_HASH_HEADERS})
source_group("Entry"     FILES ${VSTC_SOURCES} ${VSTC_ASM_SOURCES} ${VSTC_ENTRY_HEADERS} src/entry/exports.def)

# ── Offline Packer Tool: vstc_packer.exe ───────────────────────────
add_executable(vstc_packer
    tools/vstc_packer.cpp
    src/dump/dds_io.cpp
    src/pak/ntcpak_archive.cpp
    src/pak/ntcpak_builder.cpp
    src/pak/zip_reader.cpp
    src/codec/bcn_cpu_codec.cpp
    src/codec/neural_latent_codec.cpp
)
target_include_directories(vstc_packer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(vstc_packer PRIVATE
    ${VSTC_LZ4_TARGET}
    ${VSTC_XXHASH_TARGET}
    advapi32.lib
    dxgi.lib
    dxguid.lib
)
target_compile_definitions(vstc_packer PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
if(MSVC)
    target_compile_options(vstc_packer PRIVATE /W4 /WX /EHsc /utf-8 /Zc:__cplusplus)
endif()

# ── Optional DX11 End-to-End Smoke Test & Unit Tests ───────────────
option(VSTC_BUILD_TESTS "Build DX11 GPU smoke test executable" ON)
if(VSTC_BUILD_TESTS)
    add_executable(vstc_smoke_test tests/dx11_smoke_test.cpp)
    set_target_properties(vstc_smoke_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test_bin"
    )
    target_include_directories(vstc_smoke_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(MSVC)
        target_compile_options(vstc_smoke_test PRIVATE /W4 /EHsc /utf-8)
    endif()
    add_dependencies(vstc_smoke_test d3d11_proxy vstc_packer)
    add_custom_command(TARGET d3d11_proxy POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/test_bin"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:d3d11_proxy>
            "${CMAKE_BINARY_DIR}/test_bin/d3d11.dll"
    )
    add_custom_command(TARGET vstc_smoke_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:d3d11_proxy>
            $<TARGET_FILE_DIR:vstc_smoke_test>/d3d11.dll
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:vstc_packer>
            $<TARGET_FILE_DIR:vstc_smoke_test>/vstc_packer.exe
    )

    add_executable(vstc_unit_test
        tests/vstc_unit_test.cpp
        src/dump/dds_io.cpp
        src/dump/texture_dumper.cpp
        src/pak/ntcpak_archive.cpp
        src/pak/ntcpak_builder.cpp
        src/pak/zip_reader.cpp
        src/codec/bcn_cpu_codec.cpp
        src/codec/neural_latent_codec.cpp
        src/codec/libntc_adapter.cpp
        src/gpu/dx12_compute_backend.cpp
        src/core/vstc_settings.cpp
    )
    set_target_properties(vstc_unit_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test_bin"
    )
    target_include_directories(vstc_unit_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(EXISTS "${VSTC_LIBNTC_INC}/libntc/ntc.h")
        target_include_directories(vstc_unit_test SYSTEM PRIVATE "${VSTC_LIBNTC_INC}")
        target_compile_definitions(vstc_unit_test PRIVATE VSTC_HAS_LIBNTC_HEADERS=1)
    endif()
    target_link_libraries(vstc_unit_test PRIVATE
        ${VSTC_LZ4_TARGET}
        ${VSTC_XXHASH_TARGET}
        d3d11.lib
        d3d12.lib
        dxgi.lib
        dxguid.lib
        d3dcompiler.lib
    )
    target_compile_definitions(vstc_unit_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    if(MSVC)
        target_compile_options(vstc_unit_test PRIVATE /W4 /WX /EHsc /utf-8)
    endif()

    add_executable(vstc_bench
        tests/vstc_bench.cpp
        src/codec/bcn_cpu_codec.cpp
    )
    set_target_properties(vstc_bench PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test_bin"
    )
    target_include_directories(vstc_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(vstc_bench PRIVATE
        dxgi.lib
        dxguid.lib
        d3dcompiler.lib
        psapi.lib
    )
    target_compile_definitions(vstc_bench PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    if(MSVC)
        target_compile_options(vstc_bench PRIVATE /W4 /WX /EHsc /utf-8)
    endif()
    add_dependencies(vstc_bench d3d11_proxy vstc_packer)
endif()
