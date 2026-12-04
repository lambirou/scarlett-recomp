add_executable(startup_texture_staging_budget tests/startup_texture_staging_budget.cpp)
target_compile_features(startup_texture_staging_budget PRIVATE cxx_std_17)
target_include_directories(startup_texture_staging_budget PRIVATE src)
add_test(NAME startup_texture_staging_budget COMMAND startup_texture_staging_budget)

add_executable(linear_staging_policy_check tests/linear_staging_policy_check.cpp)
target_compile_features(linear_staging_policy_check PRIVATE cxx_std_17)
target_include_directories(linear_staging_policy_check PRIVATE src)
add_test(NAME linear_staging_policy_check COMMAND linear_staging_policy_check)

target_include_directories(startup_slot148_acceptance PRIVATE src)
foreach(backend IN ITEMS warp hardware)
    add_test(NAME startup_upload_pressure_${backend} COMMAND startup_slot148_acceptance ${backend} pressure)
    set_tests_properties(startup_upload_pressure_${backend} PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
        ENVIRONMENT "X2W_D3D12_PERMISSIVE=1;X2W_D3D12_LIST_NOOP=1;X2W_D3D12_RENDER=1;X2W_D3D12_DEBUG=1;X2W_D3D12_BUDGET=1")
    if(INTAKE_PYTHON AND DXC_EXECUTABLE)
        add_test(NAME startup_mesh86_texture_pressure_${backend} COMMAND "${INTAKE_PYTHON}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/startup_indirect_mesh_cache_check.py"
            "${DXC_EXECUTABLE}" "$<TARGET_FILE:startup_indirect_draw_indexed>" ${backend} --texture-map)
        set_tests_properties(startup_mesh86_texture_pressure_${backend} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77
            ENVIRONMENT "X2W_TEST_MESH86_TEXTURE_COMMIT_PRESSURE=1")
    endif()
endforeach()
