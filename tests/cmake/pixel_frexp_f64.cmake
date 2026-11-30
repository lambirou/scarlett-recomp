# Pixel AOT: the VOP3 binary64 frexp forms (v_frexp_exp_i32_f64 and v_frexp_mant_f64).
# The controls mode checks the bit model, the exact lowering pins and every refusal without DXC or a GPU.
if(EXISTS "${INTAKE_PYTHON}")
    add_test(NAME pixel_aot_frexp_f64_controls COMMAND "${INTAKE_PYTHON}" -B
        "${CMAKE_SOURCE_DIR}/tests/pixel_aot_check.py" controls-frexp-f64)
    set_tests_properties(pixel_aot_frexp_f64_controls PROPERTIES TIMEOUT 60)
endif()
if(TARGET offscreen_check AND EXISTS "${DXC_EXECUTABLE}")
    foreach(adapter IN ITEMS warp hardware)
        add_test(NAME pixel_aot_frexp_f64_${adapter} COMMAND "${INTAKE_PYTHON}" -B
            "${CMAKE_SOURCE_DIR}/tests/pixel_aot_check.py" draw-frexp-f64 "${DXC_EXECUTABLE}"
            "$<TARGET_FILE:offscreen_check>" ${adapter})
        set_tests_properties(pixel_aot_frexp_f64_${adapter} PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77
            ENVIRONMENT "FORM_COVERAGE_RECORD=${CMAKE_BINARY_DIR}/form_coverage/pixel_aot_frexp_f64_${adapter}.txt")
    endforeach()
endif()
