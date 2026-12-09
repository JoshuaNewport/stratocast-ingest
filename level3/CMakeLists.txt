# libsci_l3 - NEXRAD Level III product parsing, RDA reader/writer, frame
# storage, AWS fetching and admin API.
find_package(ZLIB REQUIRED)
find_package(BZip2 REQUIRED)
find_package(CURL REQUIRED)
find_package(AWSSDK REQUIRED COMPONENTS s3 sqs core)
find_package(nlohmann_json QUIET)

add_library(sci_l3 STATIC
    # Product parsing and RDA format
    src/LevelIII_Parser.cpp
    src/PacketHandlers.cpp
    src/ProductInfo.cpp
    src/RdaWriter.cpp
    src/RdaReader.cpp
    src/ModelRdaWriter.cpp
    src/leveliii/ProductDatabase.cpp
    # Storage and utilities
    src/util/ThreadPool.cpp
    src/util/ZlibUtils.cpp
    src/util/FrameStorageManager.cpp
    src/util/BufferPool.cpp
    # AWS fetching
    src/aws/AWSInitializer.cpp
    src/aws/BackgroundFrameFetcher.cpp
    # Admin API and terminal UI
    src/admin/AdminAPI.cpp
    src/admin/AdminServer.cpp
    src/admin/WebServer.cpp
    src/TerminalUI.cpp
)
add_library(sci::l3 ALIAS sci_l3)

target_include_directories(sci_l3 PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${AWSSDK_INCLUDE_DIRS}
)
target_link_libraries(sci_l3
    PUBLIC
        sci_core
        aws-cpp-sdk-s3
        aws-cpp-sdk-sqs
        aws-cpp-sdk-core
        Threads::Threads
    PRIVATE
        ZLIB::ZLIB
        BZip2::BZip2
        ${SCI_SQLITE3_TARGET}
        sci_httplib
)
if(TARGET nlohmann_json::nlohmann_json)
    target_link_libraries(sci_l3 PUBLIC nlohmann_json::nlohmann_json)
endif()
