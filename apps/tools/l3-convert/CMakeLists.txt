# l3-convert - convert Level III product files to .RDA (formerly
# process_level3).
add_executable(l3-convert main.cpp)
target_link_libraries(l3-convert PRIVATE sci_core sci_l3)
install(TARGETS l3-convert RUNTIME DESTINATION bin)
