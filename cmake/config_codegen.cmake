find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)

set(CHBOOT_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(GLOB codegen_inputs CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tools/chboot_tool/*.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CHBOOT_CONFIG_FILE}" ${codegen_inputs})

execute_process(
    COMMAND "${Python3_EXECUTABLE}" -m tools.chboot_tool codegen
        --config "${CHBOOT_CONFIG_FILE}" --out-dir "${CHBOOT_GENERATED_DIR}"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    RESULT_VARIABLE codegen_result
    ERROR_VARIABLE codegen_error
)
if(NOT codegen_result STREQUAL "0")
    message(FATAL_ERROR "Configuration generation failed (${codegen_result}):\n${codegen_error}")
elseif(codegen_error)
    string(STRIP "${codegen_error}" codegen_error)
    message(NOTICE "${codegen_error}")
endif()

set(build_vars "${CHBOOT_GENERATED_DIR}/chboot_build_vars.cmake")
if(EXISTS "${build_vars}")
    include("${build_vars}")
endif()

file(STRINGS "${CHBOOT_GENERATED_DIR}/chboot_config.h" mcu_definitions
    REGEX "^#[ \t]*define[ \t]+CHBOOT_((TARGET_)?MCU_NAME|MCU_MARCH|MCU_MABI)[ \t]+")
foreach(definition IN LISTS mcu_definitions)
    if(definition MATCHES "CHBOOT_(TARGET_MCU_NAME|MCU_NAME|MCU_MARCH|MCU_MABI)[ \t]+\"([^\"]+)\"")
        set(mcu_var "CHBOOT_${CMAKE_MATCH_1}")
        set(mcu_value "${CMAKE_MATCH_2}")
        if(mcu_var STREQUAL "CHBOOT_MCU_NAME")
            set(mcu_var CHBOOT_TARGET_MCU_NAME)
        endif()
        if(NOT DEFINED ${mcu_var})
            set(${mcu_var} "${mcu_value}")
        endif()
    endif()
endforeach()

if(NOT DEFINED CHBOOT_TARGET_MCU_NAME)
    set(CHBOOT_TARGET_MCU_NAME CH585M)
endif()
if(NOT DEFINED CHBOOT_MCU_MARCH AND CHBOOT_TARGET_MCU_NAME MATCHES "^CH585")
    set(CHBOOT_MCU_MARCH rv32imc_zba_zbb_zbc_zbs_xw)
endif()
if(NOT DEFINED CHBOOT_MCU_MABI AND CHBOOT_TARGET_MCU_NAME MATCHES "^CH585")
    set(CHBOOT_MCU_MABI ilp32)
endif()
if(CHBOOT_PLATFORM STREQUAL "wch" AND (NOT CHBOOT_MCU_MARCH OR NOT CHBOOT_MCU_MABI))
    message(FATAL_ERROR "Compiler architecture and ABI are required for ${CHBOOT_TARGET_MCU_NAME}")
endif()
