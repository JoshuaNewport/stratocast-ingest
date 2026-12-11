# stratocast-mrms - MRMS ingest daemon.
add_executable(stratocast-mrms main.cpp)
target_link_libraries(stratocast-mrms PRIVATE sci_core sci_mrms)
install(TARGETS stratocast-mrms RUNTIME DESTINATION bin)
