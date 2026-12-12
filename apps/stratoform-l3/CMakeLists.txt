# stratoform-l3 - Level III ingest daemon.
add_executable(stratoform-l3 main.cpp)
target_link_libraries(stratoform-l3 PRIVATE sci_core sci_l3)
install(TARGETS stratoform-l3 RUNTIME DESTINATION bin)
