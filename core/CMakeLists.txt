add_library(chboot_core STATIC
    boot_main.c
    dfu_manager.c
    dfu_sink.c
    ext_swap.c
    image_verify.c
    stream_writer.c
    swap_engine.c
)
target_link_libraries(chboot_core PUBLIC
    chboot_headers chboot_crypto chboot_compress chboot_drivers chboot_transport
)
