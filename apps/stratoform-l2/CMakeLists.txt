# stratoform-l2 - Level II ingest daemon.
add_executable(stratoform-l2 main.cpp)
target_link_libraries(stratoform-l2 PRIVATE sci_core sci_l2)
install(TARGETS stratoform-l2 RUNTIME DESTINATION bin)
