cmake_minimum_required(VERSION 3.16)
project(sucker_host_test LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../components/sucker_core
                 ${CMAKE_CURRENT_BINARY_DIR}/sucker_core)

target_compile_options(sucker_core PRIVATE -Wall -Wextra -Werror -Wpedantic)

add_executable(test_sucker_core test_controller.cpp)
target_link_libraries(test_sucker_core PRIVATE sucker_core)
target_compile_options(test_sucker_core PRIVATE -Wall -Wextra -Werror -Wpedantic)

add_test(NAME sucker_core_unit COMMAND test_sucker_core)
