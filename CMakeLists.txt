cmake_minimum_required(VERSION 3.24)
project(chboot LANGUAGES C)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(CMAKE_CROSSCOMPILING)
    set(default_platform wch)
else()
    set(default_platform host_sim)
endif()
set(CHBOOT_PLATFORM "${default_platform}" CACHE STRING "Target platform")
set_property(CACHE CHBOOT_PLATFORM PROPERTY STRINGS host_sim wch)
if(NOT CHBOOT_PLATFORM MATCHES "^(host_sim|wch)$")
    message(FATAL_ERROR "CHBOOT_PLATFORM must be host_sim or wch")
endif()

set(CHBOOT_BOARD_DIR "" CACHE PATH "External board directory")
set(CHBOOT_CONFIG_FILE "" CACHE FILEPATH "TOML configuration override")
if(CHBOOT_BOARD_DIR)
    get_filename_component(CHBOOT_BOARD_DIR "${CHBOOT_BOARD_DIR}" ABSOLUTE
        BASE_DIR "${CMAKE_SOURCE_DIR}")
    if(NOT IS_DIRECTORY "${CHBOOT_BOARD_DIR}")
        message(FATAL_ERROR "Board directory does not exist: ${CHBOOT_BOARD_DIR}")
    endif()
endif()
if(CHBOOT_CONFIG_FILE)
    get_filename_component(CHBOOT_CONFIG_FILE "${CHBOOT_CONFIG_FILE}" ABSOLUTE
        BASE_DIR "${CMAKE_SOURCE_DIR}")
elseif(CHBOOT_BOARD_DIR AND EXISTS "${CHBOOT_BOARD_DIR}/chboot_config.toml")
    set(CHBOOT_CONFIG_FILE "${CHBOOT_BOARD_DIR}/chboot_config.toml")
else()
    set(CHBOOT_CONFIG_FILE "${CMAKE_SOURCE_DIR}/chboot_config.toml")
endif()
include(cmake/config_codegen.cmake)

add_library(chboot_headers INTERFACE)
target_include_directories(chboot_headers INTERFACE
    "${CHBOOT_GENERATED_DIR}"
    "${CMAKE_SOURCE_DIR}/core/include"
    "${CMAKE_SOURCE_DIR}/ports/include"
    "${CMAKE_SOURCE_DIR}/crypto/include"
    "${CMAKE_SOURCE_DIR}/compress/include"
    "${CMAKE_SOURCE_DIR}/drivers/include"
    "${CMAKE_SOURCE_DIR}/transport/include"
    "${CMAKE_SOURCE_DIR}/app_sdk/include"
)

if(CHBOOT_PLATFORM STREQUAL "wch")
    enable_language(ASM)
    include(cmake/sdk_manager.cmake)
    target_compile_options(chboot_headers INTERFACE
        "-march=${CHBOOT_MCU_MARCH}" "-mabi=${CHBOOT_MCU_MABI}"
        $<$<COMPILE_LANGUAGE:C>:-Os;-ffunction-sections;-fdata-sections;--specs=nano.specs>
    )
    target_link_options(chboot_headers INTERFACE
        "-march=${CHBOOT_MCU_MARCH}" "-mabi=${CHBOOT_MCU_MABI}"
    )
endif()

add_subdirectory(crypto)
add_subdirectory(compress)
add_subdirectory(drivers)
add_subdirectory(transport)
add_subdirectory(core)

get_target_property(core_sources chboot_core SOURCES)
set(has_key_source FALSE)
foreach(source IN LISTS core_sources)
    if(source MATCHES "(^|[/\\\\])chboot_keys\\.c$")
        set(has_key_source TRUE)
        break()
    endif()
endforeach()
if(NOT has_key_source)
    target_sources(chboot_core PRIVATE "${CHBOOT_GENERATED_DIR}/chboot_keys.c")
endif()

if(CHBOOT_BOARD_DIR AND EXISTS "${CHBOOT_BOARD_DIR}/CMakeLists.txt")
    add_subdirectory("${CHBOOT_BOARD_DIR}" "${CMAKE_BINARY_DIR}/board")
elseif(CHBOOT_BOARD_DIR)
    file(GLOB board_sources CONFIGURE_DEPENDS "${CHBOOT_BOARD_DIR}/*.c")
    if(board_sources)
        add_library(chboot_user STATIC ${board_sources})
        target_include_directories(chboot_user PRIVATE "${CHBOOT_BOARD_DIR}")
        target_link_libraries(chboot_user PUBLIC chboot_headers)
    else()
        add_subdirectory(user)
    endif()
else()
    add_subdirectory(user)
endif()
if(NOT TARGET chboot_user)
    message(FATAL_ERROR "The board build must provide the chboot_user target")
endif()

add_subdirectory(app_sdk)

if(CHBOOT_PLATFORM STREQUAL "host_sim")
    add_subdirectory(ports/host_sim)
    option(BUILD_TESTING "Build the host simulator tests" ON)
    if(BUILD_TESTING)
        enable_testing()
        add_subdirectory(tests/host_sim)
    endif()
elseif(EXISTS "${CMAKE_SOURCE_DIR}/ports/wch/CMakeLists.txt")
    add_subdirectory(ports/wch)
    include(cmake/wch_firmware.cmake)
else()
    message(STATUS "WCH firmware requires a port under ports/wch")
endif()
