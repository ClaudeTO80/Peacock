cmake_minimum_required(VERSION 3.23)

project(Peacock
    VERSION 0.1.0
    DESCRIPTION "Distributed job dispatcher and agent built on TK4CPP"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PEACOCK_BUILD_TESTS "Build the Peacock unit tests" ON)

add_library(peacock_core
    src/EventLog.cpp)
target_include_directories(peacock_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_compile_options(peacock_core PRIVATE -Wall -Wextra -Wpedantic)

if(PEACOCK_BUILD_TESTS)
    enable_testing()
    add_executable(peacock_event_log_tests tests/event_log_test.cpp)
    target_link_libraries(peacock_event_log_tests PRIVATE peacock_core)
    target_compile_options(peacock_event_log_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME event_log COMMAND peacock_event_log_tests)
endif()
