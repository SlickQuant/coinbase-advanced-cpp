cmake_minimum_required(VERSION 3.21)

set(CMAKE_CXX_STANDARD 20)

project(coinbase-advanced-cpp
    VERSION 2.2.0
    LANGUAGES CXX)

option(BUILD_COINBASE_ADVANCED_TESTS "Build coinbase advanced tests" ${PROJECT_IS_TOP_LEVEL})
option(BUILD_COINBASE_ADVANCED_EXAMPLES "Build coinbas advanced examples" ${PROJECT_IS_TOP_LEVEL})

if (CMAKE_BUILD_TYPE MATCHES Debug)
    add_definitions(-DDEBUG)
endif()

if (CMAKE_BUILD_TYPE MATCHES Release)
    add_definitions(-DNDEBUG)
endif()

find_package(nlohmann_json CONFIG REQUIRED)
find_package(OpenSSL CONFIG REQUIRED)
find_package(jwt-cpp CONFIG REQUIRED)

# Minimum dependency versions. Each is used by find_package(), the FetchContent tag (upstream tags
# are v-prefixed) and - through cmake/coinbase-advanced-cppConfig.cmake.in - the installed package's
# find_dependency(), so the three cannot drift apart.
set(SLICK_QUEUE_MIN_VERSION 2.5.0)
set(SLICK_NET_MIN_VERSION 4.3.1)

if (BUILD_COINBASE_ADVANCED_TESTS)
    # slick-logger in tests can require a higher version of slick-queue than slick-net, so we fetch it if not found
    # It has to be declared before slick-net below: slick-net pulls stream-buffer-multiplexer,
    # which declares and populates slick-queue at its own pin, and FetchContent keeps only the
    # FIRST declaration of a name - so declaring it later (in tests/CMakeLists.txt, say) is
    # silently ignored and slick-logger fails to compile against an older queue. slick-net v4.3.1
    # (through stream-buffer-multiplexer v2.2.1) and slick-logger v2.4.1 both pin slick-queue v2.5.0,
    # so today this only keeps the three in step.
    find_package(slick-queue ${SLICK_QUEUE_MIN_VERSION} CONFIG QUIET)
    if (NOT slick-queue_FOUND)
        message(STATUS "fetching slick-queue...")
        include(FetchContent)
        set(BUILD_SLICK_QUEUE_TESTS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            slick-queue
            GIT_REPOSITORY
            https://github.com/SlickQuant/slick-queue.git
            GIT_TAG v${SLICK_QUEUE_MIN_VERSION}
        )
    endif()
endif()

find_package(slick-net ${SLICK_NET_MIN_VERSION} CONFIG QUIET)
if (NOT slick-net_FOUND)
    message(STATUS "fetching slick-net...")
    include(FetchContent)
    set(BUILD_SLICK_NET_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_SLICK_NET_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        slick-net
        GIT_REPOSITORY https://github.com/SlickQuant/slick-net.git
        GIT_TAG v${SLICK_NET_MIN_VERSION}
    )
    FetchContent_MakeAvailable(slick-net)
else()
    message(STATUS "Found slick-net ${slick-net_VERSION}: ${slick-net_DIR}")
endif()

add_library(coinbase-advanced-cpp STATIC
    src/auth.cpp
    src/rest.cpp
    src/rest_awaitable.cpp
    src/session_pool.cpp
    src/websocket.cpp
    src/utils.cpp
    src/logging.cpp
)
add_library(slick::coinbase-advanced-cpp ALIAS coinbase-advanced-cpp)
target_include_directories(coinbase-advanced-cpp PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(coinbase-advanced-cpp PUBLIC slick::net jwt-cpp::jwt-cpp)

# PRIVATE precompiled headers for faster static library compilation
target_precompile_headers(coinbase-advanced-cpp PRIVATE
    <nlohmann/json.hpp>
    <string>
    <vector>
    <memory>
    <coroutine>
)

if (MSVC)
    add_definitions(-D_WIN32_WINNT=0x0A00)
    set(CMAKE_SUPPRESS_REGENERATION true)   # supress zero_check
    set_target_properties(coinbase-advanced-cpp PROPERTIES LINK_INCREMENTAL ON)
    target_compile_options(coinbase-advanced-cpp PRIVATE
        /MP
        /FS
        /bigobj
        /wd4101
        /W4
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:Release>:/GL>  # Whole program optimization
    )
    # Faster linking
    target_link_options(coinbase-advanced-cpp PRIVATE
        $<$<CONFIG:Debug>:/DEBUG:FASTLINK>
    )
else()
    target_compile_options(coinbase-advanced-cpp PRIVATE
        -Wall -Wextra -Wpedantic
        $<$<CONFIG:Release>:-O3>
    )
endif()

if (BUILD_COINBASE_ADVANCED_TESTS)
    message(STATUS "Building coinbase-advanced-cpp tests")
    enable_testing()
    add_subdirectory(tests)
else()
    message(STATUS "Skipping coinbase-advanced-cpp tests")
endif()

if (BUILD_COINBASE_ADVANCED_EXAMPLES)
    message(STATUS "Building coinbase-advanced-cpp examples")
    add_subdirectory(examples)
else()
    message(STATUS "Skipping coinbase-advanced-cpp examples")
endif()

# Installation rules
install(DIRECTORY include/ DESTINATION include)

# Install CMake package configuration files for vcpkg
install(TARGETS coinbase-advanced-cpp EXPORT coinbase-advanced-cppTargets)

install(EXPORT coinbase-advanced-cppTargets
    FILE coinbase-advanced-cppTargets.cmake
    NAMESPACE slick::
    DESTINATION lib/cmake/coinbase-advanced-cpp
)

include(CMakePackageConfigHelpers)

# Generate the config file
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/coinbase-advanced-cppConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/coinbase-advanced-cppConfig.cmake
    INSTALL_DESTINATION lib/cmake/coinbase-advanced-cpp
)

# Generate version file
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/coinbase-advanced-cppConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

# Install config files
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/coinbase-advanced-cppConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/coinbase-advanced-cppConfigVersion.cmake
    DESTINATION lib/cmake/coinbase-advanced-cpp
)

message(STATUS "${PROJECT_NAME}: ${PROJECT_VERSION}")
