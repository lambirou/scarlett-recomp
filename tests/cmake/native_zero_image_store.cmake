if(TARGET compile_dxil AND EXISTS "${INTAKE_PYTHON}" AND EXISTS "${DXC_BIN_DIR}/dxc.exe" AND
   EXISTS "${DXC_BIN_DIR}/dxcompiler.dll" AND EXISTS "${DXC_BIN_DIR}/dxil.dll")
    add_test(NAME native_zero_image_store_controls COMMAND "${INTAKE_PYTHON}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_zero_image_store_check.py"
        "$<TARGET_FILE:compile_dxil>" "${DXC_BIN_DIR}")
    set_tests_properties(native_zero_image_store_controls PROPERTIES TIMEOUT 120)
    if(TARGET startup_stream_consumer)
        add_test(NAME native_zero_image_store_hardware COMMAND "${INTAKE_PYTHON}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_zero_image_store_check.py"
            "$<TARGET_FILE:compile_dxil>" "${DXC_BIN_DIR}" "$<TARGET_FILE:startup_stream_consumer>")
        set_tests_properties(native_zero_image_store_hardware PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endif()
endif()
