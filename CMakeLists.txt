cmake_minimum_required(VERSION 3.23)

project(Peacock
    VERSION 0.1.0
    DESCRIPTION "Distributed job dispatcher and agent built on TK4CPP"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PEACOCK_BUILD_TESTS "Build the Peacock unit tests" ON)
option(PEACOCK_BUILD_AGENT "Build the Peacock agent and wrapper executables" ON)
option(PEACOCK_BUILD_DISPATCH "Build the Peacock dispatcher client (peacock_dispatch)" ON)
option(PEACOCK_BUILD_CENTRAL "Build the Peacock event receiver (peacock_central)" ON)

# Third-party: cpp-httplib (header-only HTTP server/client), pinned as a submodule.
# The agent is TLS-only, so configuration fails if OpenSSL is not found.
set(HTTPLIB_REQUIRE_OPENSSL ON CACHE BOOL "" FORCE)
set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
set(HTTPLIB_TEST OFF CACHE BOOL "" FORCE)
set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
add_subdirectory(3rdParty/cpp-httplib EXCLUDE_FROM_ALL)

# TK4CPP modules, built from the submodule as static libraries only.
# Process runs the jobs; JSON parses request bodies with the picojson backend,
# which is header-only and must be initialised in the submodule (3rdParty/tk4cpp/3rdParty/picojson).
set(TK4CPP_CXX_STANDARD 23 CACHE STRING "" FORCE)
set(TK4CPP_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(TK4CPP_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(TK4CPP_PROCESS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TK4CPP_PROCESS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(TK4CPP_PROCESS_INSTALL OFF CACHE BOOL "" FORCE)
set(TK4CPP_JSON_BACKEND PICOJSON CACHE STRING "" FORCE)
set(TK4CPP_THIRD_PARTY_FOLDER "${CMAKE_CURRENT_SOURCE_DIR}/3rdParty/tk4cpp/3rdParty" CACHE PATH "" FORCE)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/3rdParty/tk4cpp/cmake")
include(TK4CPPModule)
add_subdirectory(3rdParty/tk4cpp/modules/Process)
add_subdirectory(3rdParty/tk4cpp/modules/JSON)
add_subdirectory(3rdParty/tk4cpp/modules/Crypto)
add_subdirectory(3rdParty/tk4cpp/modules/JWT)
add_subdirectory(3rdParty/tk4cpp/modules/DB)

add_library(peacock_core
    src/EventLog.cpp
    src/RunRegistry.cpp
    src/AttemptRecovery.cpp
    src/AtomicFile.cpp
    src/JobSpec.cpp
    src/AttemptSpec.cpp
    src/Scheduler.cpp
    src/SystemMemory.cpp
    src/EventJournal.cpp)
target_include_directories(peacock_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
target_link_libraries(peacock_core PRIVATE TK4CPP::JSON)
target_compile_options(peacock_core PRIVATE -Wall -Wextra -Wpedantic)

# The HTTPS client is shared by the dispatcher client and the agent, which calls the dispatcher to deliver events.
if(PEACOCK_BUILD_AGENT OR PEACOCK_BUILD_DISPATCH OR PEACOCK_BUILD_CENTRAL)
    add_library(peacock_client STATIC src/dispatch/AgentClient.cpp)
    target_include_directories(peacock_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(peacock_client PUBLIC httplib::httplib)
    target_compile_options(peacock_client PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(PEACOCK_BUILD_AGENT)
    add_executable(peacock_agent src/agent/main.cpp src/agent/EventSender.cpp src/agent/Identity.cpp)
    target_link_libraries(peacock_agent PRIVATE peacock_core peacock_client httplib::httplib TK4CPP::Process TK4CPP::JSON TK4CPP::JWT TK4CPP::Crypto)
    target_compile_definitions(peacock_agent PRIVATE PEACOCK_VERSION="${PROJECT_VERSION}")
    target_compile_options(peacock_agent PRIVATE -Wall -Wextra -Wpedantic)

    add_executable(peacock_wrapper src/wrapper/main.cpp)
    target_link_libraries(peacock_wrapper PRIVATE peacock_core TK4CPP::Process)
    target_compile_options(peacock_wrapper PRIVATE -Wall -Wextra -Wpedantic)
endif()

# The dispatcher's trust record: agents, their pinned keys and revocations, kept in a database.
add_library(peacock_trust STATIC src/central/Trust.cpp)
target_include_directories(peacock_trust PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(peacock_trust PUBLIC TK4CPP::JWT TK4CPP::Crypto TK4CPP::DB peacock_core)
target_compile_options(peacock_trust PRIVATE -Wall -Wextra -Wpedantic)

# The dispatcher's runs and attempts: queue, dispatch and transition rules, kept in a database.
add_library(peacock_runs STATIC src/central/RunStore.cpp src/central/Placement.cpp)
target_include_directories(peacock_runs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(peacock_runs PUBLIC TK4CPP::DB peacock_core)
target_compile_options(peacock_runs PRIVATE -Wall -Wextra -Wpedantic)

if(PEACOCK_BUILD_CENTRAL)
    add_executable(peacock_central src/central/main.cpp)
    target_link_libraries(peacock_central PRIVATE peacock_core peacock_trust peacock_runs peacock_client httplib::httplib TK4CPP::JSON TK4CPP::JWT TK4CPP::Crypto)
    target_compile_options(peacock_central PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(PEACOCK_BUILD_DISPATCH)
    add_executable(peacock_dispatch src/dispatch/main.cpp)
    target_link_libraries(peacock_dispatch PRIVATE peacock_client)
    target_compile_options(peacock_dispatch PRIVATE -Wall -Wextra -Wpedantic)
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

    add_executable(peacock_job_spec_tests tests/job_spec_test.cpp)
    target_link_libraries(peacock_job_spec_tests PRIVATE peacock_core)
    target_compile_options(peacock_job_spec_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME job_spec COMMAND peacock_job_spec_tests)

    add_executable(peacock_queue_tests tests/queue_test.cpp)
    target_link_libraries(peacock_queue_tests PRIVATE peacock_core)
    target_compile_options(peacock_queue_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME queue COMMAND peacock_queue_tests)

    add_executable(peacock_run_store_tests tests/run_store_test.cpp)
    target_link_libraries(peacock_run_store_tests PRIVATE peacock_runs)
    target_compile_options(peacock_run_store_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME run_store COMMAND peacock_run_store_tests)

    add_executable(peacock_placement_tests tests/placement_test.cpp)
    target_link_libraries(peacock_placement_tests PRIVATE peacock_runs)
    target_compile_options(peacock_placement_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME placement COMMAND peacock_placement_tests)

    add_executable(peacock_event_journal_tests tests/event_journal_test.cpp)
    target_link_libraries(peacock_event_journal_tests PRIVATE peacock_core)
    target_compile_options(peacock_event_journal_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME event_journal COMMAND peacock_event_journal_tests)

    if(PEACOCK_BUILD_AGENT)
        add_test(NAME wrapper_smoke
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/wrapper_smoke.sh $<TARGET_FILE:peacock_wrapper>)
        add_test(NAME agent_late_start
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_late_start.sh
                         $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>)
        set_tests_properties(agent_late_start PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME agent_responsive
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_responsive.sh
                         $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>)
        set_tests_properties(agent_responsive PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME agent_e2e
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_e2e.sh
                         $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>)
        set_tests_properties(agent_e2e PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME agent_cancel_early
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_cancel_early.sh
                         $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>)
        set_tests_properties(agent_cancel_early PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME agent_failed_launch
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_failed_launch.sh
                         $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>)
        set_tests_properties(agent_failed_launch PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME agent_late_wrapper_restart
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_late_wrapper_restart.sh
                         $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>)
        set_tests_properties(agent_late_wrapper_restart PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME agent_mtls
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_mtls.sh
                         $<TARGET_FILE:peacock_agent>)
        set_tests_properties(agent_mtls PROPERTIES SKIP_RETURN_CODE 77)
        if(PEACOCK_BUILD_CENTRAL)
            add_test(NAME agent_events
                     COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_events.sh
                             $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>
                             $<TARGET_FILE:peacock_central>)
            set_tests_properties(agent_events PROPERTIES SKIP_RETURN_CODE 77)
            add_test(NAME agent_trust
                     COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_trust.sh
                             $<TARGET_FILE:peacock_central>)
            set_tests_properties(agent_trust PROPERTIES SKIP_RETURN_CODE 77)
        endif()
        if(PEACOCK_BUILD_CENTRAL AND PEACOCK_BUILD_DISPATCH)
            add_test(NAME central_runs
                     COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/central_runs.sh
                             $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>
                             $<TARGET_FILE:peacock_central> $<TARGET_FILE:peacock_dispatch>)
            set_tests_properties(central_runs PROPERTIES SKIP_RETURN_CODE 77)
        endif()
        if(PEACOCK_BUILD_CENTRAL AND PEACOCK_BUILD_DISPATCH)
            add_test(NAME central_fleet
                     COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/central_fleet.sh
                             $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_wrapper>
                             $<TARGET_FILE:peacock_central> $<TARGET_FILE:peacock_dispatch>)
            set_tests_properties(central_fleet PROPERTIES SKIP_RETURN_CODE 77)
        endif()
        if(PEACOCK_BUILD_DISPATCH)
            add_test(NAME dispatch_mtls
                     COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/dispatch_mtls.sh
                             $<TARGET_FILE:peacock_agent> $<TARGET_FILE:peacock_dispatch>)
            set_tests_properties(dispatch_mtls PROPERTIES SKIP_RETURN_CODE 77)
        endif()
    endif()
endif()
