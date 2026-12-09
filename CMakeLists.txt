cmake_minimum_required(VERSION 3.16)
project(StratoCastIngest VERSION 0.1.0 LANGUAGES CXX)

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

find_package(Threads REQUIRED)

if(ENABLE_TESTING)
    enable_testing()
endif()

add_subdirectory(third_party)
add_subdirectory(core)
