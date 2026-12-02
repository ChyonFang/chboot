set(CHBOOT_WCH_SDK_DIR "" CACHE PATH "WCH SDK source directory or extraction directory")
set(CHBOOT_WCH_SDK_ARCHIVE "" CACHE FILEPATH "Local WCH SDK ZIP override")

function(chboot_prepare_sdk series out_dir)
    set(manifest "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/sdk_manifest.toml")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manifest}")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -c [=[
import pathlib
import sys
import tomllib

with open(sys.argv[1], "rb") as stream:
    sdk = tomllib.load(stream)["sdk"][sys.argv[2]]
print(pathlib.Path(sdk["archive"]).expanduser().as_posix())
print(pathlib.Path(sdk["cache"]).expanduser().as_posix())
]=] "${manifest}" "${series}"
        RESULT_VARIABLE manifest_result
        OUTPUT_VARIABLE paths
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT manifest_result STREQUAL "0")
        message(FATAL_ERROR "Could not read the SDK manifest for ${series}")
    endif()
    string(REPLACE "\r" "" paths "${paths}")
    string(REPLACE "\n" ";" paths "${paths}")
    list(GET paths 0 archive)
    list(GET paths 1 sdk_dir)
    if(CHBOOT_WCH_SDK_ARCHIVE)
        set(archive "${CHBOOT_WCH_SDK_ARCHIVE}")
    endif()
    if(CHBOOT_WCH_SDK_DIR)
        get_filename_component(sdk_dir "${CHBOOT_WCH_SDK_DIR}" ABSOLUTE
            BASE_DIR "${CMAKE_SOURCE_DIR}")
    endif()

    set(sdk_files
        "Ld/Link.ld"
        "RVMSIS/core_riscv.h"
        "Startup/startup_CH585.S"
        "StdPeriphDriver/inc/ISP585.h"
        "StdPeriphDriver/libISP585.a"
    )
    foreach(sdk_file IN LISTS sdk_files)
        if(NOT EXISTS "${sdk_dir}/${sdk_file}")
            if(NOT EXISTS "${archive}")
                message(FATAL_ERROR "WCH SDK archive not found: ${archive}. Set CHBOOT_WCH_SDK_ARCHIVE or CHBOOT_WCH_SDK_DIR.")
            endif()
            file(MAKE_DIRECTORY "${sdk_dir}")
            file(LOCK "${sdk_dir}/.extract.lock" GUARD FUNCTION TIMEOUT 60)
            if(NOT EXISTS "${sdk_dir}/${sdk_file}")
                file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${sdk_dir}")
            endif()
            break()
        endif()
    endforeach()
    foreach(sdk_file IN LISTS sdk_files)
        if(NOT EXISTS "${sdk_dir}/${sdk_file}")
            message(FATAL_ERROR "WCH SDK is missing ${sdk_file} in ${sdk_dir}")
        endif()
    endforeach()
    set(${out_dir} "${sdk_dir}" PARENT_SCOPE)
endfunction()

if(CHBOOT_TARGET_MCU_NAME MATCHES "^CH58[45]")
    chboot_prepare_sdk(ch585 CHBOOT_WCH_SDK_DIR)
elseif(NOT IS_DIRECTORY "${CHBOOT_WCH_SDK_DIR}")
    message(FATAL_ERROR "Set CHBOOT_WCH_SDK_DIR for ${CHBOOT_TARGET_MCU_NAME}")
endif()
