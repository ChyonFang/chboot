if(NOT TARGET chboot_port)
    message(FATAL_ERROR "The WCH port must provide the chboot_port target")
endif()

set(linker_script "${CHBOOT_GENERATED_DIR}/chboot_linker.ld")
add_executable(chboot "${CMAKE_CURRENT_LIST_DIR}/wch_entry.c")
set_target_properties(chboot PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${linker_script}")
target_link_libraries(chboot PRIVATE
    chboot_headers
    "-Wl,--start-group"
    "-Wl,--whole-archive" chboot_user "-Wl,--no-whole-archive"
    chboot_core chboot_port chboot_crypto chboot_compress chboot_drivers chboot_transport
    "-Wl,--end-group"
)
target_link_options(chboot PRIVATE
    "-T${linker_script}" -Wl,--gc-sections -Wl,-u,_start
    -nostartfiles --specs=nano.specs --specs=nosys.specs
)

set(image_dir "${CMAKE_BINARY_DIR}")
if(CMAKE_CONFIGURATION_TYPES)
    string(APPEND image_dir "/$<CONFIG>")
endif()
add_custom_command(
    OUTPUT "${image_dir}/chboot.bin" "${image_dir}/chboot.hex"
    COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:chboot>" "${image_dir}/chboot.bin"
    COMMAND "${CMAKE_OBJCOPY}" -O ihex "$<TARGET_FILE:chboot>" "${image_dir}/chboot.hex"
    DEPENDS chboot
    VERBATIM
)
add_custom_target(chboot_images ALL DEPENDS "${image_dir}/chboot.bin" "${image_dir}/chboot.hex")
