add_library(chboot_crypto STATIC
    chboot_crc32.c
    chboot_sha256.c
    chboot_aes128.c
    chboot_ecc256.c
)
target_include_directories(chboot_crypto PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(TARGET chboot_headers)
    target_link_libraries(chboot_crypto PUBLIC chboot_headers)
endif()
