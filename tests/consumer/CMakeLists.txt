cmake_minimum_required(VERSION 3.20)
project(sio_consumer LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(sio CONFIG REQUIRED)

add_executable(sio_consumer main.c)
target_link_libraries(sio_consumer PRIVATE sio::sio)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sio_consumer PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
