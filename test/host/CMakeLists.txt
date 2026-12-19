# Host-side unit tests for the portable config parsing logic.
# Builds without the ESP-IDF: run with
#   cmake -S test/host -B build_host && cmake --build build_host && ctest --test-dir build_host
cmake_minimum_required(VERSION 3.16)
project(config_parser_tests C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

enable_testing()

set(COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../components/valve_common)

add_executable(test_config_parser
    test_config_parser.c
    ${COMMON_DIR}/config_parser.c
)

target_include_directories(test_config_parser PRIVATE ${COMMON_DIR}/include)
target_compile_definitions(test_config_parser PRIVATE HOST_TEST)
target_compile_options(test_config_parser PRIVATE -Wall -Wextra)

add_test(NAME config_parser COMMAND test_config_parser)

add_executable(test_uart_proto
    test_uart_proto.c
    ${COMMON_DIR}/uart_proto.c
    ${COMMON_DIR}/config_parser.c
)

target_include_directories(test_uart_proto PRIVATE ${COMMON_DIR}/include)
target_compile_definitions(test_uart_proto PRIVATE HOST_TEST)
target_compile_options(test_uart_proto PRIVATE -Wall -Wextra)

add_test(NAME uart_proto COMMAND test_uart_proto)
