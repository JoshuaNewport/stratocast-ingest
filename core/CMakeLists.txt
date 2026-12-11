# libsci_core - components shared by the Level II, Level III and MRMS code.
find_package(ZLIB REQUIRED)

add_library(sci_core STATIC
    src/ThreadPool.cpp
    src/BufferPool.cpp
    src/ZlibUtils.cpp
    src/AtomicFile.cpp
    src/WebServer.cpp
    src/DataRoot.cpp
    src/Env.cpp
)
add_library(sci::core ALIAS sci_core)

target_include_directories(sci_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(sci_core
    PUBLIC  Threads::Threads
    PRIVATE ZLIB::ZLIB sci_httplib
)
