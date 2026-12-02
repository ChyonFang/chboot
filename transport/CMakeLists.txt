add_library(chboot_transport STATIC
    proto_chboot_dfu.c
    proto_ymodem.c
    trans_usb_uf2.c
    links/link_stubs.c
)
target_link_libraries(chboot_transport PUBLIC chboot_headers)
