# stratocast-l3 - Level III ingest daemon (formerly level3_pipeline).
add_executable(stratocast-l3 main.cpp)
target_link_libraries(stratocast-l3 PRIVATE sci_core sci_l3)
install(TARGETS stratocast-l3 RUNTIME DESTINATION bin)
