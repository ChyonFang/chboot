if(NOT CHBOOT_TARGET_MCU_NAME MATCHES "^CH58[45]")
    message(FATAL_ERROR "WCH port for ${CHBOOT_TARGET_MCU_NAME} is unavailable")
endif()

set(sdk "${CHBOOT_WCH_SDK_DIR}")
set(driver "${sdk}/StdPeriphDriver")

add_library(chboot_ch585_sdk STATIC
    "${driver}/CH58x_clk.c"
    "${driver}/CH58x_flash.c"
    "${driver}/CH58x_gpio.c"
    "${driver}/CH58x_pwr.c"
    "${driver}/CH58x_spi0.c"
    "${driver}/CH58x_sys.c"
    "${driver}/CH58x_uart0.c"
    "${driver}/CH58x_uart1.c"
    "${driver}/CH58x_uart2.c"
    "${driver}/CH58x_uart3.c"
)
set_target_properties(chboot_ch585_sdk PROPERTIES C_EXTENSIONS ON)
target_include_directories(chboot_ch585_sdk SYSTEM PUBLIC "${driver}/inc" "${sdk}/RVMSIS")
target_compile_options(chboot_ch585_sdk PRIVATE
    -include "${CMAKE_CURRENT_SOURCE_DIR}/common/ch585_clock.h")
target_link_libraries(chboot_ch585_sdk PUBLIC chboot_headers "${driver}/libISP585.a")

if(CHBOOT_WCH_APP_ONLY)
    set(startup "${sdk}/Startup/startup_CH585.S")
else()
    set(startup ch585/startup_ch585_boot.S)
endif()

# Link the port objects before the weak transport and crypto defaults.
add_library(chboot_port OBJECT
    "${startup}"
    common/ch58x_gpio_id.c
    common/chboot_retained.c
    ch585/port_ch585_core.c
    ch585/port_ch585_flash.c
    ch585/port_ch585_uart.c
    ch585/port_ch585_aes.c
)
set_target_properties(chboot_port PROPERTIES C_EXTENSIONS ON)
target_include_directories(chboot_port PRIVATE common ch585)
target_compile_options(chboot_port PRIVATE $<$<COMPILE_LANGUAGE:C>:-fno-delete-null-pointer-checks>)
target_link_libraries(chboot_port
    PUBLIC chboot_ch585_sdk
    PRIVATE chboot_crypto chboot_drivers)

if(CHBOOT_WCH_APP_ONLY)
    target_compile_definitions(chboot_port PRIVATE CHBOOT_WCH_APP_ONLY)
else()
    set(usb_source "${CMAKE_CURRENT_SOURCE_DIR}/ch585/port_ch585_usb.c")
    if(EXISTS "${usb_source}")
        target_sources(chboot_port PRIVATE "${usb_source}")
    endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/chboot_wch_ble.cmake")
