# Host-side unit tests
#
#   cmake -S tests -B build/tests && cmake --build build/tests && ctest --test-dir build/tests --output-on-failure

cmake_minimum_required(VERSION 3.13)
project(BlueSCSI_tests CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

add_compile_options(-Wall -Wextra -Werror -g -fsanitize=address,undefined)
add_link_options(-fsanitize=address,undefined)

add_executable(test_tape
    test_main.cpp
    test_tape_records.cpp
    test_tape_record_cmd.cpp
    stubs/scsi_stubs.cpp
    ${ROOT}/src/BlueSCSI_tape_records.cpp
    ${ROOT}/src/BlueSCSI_tape_record_cmd.cpp
)

# The stub BlueSCSI_log.h is included first and shares the firmware header's
# include guard, so it takes the place of the firmware's, which needs the
# platform SDK.
target_compile_options(test_tape PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/stubs/BlueSCSI_log.h)
target_include_directories(test_tape PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${ROOT}/src
    ${ROOT}/lib/SCSI2SD/include
    ${ROOT}/lib/SCSI2SD/src/firmware
    ${ROOT}/lib/BlueSCSI_platform_RP2MCU
)

enable_testing()
add_test(NAME tape COMMAND test_tape)
