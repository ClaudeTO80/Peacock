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
option(PEACOCK_BUILD_DOCS "Add the 'docs' target (Doxygen HTML, warnings are errors)" OFF)

# Third-party: cpp-httplib (header-only HTTP/HTTPS), pinned as a submodule at tag v0.70.0.
# TLS is mandatory for the agent, so OpenSSL is required.
set(HTTPLIB_REQUIRE_OPENSSL ON CACHE BOOL "" FORCE)
set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
set(HTTPLIB_TEST OFF CACHE BOOL "" FORCE)
set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
add_subdirectory(3rdParty/cpp-httplib EXCLUDE_FROM_ALL)

# TK4CPP: only the JSON module is built. Every other module is switched off before
# add_subdirectory so that the framework does not configure unrelated components.
set(TK4CPP_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(TK4CPP_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(TK4CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TK4CPP_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(TK4CPP_INSTALL OFF CACHE BOOL "" FORCE)
foreach(_m Logging Thread Utility JWT XML DataLayer Encode CSV DB Chart ArgsParse Lua Process Zip Scheduler Crypto)
    string(TOUPPER "${_m}" _M)
    set(TK4CPP_BUILD_${_M} OFF CACHE BOOL "" FORCE)
endforeach()
set(TK4CPP_BUILD_JSON ON CACHE BOOL "" FORCE)
add_subdirectory(3rdParty/tk4cpp)

add_library(peacock_core
    src/EventLog.cpp)
target_include_directories(peacock_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_compile_options(peacock_core PRIVATE -Wall -Wextra -Wpedantic)

if(PEACOCK_BUILD_AGENT)
    add_executable(peacock_agent src/agent/main.cpp)
    target_link_libraries(peacock_agent PRIVATE peacock_core httplib::httplib TK4CPP::JSON)
    target_compile_definitions(peacock_agent PRIVATE PEACOCK_VERSION="${PROJECT_VERSION}")
    target_compile_options(peacock_agent PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(PEACOCK_BUILD_DOCS)
    find_package(Doxygen REQUIRED)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/docs/Doxyfile.in ${CMAKE_BINARY_DIR}/Doxyfile @ONLY)
    add_custom_target(docs
        COMMAND ${DOXYGEN_EXECUTABLE} ${CMAKE_BINARY_DIR}/Doxyfile
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "Generating Peacock documentation (warnings are errors)"
        VERBATIM)
endif()

if(PEACOCK_BUILD_TESTS)
    enable_testing()
    add_executable(peacock_event_log_tests tests/event_log_test.cpp)
    target_link_libraries(peacock_event_log_tests PRIVATE peacock_core)
    target_compile_options(peacock_event_log_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME event_log COMMAND peacock_event_log_tests)
endif()
