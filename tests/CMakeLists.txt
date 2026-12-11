# Test executables. Tests rely on assert(), so NDEBUG is always undefined
# for them, even in Release builds.
set(SCI_TEST_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/data)

function(sci_add_test name source)
    cmake_parse_arguments(ARG "" "WORKING_DIRECTORY" "LIBS;ARGS" ${ARGN})
    add_executable(${name} ${source})
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(${name} PRIVATE ${ARG_LIBS})
    target_compile_options(${name} PRIVATE -UNDEBUG)
    if(ARG_WORKING_DIRECTORY)
        add_test(NAME ${name} COMMAND ${name} ${ARG_ARGS} WORKING_DIRECTORY ${ARG_WORKING_DIRECTORY})
    else()
        add_test(NAME ${name} COMMAND ${name} ${ARG_ARGS})
    endif()
endfunction()

# ---------------------------------------------------------------- core ----
sci_add_test(core_threadpool  core/test_threadpool.cpp  LIBS sci_core)
sci_add_test(core_atomic_file core/test_atomic_file.cpp LIBS sci_core)
sci_add_test(core_data_root   core/test_data_root.cpp   LIBS sci_core)
sci_add_test(core_env         core/test_env.cpp         LIBS sci_core)

# ----------------------------------------------------------------- aws ----
if(TARGET sci_aws)
    sci_add_test(aws_s3_helpers aws/test_s3_helpers.cpp LIBS sci_aws)
endif()

# ------------------------------------------------------------ Level II ----
if(SCI_BUILD_L2)
    set(L2_DATA ${SCI_TEST_DATA_DIR}/l2)
    set(L2_LIBS sci_core sci_l2)
    find_package(ZLIB REQUIRED)

    # Unit tests
    sci_add_test(l2_unit_parser_metadata l2/unit/test_parser_metadata.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_unit_multi_product   l2/unit/test_multi_product.cpp   LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_unit_all_moments     l2/unit/test_all_moments.cpp     LIBS ${L2_LIBS} ARGS ${L2_DATA}/KABR20250621_041210_V06)
    sci_add_test(l2_unit_aws_initializer l2/unit/test_aws_initializer.cpp LIBS ${L2_LIBS})
    sci_add_test(l2_unit_decompression   l2/unit/test_decompression.cpp   LIBS ${L2_LIBS})
    sci_add_test(l2_unit_quantization    l2/unit/test_quantization.cpp    LIBS ${L2_LIBS})
    sci_add_test(l2_unit_dealias         l2/unit/test_dealias.cpp         LIBS ${L2_LIBS} ZLIB::ZLIB)
    sci_add_test(l2_unit_gate_indexing   l2/unit/test_gate_indexing.cpp   LIBS ${L2_LIBS})
    sci_add_test(l2_unit_frame_storage   l2/unit/test_frame_storage.cpp   LIBS ${L2_LIBS})
    sci_add_test(l2_unit_config_manager  l2/unit/test_config_manager.cpp  LIBS ${L2_LIBS})

    # Integration tests. test_real_data opens "../<volume>" relative to its
    # working directory, so give it a run directory whose parent links the
    # tracked volumes.
    set(L2_REAL_DATA_ROOT ${CMAKE_CURRENT_BINARY_DIR}/l2_real_data)
    file(MAKE_DIRECTORY ${L2_REAL_DATA_ROOT}/run)
    foreach(volume KTLX20260209_162244_V06 KCRP20260213_171946_V06)
        file(CREATE_LINK ${L2_DATA}/${volume} ${L2_REAL_DATA_ROOT}/${volume} SYMBOLIC)
    endforeach()
    sci_add_test(l2_integration_real_data l2/integration/test_real_data.cpp LIBS ${L2_LIBS}
                 WORKING_DIRECTORY ${L2_REAL_DATA_ROOT}/run)
    sci_add_test(l2_integration_volumetric_generation l2/integration/test_volumetric_generation.cpp LIBS ${L2_LIBS})
    sci_add_test(l2_integration_check_sequence l2/integration/check_sequence.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_integration_benchmark_memory_concurrency l2/integration/benchmark_memory_concurrency.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_integration_deadlock_simulation l2/integration/deadlock_simulation.cpp LIBS ${L2_LIBS})
    sci_add_test(l2_integration_repro_munmap l2/integration/repro_munmap.cpp LIBS ${L2_LIBS})

    # Fuzz tests
    sci_add_test(l2_fuzz_corrupt_data l2/fuzz/test_fuzz_corrupt_data.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
endif()
