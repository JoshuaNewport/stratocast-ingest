# libsci_l2 - NEXRAD Level II parsing, volumetric generation, storage,
# AWS fetching and admin API.
find_package(CURL REQUIRED)
find_package(BZip2 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(AWSSDK REQUIRED COMPONENTS s3 core)

add_library(sci_l2 STATIC
    src/RadarParser.cpp
    src/RadarFrame.cpp
    src/VolumetricGenerator.cpp
    src/DecompressionUtils.cpp
    src/FrameStorageManager.cpp
    src/DatabaseUtils.cpp
    src/ZlibUtils.cpp
    src/ThreadPool.cpp
    src/AWSInitializer.cpp
    src/BackgroundFrameFetcher.cpp
    src/TerminalUI.cpp
    src/admin/AdminAPI.cpp
    src/admin/AdminServer.cpp
    src/admin/WebServer.cpp
)
add_library(sci::l2 ALIAS sci_l2)

target_include_directories(sci_l2 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${AWSSDK_INCLUDE_DIRS}
)
target_link_libraries(sci_l2
    PUBLIC
        sci_core
        aws-cpp-sdk-s3
        aws-cpp-sdk-core
        CURL::libcurl
        BZip2::BZip2
        Threads::Threads
    PRIVATE
        ZLIB::ZLIB
        ${SCI_SQLITE3_TARGET}
        sci_httplib
)
