cmake_minimum_required(VERSION 3.16)
project(StratoFormIngest VERSION 0.1.0 LANGUAGES CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(SciBuildFlags)

# ----------------------------------------------------------------------------
# Feature switches
# ----------------------------------------------------------------------------
option(SCI_BUILD_L2   "Build the NEXRAD Level II library, daemon and tools"  ON)
option(SCI_BUILD_L3   "Build the NEXRAD Level III library, daemon and tools" ON)
option(SCI_BUILD_MRMS "Build the MRMS processor (needs ecCodes and Level III)" ON)
option(ENABLE_TESTING "Build and register the test executables" OFF)

if(SCI_BUILD_MRMS AND NOT SCI_BUILD_L3)
    message(STATUS "SCI_BUILD_MRMS needs SCI_BUILD_L3 (RDA writer); MRMS disabled")
    set(SCI_BUILD_MRMS OFF)
endif()

# Every executable lands in <build>/bin (tests go to <build>/tests instead).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# AWS SDK search hints, after any CMAKE_PREFIX_PATH given by the user:
# $AWS_SDK_ROOT if set, then ~/.local/aws-sdk-cpp if it exists. The
# default system prefixes (/usr/local, /usr) are still searched.
if(DEFINED ENV{AWS_SDK_ROOT})
    list(APPEND CMAKE_PREFIX_PATH "$ENV{AWS_SDK_ROOT}")
endif()
if(DEFINED ENV{HOME} AND EXISTS "$ENV{HOME}/.local/aws-sdk-cpp")
    list(APPEND CMAKE_PREFIX_PATH "$ENV{HOME}/.local/aws-sdk-cpp")
endif()

find_package(Threads REQUIRED)

# SQLite3::SQLite3 replaced the deprecated SQLite::SQLite3 target in CMake 4.1.
if(SCI_BUILD_L2 OR SCI_BUILD_L3)
    find_package(SQLite3 REQUIRED)
    if(TARGET SQLite3::SQLite3)
        set(SCI_SQLITE3_TARGET SQLite3::SQLite3)
    else()
        set(SCI_SQLITE3_TARGET SQLite::SQLite3)
    endif()
endif()

if(ENABLE_TESTING)
    enable_testing()
endif()

add_subdirectory(third_party)
add_subdirectory(core)
if(SCI_BUILD_L2 OR SCI_BUILD_L3)
    add_subdirectory(aws)
endif()

if(SCI_BUILD_L2)
    add_subdirectory(level2)
endif()

if(SCI_BUILD_L3)
    add_subdirectory(level3)
endif()

if(SCI_BUILD_MRMS)
    add_subdirectory(mrms)
endif()

add_subdirectory(apps)

if(ENABLE_TESTING)
    add_subdirectory(tests)
endif()
