# libsci_l2 - NEXRAD Level II parsing, volumetric generation, storage,
# AWS fetching and admin API.
find_package(CURL REQUIRED)
find_package(BZip2 REQUIRED)
find_package(ZLIB REQUIRED)

add_library(sci_l2 STATIC
    src/RadarParser.cpp
    src/RadarFrame.cpp
    src/Dealias.cpp
    src/FrameWriter.cpp
    src/VolumetricGenerator.cpp
    src/DecompressionUtils.cpp
    src/FrameStorageManager.cpp
    src/DatabaseUtils.cpp
    src/AWSInitializer.cpp
    src/BackgroundFrameFetcher.cpp
    src/TerminalUI.cpp
    src/admin/AdminAPI.cpp
    src/admin/AdminServer.cpp
)
add_library(sci::l2 ALIAS sci_l2)

target_include_directories(sci_l2 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(sci_l2
    PUBLIC
        sci_core
        sci_aws
        CURL::libcurl
        BZip2::BZip2
        Threads::Threads
    PRIVATE
        ZLIB::ZLIB
        ${SCI_SQLITE3_TARGET}
)
