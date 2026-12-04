if(TARGET compile_dxil AND EXISTS "${INTAKE_PYTHON}" AND EXISTS "${DXC_BIN_DIR}/dxc.exe" AND
   EXISTS "${DXC_BIN_DIR}/dxcompiler.dll" AND EXISTS "${DXC_BIN_DIR}/dxil.dll")
    add_test(NAME native_read_write_texture_controls COMMAND "${INTAKE_PYTHON}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_read_write_texture_check.py"
        "$<TARGET_FILE:compile_dxil>" "${DXC_BIN_DIR}")
    set_tests_properties(native_read_write_texture_controls PROPERTIES TIMEOUT 120)
    if(TARGET startup_stream_consumer)
        foreach(adapter IN ITEMS warp hardware)
            add_test(NAME native_read_write_texture_${adapter} COMMAND "${INTAKE_PYTHON}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/native_read_write_texture_check.py"
                "$<TARGET_FILE:compile_dxil>" "${DXC_BIN_DIR}" "$<TARGET_FILE:startup_stream_consumer>" ${adapter})
            set_tests_properties(native_read_write_texture_${adapter} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
        endforeach()
    endif()
endif()
