# A source-built PS-less slot 86 mesh reads a raw AMD V# from its guest SRV
# table. The positive record names a real placed buffer, the zero-record
# control must read zeros, and an unmapped base must keep its named refusal.
if(EXISTS "${INTAKE_PYTHON}" AND TARGET startup_indirect_draw_indexed AND EXISTS "${DXC_EXECUTABLE}")
    foreach(backend IN ITEMS warp hardware)
        add_test(NAME startup_mesh86_input_stream_${backend} COMMAND "${INTAKE_PYTHON}" -B
            "${CMAKE_SOURCE_DIR}/tests/startup_mesh86_input_stream_check.py"
            "${DXC_EXECUTABLE}" "$<TARGET_FILE:startup_indirect_draw_indexed>" ${backend})
        set_tests_properties(startup_mesh86_input_stream_${backend} PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77)
    endforeach()
endif()
