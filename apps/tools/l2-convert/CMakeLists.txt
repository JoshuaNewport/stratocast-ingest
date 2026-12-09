# l2-convert - convert one Level II volume to .RDA frames (formerly
# process_to_volumetric).
add_executable(l2-convert main.cpp)
target_link_libraries(l2-convert PRIVATE sci_core sci_l2)
install(TARGETS l2-convert RUNTIME DESTINATION bin)
