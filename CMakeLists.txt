cmake_minimum_required(VERSION 3.23)

project(Peacock
    VERSION 0.1.0
    DESCRIPTION "Distributed job dispatcher and agent built on TK4CPP"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PEACOCK_BUILD_TESTS "Build the Peacock unit tests" ON)
option(PEACOCK_BUILD_AGENT "Build the Peacock agent executable" ON)

# Third-party: cpp-httplib (header-only HTTP server/client), pinned as a submodule.
# The agent is TLS-only, so configuration fails if OpenSSL is not found.
set(HTTPLIB_REQUIRE_OPENSSL ON CACHE BOOL "" FORCE)
set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
set(HTTPLIB_TEST OFF CACHE BOOL "" FORCE)
set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
add_subdirectory(3rdParty/cpp-httplib EXCLUDE_FROM_ALL)

add_library(peacock_core
    src/EventLog.cpp
    src/RunRegistry.cpp
    src/AttemptRecovery.cpp)
target_include_directories(peacock_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_compile_options(peacock_core PRIVATE -Wall -Wextra -Wpedantic)

if(PEACOCK_BUILD_AGENT)
    add_executable(peacock_agent src/agent/main.cpp)
    target_link_libraries(peacock_agent PRIVATE peacock_core httplib::httplib)
    target_compile_definitions(peacock_agent PRIVATE PEACOCK_VERSION="${PROJECT_VERSION}")
    target_compile_options(peacock_agent PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(PEACOCK_BUILD_TESTS)
    enable_testing()
    add_executable(peacock_event_log_tests tests/event_log_test.cpp)
    target_link_libraries(peacock_event_log_tests PRIVATE peacock_core)
    target_compile_options(peacock_event_log_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME event_log COMMAND peacock_event_log_tests)

    find_package(Threads REQUIRED)
    add_executable(peacock_run_registry_tests tests/run_registry_test.cpp)
    target_link_libraries(peacock_run_registry_tests PRIVATE peacock_core Threads::Threads)
    target_compile_options(peacock_run_registry_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME run_registry COMMAND peacock_run_registry_tests)

    add_executable(peacock_attempt_recovery_tests tests/attempt_recovery_test.cpp)
    target_link_libraries(peacock_attempt_recovery_tests PRIVATE peacock_core)
    target_compile_options(peacock_attempt_recovery_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME attempt_recovery COMMAND peacock_attempt_recovery_tests)
endif()
