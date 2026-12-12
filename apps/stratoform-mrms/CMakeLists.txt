# stratoform-mrms - MRMS ingest daemon.
add_executable(stratoform-mrms main.cpp)
target_link_libraries(stratoform-mrms PRIVATE sci_core sci_mrms)
install(TARGETS stratoform-mrms RUNTIME DESTINATION bin)
