# stratocast-l2 - Level II ingest daemon (formerly nexrad_pipeline).
add_executable(stratocast-l2 main.cpp)
target_link_libraries(stratocast-l2 PRIVATE sci_core sci_l2)
install(TARGETS stratocast-l2 RUNTIME DESTINATION bin)
