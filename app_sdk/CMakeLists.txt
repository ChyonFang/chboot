add_library(chboot_app STATIC src/chboot_app.c)
target_link_libraries(chboot_app PUBLIC chboot_headers)
target_include_directories(chboot_app
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CHBOOT_GENERATED_DIR}/app_export"
)
