cmake_minimum_required(VERSION 3.24)

get_filename_component(CHBOOT_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(CMAKE_TOOLCHAIN_FILE "${CHBOOT_ROOT}/cmake/toolchain-wch-mrs.cmake" CACHE FILEPATH "WCH toolchain")
project(ch585_blinky LANGUAGES C ASM)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

set(CHBOOT_CONFIG_FILE "${CHBOOT_ROOT}/chboot_config.toml" CACHE FILEPATH "Board configuration")
set(CHBOOT_APP_BUILD_TAG "blinky" CACHE STRING "Console build tag")
set(CHBOOT_APP_EXTRA_SOURCES "" CACHE STRING "Additional application sources")
option(CHBOOT_APP_AUTO_CONFIRM "Confirm the application at startup" ON)
string(LENGTH "${CHBOOT_APP_BUILD_TAG}" tag_length)
if(tag_length GREATER 48 OR NOT CHBOOT_APP_BUILD_TAG MATCHES "^[A-Za-z0-9_.+-]+$")
    message(FATAL_ERROR "CHBOOT_APP_BUILD_TAG must be 1-48 characters from A-Z, a-z, 0-9, _, ., +, -")
endif()
get_filename_component(config "${CHBOOT_CONFIG_FILE}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(CHBOOT_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
file(GLOB codegen_inputs CONFIGURE_DEPENDS "${CHBOOT_ROOT}/tools/chboot_tool/*.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${config}" ${codegen_inputs})
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B -m tools.chboot_tool codegen
        --config "${config}" --out-dir "${CHBOOT_GENERATED_DIR}"
    WORKING_DIRECTORY "${CHBOOT_ROOT}"
    COMMAND_ERROR_IS_FATAL ANY
)

file(STRINGS "${CHBOOT_GENERATED_DIR}/chboot_config.h" mcu
    REGEX "^#define CHBOOT_TARGET_MCU_NAME ")
string(REGEX REPLACE "^#define CHBOOT_TARGET_MCU_NAME \"([^\"]+)\"$" "\\1" CHBOOT_TARGET_MCU_NAME "${mcu}")
include("${CHBOOT_ROOT}/cmake/sdk_manager.cmake")

add_library(chboot_headers INTERFACE)
target_include_directories(chboot_headers INTERFACE
    "${CHBOOT_GENERATED_DIR}"
    "${CHBOOT_ROOT}/core/include"
    "${CHBOOT_ROOT}/ports/include"
    "${CHBOOT_ROOT}/crypto/include"
    "${CHBOOT_ROOT}/drivers/include"
)
set(arch -march=rv32imc_zba_zbb_zbc_zbs_xw -mabi=ilp32)
target_compile_options(chboot_headers INTERFACE ${arch}
    $<$<COMPILE_LANGUAGE:C>:-Os;-ffunction-sections;-fdata-sections;--specs=nano.specs>)
target_link_options(chboot_headers INTERFACE ${arch})

set(CHBOOT_WCH_APP_ONLY ON)
add_subdirectory("${CHBOOT_ROOT}/crypto" crypto)
add_subdirectory("${CHBOOT_ROOT}/drivers" drivers)
add_subdirectory("${CHBOOT_ROOT}/ports/wch" port)
add_subdirectory("${CHBOOT_ROOT}/app_sdk" app_sdk)

set(linker_script "${CHBOOT_GENERATED_DIR}/app_export/app_linker.ld")
add_executable(ch585_blinky main.c usb_cdc.c)
if(CHBOOT_APP_EXTRA_SOURCES)
    target_sources(ch585_blinky PRIVATE ${CHBOOT_APP_EXTRA_SOURCES})
    target_include_directories(ch585_blinky PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(ch585_blinky PRIVATE CHBOOT_APP_CONSOLE_EXTENSION=1)
endif()
set_target_properties(ch585_blinky PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${linker_script}")
target_link_libraries(ch585_blinky PRIVATE chboot_app chboot_port)
target_compile_definitions(ch585_blinky PRIVATE
    CHBOOT_APP_BUILD_TAG="${CHBOOT_APP_BUILD_TAG}"
    CHBOOT_APP_AUTO_CONFIRM=$<BOOL:${CHBOOT_APP_AUTO_CONFIRM}>
)
target_link_options(ch585_blinky PRIVATE "-T${linker_script}" -Wl,--gc-sections
    -nostartfiles --specs=nano.specs --specs=nosys.specs)

add_custom_command(TARGET ch585_blinky POST_BUILD
    COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:ch585_blinky>"
        "$<TARGET_FILE_DIR:ch585_blinky>/ch585_blinky.bin"
    VERBATIM
)
