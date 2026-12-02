function(chboot_wch_ble)
    if(CHBOOT_WCH_APP_ONLY)
        return()
    endif()

    file(STRINGS "${CHBOOT_GENERATED_DIR}/chboot_config.h" ble_enabled
        REGEX "^#define CHBOOT_TRANS_BLE_ENABLE 1$")
    if(NOT ble_enabled)
        return()
    endif()

    set(CHBOOT_WCH_BLE_LIB_DIR "" CACHE PATH "WCH CH58x BLE library directory override")
    if(CHBOOT_WCH_BLE_LIB_DIR)
        get_filename_component(ble_dirs "${CHBOOT_WCH_BLE_LIB_DIR}" ABSOLUTE
            BASE_DIR "${CMAKE_SOURCE_DIR}")
    else()
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" -X utf8 -c [=[
from pathlib import Path
import sys
import tomllib

config = Path(sys.argv[1])
with config.open("rb") as stream:
    override = tomllib.load(stream)["target"].get("sdk_override_path")
if override:
    print((config.parent / Path(override).expanduser()).resolve().as_posix())
]=] "${CHBOOT_CONFIG_FILE}"
            ENCODING UTF-8
            OUTPUT_VARIABLE sdk_override
            OUTPUT_STRIP_TRAILING_WHITESPACE
            COMMAND_ERROR_IS_FATAL ANY
        )
        set(ble_dirs)
        foreach(sdk_root IN ITEMS sdk_override CHBOOT_WCH_SDK_DIR)
            if(sdk_root STREQUAL "CHBOOT_WCH_SDK_DIR")
                list(APPEND ble_dirs "${CMAKE_SOURCE_DIR}/third_party/wch/ch585/ble_lib")
            endif()
            set(sdk_dir "${${sdk_root}}")
            if(sdk_dir)
                list(APPEND ble_dirs
                    "${sdk_dir}"
                    "${sdk_dir}/BLE/LIB"
                    "${sdk_dir}/EXAM/BLE/LIB"
                    "${sdk_dir}/EVT/EXAM/BLE/LIB"
                    "${sdk_dir}/../BLE/LIB"
                )
            endif()
        endforeach()
    endif()

    foreach(ble_dir IN LISTS ble_dirs)
        if(EXISTS "${ble_dir}/CH58xBLE_LIB.h" AND EXISTS "${ble_dir}/libCH58xBLE.a" AND
           EXISTS "${ble_dir}/ble_task_scheduler.S")
            # Startup defines weak interrupt entries, so the scheduler must be linked as an object.
            target_sources(chboot_port PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/ch585/port_ch585_ble.c"
                "${ble_dir}/ble_task_scheduler.S")
            target_sources(chboot_ch585_sdk PRIVATE "${CHBOOT_WCH_SDK_DIR}/StdPeriphDriver/CH58x_adc.c")
            target_include_directories(chboot_port SYSTEM PRIVATE "${ble_dir}")
            target_link_libraries(chboot_port PRIVATE "${ble_dir}/libCH58xBLE.a")
            return()
        endif()
    endforeach()

    message(FATAL_ERROR
        "Set CHBOOT_WCH_BLE_LIB_DIR to the WCH directory containing CH58xBLE_LIB.h, libCH58xBLE.a and ble_task_scheduler.S")
endfunction()

chboot_wch_ble()
