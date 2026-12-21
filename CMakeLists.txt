cmake_minimum_required(VERSION 3.16)

include("${CMAKE_CURRENT_SOURCE_DIR}/.release/version.cmake")

project(backtrack
    VERSION ${APP_RELEASE_VERSION_CORE}
    DESCRIPTION "BackTrack - stem separator (Explode) and MIDI transcriber (Surveil)"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
option(BUILD_SHARED_LIBS "Build shared dependencies" OFF)
option(BACKTRACK_BUILD_TESTS "Build the core unit tests" ON)
option(BACKTRACK_FUZZ "Build the libFuzzer harnesses in fuzz/ (Clang; instruments every target)" OFF)

# Fuzzing (fuzz/README.md): every target, ggml included, is built with
# coverage instrumentation and AddressSanitizer + UndefinedBehaviorSanitizer,
# so the harnesses see into the code they drive. Set before any target exists.
if(BACKTRACK_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "BACKTRACK_FUZZ needs Clang (libFuzzer): -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++")
    endif()
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=undefined
                        -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ---------------------------------------------------------------------------
# Acceleration options (forwarded to ggml), as in Onyx Engine. The CPU
# backend is always built.
# ---------------------------------------------------------------------------
option(BACKTRACK_CUDA   "Build with CUDA support"     OFF)
option(BACKTRACK_VULKAN "Build with Vulkan support"   OFF)
option(BACKTRACK_METAL  "Build with Metal support"    OFF)
option(BACKTRACK_HIP    "Build with ROCm/HIP support" OFF)
option(BACKTRACK_BLAS   "Build with BLAS support"     OFF)

set(GGML_CUDA   ${BACKTRACK_CUDA}   CACHE BOOL "" FORCE)
set(GGML_VULKAN ${BACKTRACK_VULKAN} CACHE BOOL "" FORCE)
set(GGML_METAL  ${BACKTRACK_METAL}  CACHE BOOL "" FORCE)
set(GGML_HIP    ${BACKTRACK_HIP}    CACHE BOOL "" FORCE)
set(GGML_BLAS   ${BACKTRACK_BLAS}   CACHE BOOL "" FORCE)
set(GGML_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(GGML_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
if (EMSCRIPTEN)
    # wasm/: one module file next to its JS, no pthreads (see wasm/README.md).
    set(GGML_WASM_SINGLE_FILE OFF CACHE BOOL "" FORCE)
    set(GGML_OPENMP OFF CACHE BOOL "" FORCE)
    set(BACKTRACK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    # The pipeline reports bad input and cancellation with exceptions.
    add_compile_options(-fwasm-exceptions)
    add_link_options(-fwasm-exceptions)
endif()

# ---------------------------------------------------------------------------
# Vendored ggml, pinned in packaging/vendor/ggml.conf. Resolution order:
#   1. -DBACKTRACK_GGML_DIR=<path>              explicit override
#   2. node_modules/@jxburros/ggml-source       (canonical: npm ci)
#   3. vendor/ggml                              manually placed source tree
# ---------------------------------------------------------------------------
set(BACKTRACK_GGML_DIR "" CACHE PATH "Path to the ggml source tree (overrides auto-detection)")
set(BACKTRACK_GGML_PKG ${CMAKE_CURRENT_SOURCE_DIR}/node_modules/@jxburros/ggml-source)

if (BACKTRACK_GGML_DIR)
    set(BACKTRACK_GGML_SRC ${BACKTRACK_GGML_DIR})
elseif (EXISTS ${BACKTRACK_GGML_PKG}/CMakeLists.txt)
    set(BACKTRACK_GGML_SRC ${BACKTRACK_GGML_PKG})
elseif (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/vendor/ggml/CMakeLists.txt)
    set(BACKTRACK_GGML_SRC ${CMAKE_CURRENT_SOURCE_DIR}/vendor/ggml)
else()
    message(FATAL_ERROR "ggml source tree not found - run: npm ci")
endif()
if (NOT EXISTS ${BACKTRACK_GGML_SRC}/include/gguf.h)
    message(FATAL_ERROR "'${BACKTRACK_GGML_SRC}' is not a ggml source tree")
endif()

file(READ ${CMAKE_CURRENT_SOURCE_DIR}/packaging/vendor/ggml.conf BACKTRACK_VENDOR_SPEC)
if (NOT BACKTRACK_VENDOR_SPEC MATCHES "VENDOR_COMMIT=\"([0-9a-f]+)\"")
    message(FATAL_ERROR "cannot read the pinned ggml commit")
endif()
set(BACKTRACK_GGML_COMMIT "${CMAKE_MATCH_1}")
if (EXISTS ${BACKTRACK_GGML_SRC}/.vendor-source-commit)
    file(READ ${BACKTRACK_GGML_SRC}/.vendor-source-commit BACKTRACK_INSTALLED_COMMIT)
    string(STRIP "${BACKTRACK_INSTALLED_COMMIT}" BACKTRACK_INSTALLED_COMMIT)
    if (NOT BACKTRACK_INSTALLED_COMMIT STREQUAL BACKTRACK_GGML_COMMIT)
        message(FATAL_ERROR "installed ggml source does not match the pinned commit; run npm ci")
    endif()
elseif (BACKTRACK_GGML_SRC STREQUAL BACKTRACK_GGML_PKG)
    message(FATAL_ERROR "installed ggml source has no verifiable commit stamp; run npm ci")
endif()
string(SUBSTRING "${BACKTRACK_GGML_COMMIT}" 0 9 BACKTRACK_GGML_SHORT)
message(STATUS "backtrack: ggml ${BACKTRACK_GGML_SHORT} from ${BACKTRACK_GGML_SRC}")

# ggml reports (and compiles in) `git rev-parse --short HEAD` of its source tree. The vendored
# tree has no .git, so git would answer with BackTrack's own commit: give ggml a stand-in for
# git that answers with the pinned commit instead (and "clean" for its dirty check).
set(BACKTRACK_GGML_GIT_SHIM ${CMAKE_BINARY_DIR}/ggml-commit.cmake)
file(WRITE ${BACKTRACK_GGML_GIT_SHIM}
    "# Stands in for git while ggml is configured (see CMakeLists.txt).\n"
    "if(CMAKE_ARGV3 STREQUAL \"rev-parse\")\n"
    "  execute_process(COMMAND \"\${CMAKE_COMMAND}\" -E echo ${BACKTRACK_GGML_SHORT})\n"
    "endif()\n")
set(GIT_EXE "${CMAKE_COMMAND};-P;${BACKTRACK_GGML_GIT_SHIM}" CACHE INTERNAL "git as ggml sees it: the pinned commit" FORCE)

add_subdirectory(${BACKTRACK_GGML_SRC} ${CMAKE_BINARY_DIR}/ggml)
# Fuzzing: two of Clang's checks are off in ggml's own code (fuzz/README.md, "Not reported").
# function: the CPU backend calls its fp32-to-fp16 converters through void * function pointers
# (ggml-cpu.c, from_float), on every model run, whatever the input. enum: the GGUF reader loads
# a file's type number into its gguf_type enum before checking it (gguf.cpp), and refuses the
# file when it is out of range. Both are upstream code; BackTrack's own code keeps every check.
if(BACKTRACK_FUZZ)
    foreach(target ggml-base ggml-cpu)
        if(TARGET ${target})
            target_compile_options(${target} PRIVATE -fno-sanitize=function,enum)
        endif()
    endforeach()
endif()

# The instruction sets the ggml CPU backend is compiled to require on x86 (GGML_NATIVE builds
# for this machine, GGML_BACKEND_DL picks a variant at run time: then nothing). The apps check
# for them at startup (apps/common/cli.h, require_cpu_features) instead of crashing with an
# illegal instruction on an older CPU.
set(BACKTRACK_CPU_NEEDS "")
if (NOT EMSCRIPTEN AND NOT GGML_NATIVE AND NOT GGML_BACKEND_DL AND
    CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|X86_64|AMD64|amd64|x64|i[3-6]86|x86)$")
    foreach(feature SSE42 AVX AVX2 FMA F16C BMI2)
        if (GGML_${feature})
            list(APPEND BACKTRACK_CPU_NEEDS BACKTRACK_NEEDS_${feature})
        endif()
    endforeach()
    if (MSVC AND GGML_AVX2)
        list(APPEND BACKTRACK_CPU_NEEDS BACKTRACK_NEEDS_FMA BACKTRACK_NEEDS_F16C)  # implied by /arch:AVX2
    endif()
    if (GGML_AVX512)
        list(APPEND BACKTRACK_CPU_NEEDS BACKTRACK_NEEDS_AVX512F)
    endif()
    list(REMOVE_DUPLICATES BACKTRACK_CPU_NEEDS)
endif()
message(STATUS "backtrack: CPU check at startup: ${BACKTRACK_CPU_NEEDS}")

# Warnings for BackTrack's own code (not ggml or third_party).
if (MSVC)
    set(BACKTRACK_WARNINGS /W3)
else()
    set(BACKTRACK_WARNINGS -Wall -Wextra)
endif()

if (MSVC)
    add_compile_options(/utf-8 /bigobj)
endif()

add_library(backtrack-json INTERFACE)  # nlohmann/json (header-only)
target_include_directories(backtrack-json INTERFACE third_party)

# ---------------------------------------------------------------------------
# core/: audio, DSP, music, MIDI, ggml/GGUF helpers.
# ---------------------------------------------------------------------------
add_library(backtrack-core STATIC
    core/src/audio.cpp
    core/src/base64.cpp
    core/src/fft.cpp
    core/src/ggml_util.cpp
    core/src/hcqt.cpp
    core/src/midi.cpp
    core/src/music.cpp
    core/src/stft.cpp
)
target_include_directories(backtrack-core PUBLIC core/include PRIVATE third_party/dr_libs)
target_compile_definitions(backtrack-core PUBLIC BACKTRACK_VERSION="${APP_RELEASE_VERSION}")
target_compile_options(backtrack-core PRIVATE ${BACKTRACK_WARNINGS})
target_link_libraries(backtrack-core PUBLIC ggml)

if (EMSCRIPTEN)
    # The WebAssembly build: core/ and Surveil's pipeline, no server or CLI.
    add_executable(backtrack-surveil-wasm
        wasm/surveil_wasm.cpp
        apps/surveil/model.cpp
        apps/surveil/notes.cpp
        apps/surveil/surveil.cpp
    )
    target_include_directories(backtrack-surveil-wasm PRIVATE apps/surveil)
    target_link_libraries(backtrack-surveil-wasm PRIVATE backtrack-core backtrack-json)
    set_target_properties(backtrack-surveil-wasm PROPERTIES OUTPUT_NAME surveil-core SUFFIX ".mjs")
    target_link_options(backtrack-surveil-wasm PRIVATE
        -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createSurveilCore
        -sENVIRONMENT=web,worker,node -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=33554432
        -sMAXIMUM_MEMORY=2147483648 -sSTACK_SIZE=1048576 -sFILESYSTEM=0
        -sEXPORTED_FUNCTIONS=_malloc,_free
        -sEXPORTED_RUNTIME_METHODS=UTF8ToString,stringToUTF8,lengthBytesUTF8,HEAPU8,HEAPF32)
    configure_file(wasm/surveil.mjs ${CMAKE_BINARY_DIR}/surveil.mjs COPYONLY)
    return()
endif()

# ---------------------------------------------------------------------------
# third_party: cpp-httplib (compiled once); nlohmann/json and dr_libs are
# header-only.
# ---------------------------------------------------------------------------
add_library(backtrack-httplib STATIC third_party/cpp-httplib/httplib.cpp)
target_include_directories(backtrack-httplib PUBLIC third_party/cpp-httplib)
find_package(Threads REQUIRED)
target_link_libraries(backtrack-httplib PUBLIC Threads::Threads)
if (WIN32)
    target_link_libraries(backtrack-httplib PUBLIC ws2_32 crypt32)
endif()


# ---------------------------------------------------------------------------
# server/: the shared HTTP layer, and ui/: the page it serves (HTML, CSS, JS
# and fonts), embedded at configure time (editing a file in ui/ re-runs
# configure).
# ---------------------------------------------------------------------------
add_library(backtrack-server STATIC server/src/server.cpp)
target_include_directories(backtrack-server PUBLIC server/include)
target_link_libraries(backtrack-server PUBLIC backtrack-core backtrack-json PRIVATE backtrack-httplib)
target_compile_options(backtrack-server PRIVATE ${BACKTRACK_WARNINGS})

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedPage.cmake)
backtrack_embed_page(${CMAKE_CURRENT_SOURCE_DIR}/ui ${CMAKE_BINARY_DIR}/generated/backtrack_page.h)
add_library(backtrack-ui INTERFACE)
target_include_directories(backtrack-ui INTERFACE ${CMAKE_BINARY_DIR}/generated)

# ---------------------------------------------------------------------------
# apps/
# ---------------------------------------------------------------------------
add_executable(backtrack-surveil
    apps/surveil/main.cpp
    apps/surveil/model.cpp
    apps/surveil/notes.cpp
    apps/surveil/surveil.cpp
)
target_include_directories(backtrack-surveil PRIVATE apps/common)
target_compile_definitions(backtrack-surveil PRIVATE ${BACKTRACK_CPU_NEEDS})
target_compile_options(backtrack-surveil PRIVATE ${BACKTRACK_WARNINGS})
target_link_libraries(backtrack-surveil PRIVATE backtrack-core backtrack-server backtrack-ui backtrack-json)
if (WIN32)
    target_link_libraries(backtrack-surveil PRIVATE shell32)  # ShellExecuteA: open the page on double-click
endif()

add_executable(backtrack-explode
    apps/explode/main.cpp
    apps/explode/explode.cpp
)
target_include_directories(backtrack-explode PRIVATE apps/common)
target_compile_definitions(backtrack-explode PRIVATE ${BACKTRACK_CPU_NEEDS})
target_compile_options(backtrack-explode PRIVATE ${BACKTRACK_WARNINGS})
target_link_libraries(backtrack-explode PRIVATE backtrack-core backtrack-server backtrack-ui backtrack-json)
if (WIN32)
    target_link_libraries(backtrack-explode PRIVATE shell32)
endif()

if (BACKTRACK_BUILD_TESTS)
    enable_testing()
    add_executable(backtrack-tests tests/core_tests.cpp apps/surveil/model.cpp apps/surveil/notes.cpp apps/surveil/surveil.cpp
                                   apps/explode/explode.cpp)
    target_include_directories(backtrack-tests PRIVATE apps/surveil apps/explode apps/common)
    target_compile_options(backtrack-tests PRIVATE ${BACKTRACK_WARNINGS})
    target_link_libraries(backtrack-tests PRIVATE backtrack-core backtrack-json)
    add_test(NAME backtrack-tests COMMAND backtrack-tests)
    # ui/ carries copies of the design kit (design/AGENT-SPEC.md, section 9); keep them identical.
    foreach(kit backtrack.css waveform.js)
        add_test(NAME ui-matches-design-${kit}
                 COMMAND ${CMAKE_COMMAND} -E compare_files ${CMAKE_CURRENT_SOURCE_DIR}/design/${kit} ${CMAKE_CURRENT_SOURCE_DIR}/ui/${kit})
    endforeach()
endif()

# Explode's pipeline tests (tests/explode_tests.cpp).
if (BACKTRACK_BUILD_TESTS)
    add_executable(backtrack-explode-tests tests/explode_tests.cpp apps/explode/explode.cpp)
    target_include_directories(backtrack-explode-tests PRIVATE apps/explode)
    target_link_libraries(backtrack-explode-tests PRIVATE backtrack-core Threads::Threads)
    add_test(NAME backtrack-explode-tests COMMAND backtrack-explode-tests)
endif()

# libFuzzer harnesses (fuzz/README.md): -DBACKTRACK_FUZZ=ON with Clang.
if (BACKTRACK_FUZZ)
    set(BACKTRACK_SURVEIL_LIB apps/surveil/model.cpp apps/surveil/notes.cpp apps/surveil/surveil.cpp)
    add_executable(fuzz-decode-audio fuzz/fuzz_decode_audio.cpp apps/explode/explode.cpp)
    add_executable(fuzz-base64 fuzz/fuzz_base64.cpp)
    add_executable(fuzz-gguf-model fuzz/fuzz_gguf_model.cpp ${BACKTRACK_SURVEIL_LIB})
    add_executable(fuzz-context fuzz/fuzz_context.cpp ${BACKTRACK_SURVEIL_LIB})
    foreach(target fuzz-decode-audio fuzz-base64 fuzz-gguf-model fuzz-context)
        target_include_directories(${target} PRIVATE apps/surveil apps/explode apps/common)
        target_compile_options(${target} PRIVATE ${BACKTRACK_WARNINGS})
        target_link_libraries(${target} PRIVATE backtrack-core backtrack-json Threads::Threads)
        target_link_options(${target} PRIVATE -fsanitize=fuzzer)
    endforeach()
endif()
