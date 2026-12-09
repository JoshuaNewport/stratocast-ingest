# Vendored single-header dependencies.
#
# cpp-httplib 0.33.1 (MIT) - https://github.com/yhirose/cpp-httplib
add_library(sci_httplib INTERFACE)
target_include_directories(sci_httplib SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sci_httplib INTERFACE Threads::Threads)
