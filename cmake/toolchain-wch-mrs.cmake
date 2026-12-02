set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR riscv)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(CHBOOT_MRS_TOOLCHAIN_DIR "" CACHE PATH "MounRiver RISC-V GCC directory")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CHBOOT_MRS_TOOLCHAIN_DIR)
set(mrs_toolchains
    "C:/MounRiver/MounRiver_Studio3/resources/app/resources/win32/components/WCH/Toolchain")

if(NOT CMAKE_C_COMPILER)
    find_program(CMAKE_C_COMPILER
        NAMES riscv-wch-elf-gcc riscv32-wch-elf-gcc riscv-none-embed-gcc
        NAMES_PER_DIR
        HINTS "${CHBOOT_MRS_TOOLCHAIN_DIR}" "$ENV{MRS_TOOLCHAIN_DIR}"
            "${mrs_toolchains}/RISC-V Embedded GCC12/bin"
            "${mrs_toolchains}/RISC-V Embedded GCC15/bin"
            "${mrs_toolchains}/RISC-V Embedded GCC/bin"
        PATH_SUFFIXES bin
        NO_CMAKE_FIND_ROOT_PATH
    )
    if(NOT CMAKE_C_COMPILER)
        message(FATAL_ERROR "MounRiver RISC-V GCC not found. Set CHBOOT_MRS_TOOLCHAIN_DIR to its bin directory.")
    endif()
endif()
if(NOT CMAKE_ASM_COMPILER)
    set(CMAKE_ASM_COMPILER "${CMAKE_C_COMPILER}")
endif()

get_filename_component(mrs_bin "${CMAKE_C_COMPILER}" DIRECTORY)
get_filename_component(mrs_gcc "${CMAKE_C_COMPILER}" NAME_WE)
string(REGEX REPLACE "gcc(-[0-9.]+)?$" "" mrs_prefix "${mrs_gcc}")
foreach(tool IN ITEMS objcopy objdump size)
    string(TOUPPER "${tool}" tool_var)
    find_program(CMAKE_${tool_var} NAMES "${mrs_prefix}${tool}"
        HINTS "${mrs_bin}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
endforeach()
