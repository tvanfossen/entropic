# ── External dependencies ────────────────────────────────
# Fetched at configure time via FetchContent. Header-only libraries
# are INTERFACE targets. llama.cpp is a submodule but NOT built in v1.8.0.

include(FetchContent)

# ── spdlog (header-only structured logging) ──────────────
FetchContent_Declare(spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.15.2
    GIT_SHALLOW    TRUE
)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
# v2.0.5: absorbed into librentropic.so; force STATIC regardless of
# top-level BUILD_SHARED_LIBS so no separate libspdlog.so is shipped.
set(BUILD_SHARED_LIBS_SAVED_SPDLOG ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
FetchContent_MakeAvailable(spdlog)
set(BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS_SAVED_SPDLOG})

# ── Catch2 (test framework, BDD-style) ──────────────────
if(ENTROPIC_BUILD_TESTS)
    FetchContent_Declare(Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG        v3.8.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(Catch2)
    list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
    set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} PARENT_SCOPE)
endif()

# ── ryml (YAML parsing — single-header amalgamation) ─────
FetchContent_Declare(ryml
    GIT_REPOSITORY https://github.com/biojppm/rapidyaml.git
    GIT_TAG        v0.7.2
    GIT_SHALLOW    TRUE
)
set(RYML_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RYML_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
# v2.0.5: absorbed into librentropic.so; force STATIC regardless of
# top-level BUILD_SHARED_LIBS, and suppress the separate install rules.
set(RYML_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS_SAVED_RYML ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
FetchContent_MakeAvailable(ryml)
set(BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS_SAVED_RYML})
# Override hidden visibility — ryml symbols must be visible when linked
# into entropic shared libraries (config.so, prompts.so).
set_target_properties(ryml PROPERTIES CXX_VISIBILITY_PRESET default)
set_target_properties(c4core PROPERTIES CXX_VISIBILITY_PRESET default)

# ── llama.cpp ────────────────────────────────────────────
# v1.8.2: Build llama.cpp as part of the inference backend.
# Submodule pinned at f6d944f6d (v2.15.0; was b11009 / fb27a525d from
# v2.13.0, design decision #60 in docs/architecture-cpp.md).

# v2.15.0: entropic's patches over the pinned llama.cpp, applied in order at
# configure. Idempotent: a patch already applied (a re-configure) is skipped.
# A patch that no longer applies (usually after a pin bump) stops configure
# loudly: a silent unpatched build would ship behaviour we decided against.
# Each patch documents what it fixes and when to drop it.
file(GLOB ENTROPIC_LLAMA_PATCHES "${CMAKE_CURRENT_SOURCE_DIR}/patches/llama.cpp/*.patch")
list(SORT ENTROPIC_LLAMA_PATCHES)
foreach(patch IN LISTS ENTROPIC_LLAMA_PATCHES)
    get_filename_component(patch_name "${patch}" NAME)
    execute_process(
        COMMAND git apply --reverse --check "${patch}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/llama.cpp"
        RESULT_VARIABLE patch_present OUTPUT_QUIET ERROR_QUIET)
    if(patch_present EQUAL 0)
        message(STATUS "entropic: llama.cpp patch already applied: ${patch_name}")
    else()
        execute_process(
            COMMAND git apply "${patch}"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/llama.cpp"
            RESULT_VARIABLE patch_rc ERROR_VARIABLE patch_err)
        if(NOT patch_rc EQUAL 0)
            message(FATAL_ERROR
                "entropic: llama.cpp patch ${patch_name} does not apply to the "
                "pinned revision: ${patch_err}\nRebase it onto the new pin, or "
                "drop it if the pin now carries the fix.")
        endif()
        message(STATUS "entropic: applied llama.cpp patch: ${patch_name}")
    endif()
endforeach()
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
# v2.1.8 (gh#37/v1.9.11 Phase 5): enable LLAMA_BUILD_COMMON so the
# libmtmd subdirectory (added explicitly below) can reference the
# `common` target on its CLI executables (which we never build).
# LLAMA_BUILD_TOOLS stays OFF — we add only the mtmd subdirectory,
# not the whole tools/ tree.
set(LLAMA_BUILD_COMMON ON CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
# Bridge ENTROPIC_HAS_CUDA → GGML_CUDA so llama.cpp builds with GPU support
if(ENTROPIC_HAS_CUDA)
    set(GGML_CUDA ON CACHE BOOL "" FORCE)
endif()
# CUDA graphs: disabled by default — no benefit for autoregressive generation
# with growing KV cache (graph invalidated every token). Enable for batch/fixed-shape workloads.
if(NOT DEFINED ENTROPIC_CUDA_GRAPHS)
    set(ENTROPIC_CUDA_GRAPHS OFF)
endif()
set(GGML_CUDA_GRAPHS ${ENTROPIC_CUDA_GRAPHS} CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS_SAVED ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE_SAVED ${CMAKE_POSITION_INDEPENDENT_CODE})
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# v2.0.5: EXCLUDE_FROM_ALL suppresses llama.cpp's unconditional install
# rules (libllama.a, llama-config.cmake, convert_hf_to_gguf.py, llama.pc).
# Our facade absorbs libllama.a as a static dependency; consumers never
# link to llama directly.
add_subdirectory(llama.cpp EXCLUDE_FROM_ALL)
# v2.1.8: pull in libmtmd from the same submodule for multimodal
# inference. The mtmd library lives under llama.cpp/tools/mtmd and
# only links ggml+llama (its sibling CLI executables link `common`
# but are never built thanks to EXCLUDE_FROM_ALL).
#
# llama.cpp's version variables are set in llama.cpp/CMakeLists.txt but
# do not propagate up out of that subdirectory scope. mtmd's CMakeLists
# uses them for set_target_properties(VERSION/SOVERSION ...), so we
# mirror the upstream construction here.
#
# b11009: mtmd switched from the single LLAMA_INSTALL_VERSION to
# LLAMA_VERSION_BASE + LLAMA_VERSION_MAJOR. An undefined VERSION property
# is not an error in CMake — it silently produces an unversioned target —
# so this mirror has to be updated by hand on every pin bump. Values are
# read from extern/llama.cpp/CMakeLists.txt lines 6-9.
if (NOT DEFINED LLAMA_VERSION_MAJOR)
    set(LLAMA_VERSION_MAJOR 1)  # v2.15.0: f6d944f6d is 1.1.0 (was 0.4.1)
    set(LLAMA_VERSION_MINOR 1)
    set(LLAMA_VERSION_PATCH 0)
    set(LLAMA_VERSION_BASE "${LLAMA_VERSION_MAJOR}.${LLAMA_VERSION_MINOR}.${LLAMA_VERSION_PATCH}")
endif()
add_subdirectory(
    llama.cpp/tools/mtmd
    ${CMAKE_BINARY_DIR}/extern/llama-mtmd-build
    EXCLUDE_FROM_ALL)
set(BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS_SAVED})
set(CMAKE_POSITION_INDEPENDENT_CODE ${CMAKE_POSITION_INDEPENDENT_CODE_SAVED})

# ── nlohmann/json (header-only JSON) ────────────────────
FetchContent_Declare(json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.11.3
    GIT_SHALLOW    TRUE
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(json)

# ── cpp-httplib (header-only HTTP/SSE client) ────────────
FetchContent_Declare(httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG        v0.18.3
    GIT_SHALLOW    TRUE
)
set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_REQUIRE_OPENSSL OFF CACHE BOOL "" FORCE)
set(HTTPLIB_REQUIRE_ZLIB OFF CACHE BOOL "" FORCE)
set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(httplib)
