add_library(chboot_compress STATIC
    chboot_lz4.c
    chboot_lzma.c
)
target_include_directories(chboot_compress PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(TARGET chboot_headers)
    target_link_libraries(chboot_compress PUBLIC chboot_headers)
endif()
