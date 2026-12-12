# SciBuildFlags.cmake - compiler and optimisation settings shared by every
# StratoForm ingest target.
#
#   SCI_MARCH       Value passed to -march= ("native" by default). Set it to a
#                   portable level such as "x86-64-v3" for AWS images, or to an
#                   empty string / OFF to omit -march entirely.
#   SCI_ENABLE_LTO  Enable interprocedural optimisation when the toolchain
#                   supports it (ON by default).
include_guard(GLOBAL)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to Release unless the user explicitly chose a build type.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG" CACHE STRING
    "Flags used by the C++ compiler during Release builds" FORCE)

set(SCI_MARCH "native" CACHE STRING
    "Target CPU for -march= (e.g. native, x86-64-v3); empty or OFF disables it")
option(SCI_ENABLE_LTO "Enable link-time optimisation when supported" ON)

if(SCI_MARCH AND NOT SCI_MARCH STREQUAL "OFF")
    include(CheckCXXCompilerFlag)
    string(MAKE_C_IDENTIFIER "SCI_HAS_MARCH_${SCI_MARCH}" _sci_march_var)
    check_cxx_compiler_flag("-march=${SCI_MARCH}" ${_sci_march_var})
    if(${_sci_march_var})
        add_compile_options("-march=${SCI_MARCH}")
        message(STATUS "StratoForm: -march=${SCI_MARCH}")
    else()
        message(WARNING "StratoForm: compiler rejected -march=${SCI_MARCH}; building without it")
    endif()
endif()

if(SCI_ENABLE_LTO AND CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo)$")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _sci_ipo_ok OUTPUT _sci_ipo_msg LANGUAGES CXX)
    if(_sci_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
        message(STATUS "StratoForm: link-time optimisation enabled")
    else()
        message(STATUS "StratoForm: link-time optimisation unavailable: ${_sci_ipo_msg}")
    endif()
endif()

# Sanitizer builds (used by the asan preset).
option(SCI_ENABLE_ASAN "Build with AddressSanitizer and UBSan" OFF)
if(SCI_ENABLE_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()
