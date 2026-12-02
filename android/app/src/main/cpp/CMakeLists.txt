cmake_minimum_required(VERSION 3.18)
project(snails_android CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT DEFINED CORE_DIR)
    set(CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../core")
endif()

add_library(snails SHARED
    android_main.cpp
    ${CORE_DIR}/cpu.cpp
    ${CORE_DIR}/game.cpp
    ${CORE_DIR}/jit_a64.cpp
    ${CORE_DIR}/machine.cpp
    ${CORE_DIR}/natives.cpp
    ${CORE_DIR}/palm.cpp
    ${CORE_DIR}/pe.cpp
)

target_include_directories(snails PRIVATE ${CORE_DIR})
target_compile_options(snails PRIVATE -O3 -Wall -Wno-unused-parameter -fvisibility=hidden)
target_link_options(snails PRIVATE -Wl,--gc-sections)
target_link_libraries(snails PRIVATE android log aaudio nativewindow)
