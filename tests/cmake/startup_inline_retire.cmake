# X2W_D3D12_INLINE_DESCRIPTORS=1 (docs/startup-runtime.md#d3d12-inline-descriptors): retired textures are freed
# at their release fences although descriptors (including the title's own 32-byte copies) still name them; those
# then bind null, and a freed wrapper's address is never reused. control: the switch unset, the live slot keeps the
# texture until it is overwritten.
add_executable(startup_inline_retire tests/startup_inline_retire.cpp)
target_include_directories(startup_inline_retire PRIVATE src)
target_compile_features(startup_inline_retire PRIVATE cxx_std_17)
target_link_libraries(startup_inline_retire PRIVATE d3d12_xs_shim d3d12 dxgi)
foreach(backend IN ITEMS warp hardware)
    foreach(mode IN ITEMS on control)
        set(inline_test startup_inline_retire_${mode}_${backend})
        add_test(NAME ${inline_test} COMMAND startup_inline_retire ${backend} ${mode})
        set(inline_env "X2W_D3D12_BUDGET=1;X2W_D3D12_RELEASE_RETIRED=1;X2W_D3D12_PERMISSIVE=1;X2W_D3D12_LIST_NOOP=1")
        list(APPEND inline_env "X2W_D3D12_RENDER=1" "X2W_D3D12_DEBUG=0")
        if(mode STREQUAL "on")
            list(APPEND inline_env "X2W_D3D12_INLINE_DESCRIPTORS=1")
        endif()
        set_tests_properties(${inline_test} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 ENVIRONMENT "${inline_env}")
    endforeach()
endforeach()
# startup_indirect_dispatch with the switch: byte +0x18 stays 0 and the indirect dispatch cases still pass.
foreach(backend IN ITEMS warp hardware)
    foreach(mode IN ITEMS dispatch constants count)
        set(inline_dispatch startup_indirect_${mode}_inline_${backend})
        if(mode STREQUAL "dispatch")
            add_test(NAME ${inline_dispatch} COMMAND startup_indirect_dispatch ${backend})
        else()
            add_test(NAME ${inline_dispatch} COMMAND startup_indirect_dispatch ${backend} ${mode})
        endif()
        set_tests_properties(${inline_dispatch} PROPERTIES TIMEOUT 30 ENVIRONMENT "X2W_D3D12_INLINE_DESCRIPTORS=1")
        if(backend STREQUAL "hardware")
            set_tests_properties(${inline_dispatch} PROPERTIES SKIP_RETURN_CODE 77)
        endif()
    endforeach()
endforeach()
# startup_resource_retire_title inline (case 11, #3429 review): a translated draw through a stale descriptor of a
# released texture records a retire hold, so the texture outlives its fences until the recording is dropped; once
# freed, the same descriptor binds null. debug1 runs it under the D3D12 debug layer (no stored messages allowed).
foreach(backend IN ITEMS warp hardware)
    set(inline_retire_env "X2W_D3D12_BUDGET=1;X2W_D3D12_PERMISSIVE=1;X2W_D3D12_LIST_NOOP=1;X2W_D3D12_RENDER=1;X2W_RESOURCE_INDEX_CHECK=1;X2W_D3D12_RELEASE_RETIRED=1;X2W_D3D12_INLINE_DESCRIPTORS=1")
    foreach(debug IN ITEMS 0 1)
        set(inline_draw startup_resource_retire_title_inline_${backend}_debug${debug})
        add_test(NAME ${inline_draw} COMMAND startup_resource_retire_title ${backend} inline)
        set_tests_properties(${inline_draw} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 ENVIRONMENT
            "${inline_retire_env};X2W_D3D12_DEBUG=${debug}")
    endforeach()
    set(inline_deferred startup_resource_retire_title_deferred_inline_${backend})
    add_test(NAME ${inline_deferred} COMMAND startup_resource_retire_title ${backend} inline)
    set_tests_properties(${inline_deferred} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 ENVIRONMENT
        "${inline_retire_env};X2W_D3D12_DEBUG=1;X2W_D3D12_DEFER_SLOT133_TEXTURES=1")
    set(sampled_policy startup_sampled_texture_policy_${backend})
    add_test(NAME ${sampled_policy} COMMAND startup_resource_retire_title ${backend} inline)
    set_tests_properties(${sampled_policy} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 ENVIRONMENT
        "${inline_retire_env};X2W_D3D12_DEBUG=1;X2W_D3D12_SAMPLED_TEXTURE_BUDGET=1")
    set(sampled_vtable startup_sampled_texture_policy_vtable_${backend})
    add_test(NAME ${sampled_vtable} COMMAND startup_resource_retire_title ${backend})
    set(sampled_vtable_env ${inline_retire_env})
    list(REMOVE_ITEM sampled_vtable_env "X2W_D3D12_INLINE_DESCRIPTORS=1")
    set_tests_properties(${sampled_vtable} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 ENVIRONMENT
        "${sampled_vtable_env};X2W_D3D12_INLINE_DESCRIPTORS=0;X2W_D3D12_DEBUG=1;X2W_D3D12_SAMPLED_TEXTURE_BUDGET=1")
endforeach()
