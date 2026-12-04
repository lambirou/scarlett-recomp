if(TARGET compile_dxil AND EXISTS "${INTAKE_PYTHON}" AND
   EXISTS "${DXC_BIN_DIR}/dxcompiler.dll" AND EXISTS "${DXC_BIN_DIR}/dxil.dll")
    add_test(NAME native_virtual_wave_latch COMMAND "${INTAKE_PYTHON}" -B
        "${CMAKE_SOURCE_DIR}/tests/native_virtual_wave_latch_check.py"
        "$<TARGET_FILE:compile_dxil>" "${DXC_BIN_DIR}")
    set_tests_properties(native_virtual_wave_latch PROPERTIES TIMEOUT 120)
    if(TARGET native_store_replay)
        foreach(backend IN ITEMS warp hardware)
            add_test(NAME native_virtual_wave_lds_gate_${backend} COMMAND "${INTAKE_PYTHON}" -B
                "${CMAKE_SOURCE_DIR}/tests/native_virtual_wave_lds_gate_check.py"
                "$<TARGET_FILE:native_store_replay>" "${DXC_BIN_DIR}" ${backend})
            set_tests_properties(native_virtual_wave_lds_gate_${backend} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        endforeach()
    endif()
endif()
