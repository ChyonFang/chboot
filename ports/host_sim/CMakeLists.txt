add_library(chboot_port STATIC host_sim_port.c)
target_include_directories(chboot_port PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(chboot_port PUBLIC chboot_headers chboot_drivers)
