
find_package(GTest CONFIG QUIET)

include(FetchContent)

if (GTest_FOUND)
    message(STATUS "GTest found: ${GTest_VERSION}")
else()
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.17.0
    )
    if (WIN32)
        # For Windows: Prevent overriding the parent project's compiler/linker on Windows
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    endif()
    FetchContent_MakeAvailable(googletest)
endif()

set(SLICK_LOGGER_MIN_VERSION 2.4.1)

find_package(slick-logger ${SLICK_LOGGER_MIN_VERSION} CONFIG QUIET)
if (NOT slick-logger_FOUND)
    message(STATUS "Fetching slick-logger...")
    set(BUILD_SLICK_LOGGER_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_LOGGER_TESTING OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_LOGGER_BENCHMARKS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-logger
        GIT_REPOSITORY https://github.com/SlickQuant/slick-logger.git
        GIT_TAG v${SLICK_LOGGER_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-logger)
endif()

include(GoogleTest)

add_executable(coinbase_advance_tests rest_api_tests.cpp websocket_tests.cpp rest_awaitable_tests.cpp timestamp_parsing_tests.cpp query_params_tests.cpp product_cache_tests.cpp rest_session_tests.cpp)
# src/ for the transport-level tests of the internal session pool
target_include_directories(coinbase_advance_tests PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
# OpenSSL for the loopback HTTPS server's test certificate
target_link_libraries(coinbase_advance_tests PRIVATE coinbase-advanced-cpp slick::net slick::logger OpenSSL::SSL OpenSSL::Crypto GTest::gtest_main)
if(MSVC)
    target_compile_options(coinbase_advance_tests PRIVATE /bigobj)
endif()

# Discover tests with increased timeout
gtest_discover_tests(coinbase_advance_tests DISCOVERY_TIMEOUT 30)

# Set test properties
set_target_properties(coinbase_advance_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests
)

# Process-level: exits with a request in flight after another HttpSession started slick-net first
add_executable(transport_exit_order_test transport_exit_order_test.cpp)
target_include_directories(transport_exit_order_test PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(transport_exit_order_test PRIVATE coinbase-advanced-cpp slick::net OpenSSL::SSL OpenSSL::Crypto)
if(MSVC)
    target_compile_options(transport_exit_order_test PRIVATE /bigobj)
endif()
set_target_properties(transport_exit_order_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
add_test(NAME RestSession.ExitWithRequestInFlight COMMAND transport_exit_order_test)
set_tests_properties(RestSession.ExitWithRequestInFlight PROPERTIES TIMEOUT 30)
