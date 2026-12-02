set(component_sources)
foreach(component IN ITEMS chboot_crypto chboot_compress chboot_drivers chboot_transport
        chboot_core chboot_port chboot_app)
    get_target_property(sources ${component} SOURCES)
    get_target_property(source_dir ${component} SOURCE_DIR)
    foreach(source IN LISTS sources)
        get_filename_component(source "${source}" ABSOLUTE BASE_DIR "${source_dir}")
        get_filename_component(source_name "${source}" NAME)
        if(NOT source_name STREQUAL "chboot_keys.c")
            list(APPEND component_sources "${source}")
        endif()
    endforeach()
endforeach()
get_target_property(test_headers chboot_headers INTERFACE_INCLUDE_DIRECTORIES)
list(REMOVE_ITEM test_headers "${CHBOOT_GENERATED_DIR}")

set(sign_key "${CMAKE_SOURCE_DIR}/keys/dev_sign_ecdsa.pem")
set(ecies_key "${CMAKE_SOURCE_DIR}/keys/dev_enc_ecies.pem")
set(psk_key "${CMAKE_SOURCE_DIR}/keys/dev_aes128.key")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${sign_key}" "${ecies_key}" "${psk_key}")

function(add_sim_case name source mode medium encryption encoder)
    set(case_dir "${CMAKE_CURRENT_BINARY_DIR}/${name}")
    set(config "${case_dir}/chboot_config.toml")
    set(generated "${case_dir}/generated")
    set(ble_enable false)
    if(name STREQUAL "test_dfu_and_modes")
        set(ble_enable true)
    endif()
    set(slot1_size 24K)
    set(scratch_size 0K)
    if(mode STREQUAL "swap")
        set(scratch_size 8K)
    elseif(mode STREQUAL "single")
        set(slot1_size 0K)
    endif()
    set(enc_key "")
    if(encryption STREQUAL "ecies_p256")
        set(enc_key "${ecies_key}")
    elseif(encryption STREQUAL "aes128_ctr_psk")
        set(enc_key "${psk_key}")
    endif()
    set(compression false)
    if(NOT encoder STREQUAL "none")
        set(compression true)
    endif()
    configure_file(chboot_test_config.toml.in "${config}" @ONLY)
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -m tools.chboot_tool codegen
            --config "${config}" --out-dir "${generated}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        RESULT_VARIABLE result
        ERROR_VARIABLE error
        OUTPUT_QUIET
    )
    if(NOT result STREQUAL "0")
        message(FATAL_ERROR "Configuration generation for ${name} failed (${result}):\n${error}")
    endif()

    set(fixtures "${case_dir}/fixtures")
    set(fixture_outputs)
    foreach(version IN ITEMS v1 v2)
        foreach(extension IN ITEMS raw chb img)
            list(APPEND fixture_outputs "${fixtures}/${version}.${extension}")
        endforeach()
    endforeach()
    set(builder "${CMAKE_CURRENT_SOURCE_DIR}/make_fixtures.py")
    add_custom_command(
        OUTPUT ${fixture_outputs}
        COMMAND "${Python3_EXECUTABLE}" "${builder}" "${config}" "${fixtures}"
        DEPENDS "${config}" "${builder}" "${sign_key}" ${enc_key} ${codegen_inputs}
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        VERBATIM
    )
    add_custom_target(${name}_fixtures DEPENDS ${fixture_outputs})

    add_library(${name}_boot STATIC ${component_sources} "${generated}/chboot_keys.c")
    target_include_directories(${name}_boot PUBLIC "${generated}" ${test_headers}
        "${generated}/app_export"
        "${CMAKE_SOURCE_DIR}/ports/host_sim/include")
    if(mode STREQUAL "overwrite")
        target_compile_definitions(${name}_boot PRIVATE CHBOOT_UF2_ALLOW_READBACK=1)
    endif()
    add_executable(${name} "${source}" test_support.c)
    target_link_libraries(${name} PRIVATE ${name}_boot)
    add_dependencies(${name} ${name}_fixtures)
    add_test(NAME ${name} COMMAND ${name} "${fixtures}")
endfunction()

add_sim_case(test_boot_and_powerloss test_boot_and_powerloss.c
    swap internal_flash none none)
add_sim_case(test_swap_mixed test_boot_and_powerloss.c
    swap external_spi_flash none none)
add_sim_case(test_ext_swap_psk test_ext_swap.c
    swap external_spi_flash aes128_ctr_psk lz4)
add_sim_case(test_ext_swap_ecies test_ext_swap.c
    swap external_spi_flash ecies_p256 lzma)
foreach(case IN ITEMS test_ext_swap_psk test_ext_swap_ecies)
    target_include_directories(${case} PRIVATE "${CMAKE_SOURCE_DIR}/core")
endforeach()
add_sim_case(test_overwrite_lzma test_dfu_and_modes.c
    overwrite external_spi_flash ecies_p256 lzma)
add_sim_case(test_overwrite_lz4 test_dfu_and_modes.c
    overwrite external_spi_flash aes128_ctr_psk lz4)
add_sim_case(test_overwrite_lzma_internal test_dfu_and_modes.c
    overwrite internal_flash ecies_p256 lzma)
add_sim_case(test_overwrite_lz4_internal test_dfu_and_modes.c
    overwrite internal_flash aes128_ctr_psk lz4)
add_sim_case(test_dfu_and_modes test_dfu_and_modes.c
    single internal_flash none none)
target_sources(test_dfu_and_modes PRIVATE "${CMAKE_SOURCE_DIR}/user/template_custom_proto.c")
target_include_directories(test_dfu_and_modes PRIVATE "${CMAKE_SOURCE_DIR}/user")

add_executable(test_w25qxx test_w25qxx.c)
target_link_libraries(test_w25qxx PRIVATE chboot_drivers)
add_test(NAME test_w25qxx COMMAND test_w25qxx)
