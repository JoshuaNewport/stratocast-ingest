# libsci_mrms - MRMS -> RDA pseudo-station processor. Built only when the
# ecCodes header and library are found, so machines without ecCodes can still
# build the Level II/III pipelines unchanged.
#
# ecCodes ships a pkg-config file on some Debian images with a broken
# includedir, so discover the header/library directly.
find_path(MRMS_ECCODES_INCLUDE_DIR eccodes.h)
find_library(MRMS_ECCODES_LIBRARY NAMES eccodes)

if(NOT (MRMS_ECCODES_INCLUDE_DIR AND MRMS_ECCODES_LIBRARY))
    message(STATUS "ecCodes header/library not found; MRMS processor disabled")
    return()
endif()

find_package(CURL REQUIRED)
find_package(ZLIB REQUIRED)

add_library(sci_mrms STATIC src/MrmsProcessor.cpp)
add_library(sci::mrms ALIAS sci_mrms)

target_include_directories(sci_mrms
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${MRMS_ECCODES_INCLUDE_DIR}
)
target_link_libraries(sci_mrms
    PUBLIC
        sci_core
    PRIVATE
        sci_l3              # RDA reader/writer and Level III frame types
        sci_aws             # S3 access to the MRMS and HRRR buckets
        CURL::libcurl
        ${SCI_SQLITE3_TARGET}
        ZLIB::ZLIB
        ${MRMS_ECCODES_LIBRARY}
        Threads::Threads
)
