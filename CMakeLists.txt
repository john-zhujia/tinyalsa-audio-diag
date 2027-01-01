cmake_minimum_required(VERSION 3.10)

execute_process(COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.sh -s print
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE TINYALSA_VERSION)

project("TinyALSA" VERSION ${TINYALSA_VERSION} LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Options
option(BUILD_SHARED_LIBS "Build shared libraries" ON)
option(TINYALSA_USES_PLUGINS "Whether or not to build with plugin support" ON)
option(TINYALSA_BUILD_EXAMPLES "Build examples" ON)
option(TINYALSA_BUILD_UTILS "Build utility tools" ON)
option(TINYALSA_BUILD_AUDIO_DIAG "Build audio-diag diagnostic tool" ON)
option(TINYALSA_BUILD_CPP_STREAM_SVC "Build v3 C++17 streaming/IPC/profiling service" ON)
option(AUDIO_DIAG_ENABLE_KWS "Enable ONNX Runtime C API KWS inference in audio-diag" ON)
option(ENABLE_SANITIZERS "Build audio-diag with ASan + UBSan" OFF)
option(ENABLE_TSAN "Build audio-diag with ThreadSanitizer" OFF)

# Library
add_library("tinyalsa"
    "src/pcm.c"
    "src/pcm_hw.c"
    "src/pcm_plugin.c"
    "src/snd_card_plugin.c"
    "src/mixer.c"
    "src/mixer_hw.c"
    "src/mixer_plugin.c")

set_property(TARGET "tinyalsa" PROPERTY PUBLIC_HEADER
    "include/tinyalsa/attributes.h"
    "include/tinyalsa/version.h"
    "include/tinyalsa/asoundlib.h"
    "include/tinyalsa/pcm.h"
    "include/tinyalsa/plugin.h"
    "include/tinyalsa/mixer.h")

set_target_properties("tinyalsa" PROPERTIES
    VERSION ${TinyALSA_VERSION}
    SOVERSION ${TinyALSA_VERSION_MAJOR})

target_include_directories("tinyalsa" PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_definitions("tinyalsa" PRIVATE
    $<$<BOOL:${TINYALSA_USES_PLUGINS}>:TINYALSA_USES_PLUGINS>
    PUBLIC _POSIX_C_SOURCE=200809L)
target_link_libraries("tinyalsa" PUBLIC ${CMAKE_DL_LIBS})

# Examples
if(TINYALSA_BUILD_EXAMPLES)
    set(TINYALSA_EXAMPLES pcm-readi pcm-writei)
else()
    set(TINYALSA_EXAMPLES)
endif()

foreach(EXAMPLE IN LISTS TINYALSA_EXAMPLES)
    add_executable("${EXAMPLE}" "examples/${EXAMPLE}.c")
    target_link_libraries("${EXAMPLE}" PRIVATE "tinyalsa")
endforeach()

# Utilities
if(TINYALSA_BUILD_UTILS)
    set(TINYALSA_UTILS tinyplay tinycap tinypcminfo tinymix tinywavinfo tinyhostless)
else()
    set(TINYALSA_UTILS)
endif()

foreach(UTIL IN LISTS TINYALSA_UTILS)
    add_executable("${UTIL}" "utils/${UTIL}.c")
    target_link_libraries("${UTIL}" PRIVATE "tinyalsa")
endforeach()

if(TINYALSA_BUILD_UTILS)
    target_link_libraries("tinywavinfo" PRIVATE m)
endif()

# Custom Project 2: audio-diag (v1 pure C99 + v2 KWS + v3 C++17 streaming/IPC/profiling)
if(TINYALSA_BUILD_AUDIO_DIAG)
    find_package(Threads REQUIRED)
    set(AUDIO_DIAG_CORE_SRCS
        "audio_diag/wav_writer.c"
        "audio_diag/audio_queue.c"
        "audio_diag/audio_source.c"
        "audio_diag/audio_diag.c"
        "audio_diag/kws_mel.c")

    # Auto-detect ONNX Runtime C SDK matching target architecture (skip x86_64 ORT when cross-compiling)
    set(ORT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime")
    set(HAS_LOCAL_ORT OFF)
    if(AUDIO_DIAG_ENABLE_KWS AND NOT ENABLE_TSAN AND NOT CMAKE_CROSSCOMPILING
       AND EXISTS "${ORT_ROOT}/include/onnxruntime_c_api.h")
        set(HAS_LOCAL_ORT ON)
        list(APPEND AUDIO_DIAG_CORE_SRCS "audio_diag/audio_kws.c")
    endif()

    add_library("audio_diag_core" STATIC ${AUDIO_DIAG_CORE_SRCS})
    target_include_directories("audio_diag_core" PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/audio_diag")
    target_link_libraries("audio_diag_core" PUBLIC "tinyalsa" Threads::Threads m)

    if(HAS_LOCAL_ORT)
        target_compile_definitions("audio_diag_core" PUBLIC AUDIO_DIAG_ENABLE_KWS=1)
        target_include_directories("audio_diag_core" SYSTEM PUBLIC "${ORT_ROOT}/include")
        target_link_directories("audio_diag_core" PUBLIC "${ORT_ROOT}/lib")
        target_link_libraries("audio_diag_core" PUBLIC onnxruntime)
    endif()

    add_executable("audio-diag" "audio_diag/audio_diag_main.c")
    target_link_libraries("audio-diag" PRIVATE "audio_diag_core" "tinyalsa" Threads::Threads m)
    if(HAS_LOCAL_ORT)
        set_target_properties("audio-diag" PROPERTIES
            BUILD_RPATH "${ORT_ROOT}/lib"
            INSTALL_RPATH "$ORIGIN/../lib:$ORIGIN:${ORT_ROOT}/lib")
    else()
        set_target_properties("audio-diag" PROPERTIES
            INSTALL_RPATH "$ORIGIN/../lib:$ORIGIN")
    endif()

    set(AUDIO_DIAG_ALL_TARGETS audio_diag_core audio-diag)

    # Pure-C audio_diag unit tests (also built under ARM64 cross-compile for QEMU execution)
    foreach(CTEST IN ITEMS test_wav_writer test_audio_queue test_audio_diag)
        add_executable("${CTEST}" "audio_diag/tests/${CTEST}.c")
        target_link_libraries("${CTEST}" PRIVATE "audio_diag_core" "tinyalsa" Threads::Threads m)
        if(HAS_LOCAL_ORT)
            set_target_properties("${CTEST}" PROPERTIES
                BUILD_RPATH "${ORT_ROOT}/lib"
                INSTALL_RPATH "$ORIGIN/../lib:${ORT_ROOT}/lib")
        endif()
        list(APPEND AUDIO_DIAG_ALL_TARGETS "${CTEST}")
    endforeach()

    # v3 C++17 real-time streaming + IPC event bus + microsecond profiling layer
    if(TINYALSA_BUILD_CPP_STREAM_SVC)
        add_library("audio_stream_core" STATIC "audio_diag/cpp/pipeline_sinks.cpp")
        target_compile_features("audio_stream_core" PUBLIC cxx_std_17)
        set_target_properties("audio_stream_core" PROPERTIES CXX_EXTENSIONS OFF)
        target_include_directories("audio_stream_core" PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/audio_diag/cpp")
        target_link_libraries("audio_stream_core" PUBLIC "audio_diag_core" Threads::Threads)

        add_executable("audio-stream-svc" "audio_diag/cpp/audio_stream_svc_main.cpp")
        target_link_libraries("audio-stream-svc" PRIVATE "audio_stream_core")

        add_executable("audio-stream-recv" "audio_diag/cpp/audio_stream_recv_main.cpp")
        target_link_libraries("audio-stream-recv" PRIVATE "audio_stream_core")

        add_executable("test_audio_stream_cpp" "audio_diag/tests/test_audio_stream_cpp.cpp")
        target_link_libraries("test_audio_stream_cpp" PRIVATE "audio_stream_core")

        foreach(CPP_BIN IN ITEMS audio-stream-svc audio-stream-recv test_audio_stream_cpp)
            if(HAS_LOCAL_ORT)
                set_target_properties("${CPP_BIN}" PROPERTIES
                    BUILD_RPATH "${ORT_ROOT}/lib"
                    INSTALL_RPATH "$ORIGIN/../lib:$ORIGIN:${ORT_ROOT}/lib")
            else()
                set_target_properties("${CPP_BIN}" PROPERTIES
                    INSTALL_RPATH "$ORIGIN/../lib:$ORIGIN")
            endif()
        endforeach()

        list(APPEND AUDIO_DIAG_ALL_TARGETS
            audio_stream_core audio-stream-svc audio-stream-recv test_audio_stream_cpp)
    endif()

    foreach(TGT IN LISTS AUDIO_DIAG_ALL_TARGETS)
        target_compile_options("${TGT}" PRIVATE -Wall -Wextra -Wpedantic -Werror)
        if(ENABLE_SANITIZERS)
            target_compile_options("${TGT}" PRIVATE -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined)
            target_link_options("${TGT}" PRIVATE -fsanitize=address,undefined)
        elseif(ENABLE_TSAN)
            target_compile_options("${TGT}" PRIVATE -g -O1 -fno-omit-frame-pointer -fsanitize=thread)
            target_link_options("${TGT}" PRIVATE -fsanitize=thread)
        else()
            target_compile_options("${TGT}" PRIVATE -O2)
        endif()
    endforeach()
endif()

# Add C warning flags
include(CheckCCompilerFlag)
foreach(FLAG IN ITEMS -Wall -Wextra -Wpedantic -Werror -Wfatal-errors)
    string(TOUPPER "HAVE${FLAG}" HAVE_VAR)
    string(REPLACE "-" "_" HAVE_VAR "${HAVE_VAR}")
    check_c_compiler_flag("${FLAG}" "${HAVE_VAR}")
    if("${${HAVE_VAR}}")
        target_compile_options("tinyalsa" PRIVATE "${FLAG}")
        foreach(UTIL IN LISTS TINYALSA_UTILS)
            target_compile_options("${UTIL}" PRIVATE "${FLAG}")
        endforeach()
    endif()
endforeach()

# Install
include(GNUInstallDirs)
install(TARGETS "tinyalsa" ${TINYALSA_UTILS}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/tinyalsa)

if(TINYALSA_BUILD_AUDIO_DIAG)
    install(TARGETS "audio-diag" RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(TINYALSA_BUILD_CPP_STREAM_SVC)
        install(TARGETS "audio-stream-svc" "audio-stream-recv"
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
endif()
