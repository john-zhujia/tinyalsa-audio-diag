# CMake toolchain file for ARM64 (aarch64) Linux cross-compilation.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(_FOUND_C "")
set(_FOUND_CXX "")

if(DEFINED ENV{AARCH64_CC} AND DEFINED ENV{AARCH64_CXX})
    set(_FOUND_C "$ENV{AARCH64_CC}")
    set(_FOUND_CXX "$ENV{AARCH64_CXX}")
else()
    file(GLOB _USER_C_CANDIDATES
        "$ENV{HOME}/.local/toolchains/*/bin/aarch64-*-linux-gnu-gcc"
        "$ENV{HOME}/.local/toolchains/*/*/bin/aarch64-*-linux-gnu-gcc"
    )
    if(_USER_C_CANDIDATES)
        list(SORT _USER_C_CANDIDATES)
        list(GET _USER_C_CANDIDATES 0 _FOUND_C)
        string(REGEX REPLACE "-gcc$" "-g++" _FOUND_CXX "${_FOUND_C}")
    endif()
endif()

if(_FOUND_C AND EXISTS "${_FOUND_C}" AND EXISTS "${_FOUND_CXX}")
    set(CMAKE_C_COMPILER   "${_FOUND_C}")
    set(CMAKE_CXX_COMPILER "${_FOUND_CXX}")
else()
    set(CMAKE_C_COMPILER   aarch64-linux-gnu-gcc)
    set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)
endif()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
