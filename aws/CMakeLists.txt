# libsci_aws - the AWS code shared by the Level II, Level III and MRMS
# processors: SDK lifetime, anonymous S3 clients for the public NOAA buckets,
# paged listings and object/byte-range downloads.
find_package(AWSSDK REQUIRED COMPONENTS s3 core)

add_library(sci_aws STATIC
    src/Sdk.cpp
    src/S3.cpp
)
add_library(sci::aws ALIAS sci_aws)

target_include_directories(sci_aws PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${AWSSDK_INCLUDE_DIRS}
)
target_link_libraries(sci_aws
    PUBLIC
        aws-cpp-sdk-s3
        aws-cpp-sdk-core
        Threads::Threads
)
