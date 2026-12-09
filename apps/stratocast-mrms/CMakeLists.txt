# stratocast-mrms - MRMS ingest daemon (formerly mrms_processor).
add_executable(stratocast-mrms main.cpp)
target_link_libraries(stratocast-mrms PRIVATE sci_core sci_mrms)
install(TARGETS stratocast-mrms RUNTIME DESTINATION bin)
