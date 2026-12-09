# Daemons and command-line tools. Each binary links only sci_core and the
# library of its own data family.
if(SCI_BUILD_L2)
    add_subdirectory(stratocast-l2)
    add_subdirectory(tools/l2-convert)
endif()

if(SCI_BUILD_L3)
    add_subdirectory(stratocast-l3)
    add_subdirectory(tools/l3-convert)
endif()

if(TARGET sci_mrms)
    add_subdirectory(stratocast-mrms)
endif()
