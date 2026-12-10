cmake_minimum_required(VERSION 3.25)

project(soupbincpp
    VERSION 1.0
    DESCRIPTION "A SoupBinTCP 4.0 client and server library"
    LANGUAGES CXX)

option(SOUPBIN_BUILD_TESTS "Build the unit tests" ${PROJECT_IS_TOP_LEVEL})
option(SOUPBIN_BUILD_EXAMPLES "Build the examples" ${PROJECT_IS_TOP_LEVEL})
option(SOUPBIN_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
# e.g. -DSOUPBIN_SANITIZER=thread or -DSOUPBIN_SANITIZER=address,undefined
set(SOUPBIN_SANITIZER "" CACHE STRING "Comma separated list of sanitizers to build with")

if(SOUPBIN_SANITIZER)
    # applied to everything, so that tests and dependencies are instrumented too
    add_compile_options(-fsanitize=${SOUPBIN_SANITIZER} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${SOUPBIN_SANITIZER})
    # gcc warns that tsan can't model the atomic_thread_fence inside Boost.Asio's std_fenced_block
    if(SOUPBIN_SANITIZER MATCHES "thread" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        add_compile_options(-Wno-tsan)
    endif()
endif()

find_package(Boost 1.83 CONFIG REQUIRED COMPONENTS headers)
find_package(Threads REQUIRED)

# warnings for this project's own targets only, never passed on to users of the library
add_library(soupbin_warnings INTERFACE)
if(MSVC)
    target_compile_options(soupbin_warnings INTERFACE /W4 $<$<BOOL:${SOUPBIN_WARNINGS_AS_ERRORS}>:/WX>)
else()
    target_compile_options(soupbin_warnings INTERFACE -Wall -Wextra -Wpedantic
        $<$<BOOL:${SOUPBIN_WARNINGS_AS_ERRORS}>:-Werror>)
endif()

add_library(soupbincpp
    src/soup_bin_connection.cpp
    src/soup_bin_timer.cpp
)
add_library(soupbincpp::soupbincpp ALIAS soupbincpp)

target_include_directories(soupbincpp PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_compile_features(soupbincpp PUBLIC cxx_std_17)
target_link_libraries(soupbincpp
    PUBLIC
        Boost::headers
        Threads::Threads
    PRIVATE
        $<BUILD_INTERFACE:soupbin_warnings>
)

if(SOUPBIN_BUILD_TESTS)
    enable_testing()
    add_subdirectory(test)
endif()

if(SOUPBIN_BUILD_EXAMPLES)
    add_executable(soupbin_quickstart examples/quickstart.cpp)
    target_link_libraries(soupbin_quickstart PRIVATE soupbincpp::soupbincpp soupbin_warnings)
    if(SOUPBIN_BUILD_TESTS)
        add_test(NAME quickstart COMMAND soupbin_quickstart)
        set_tests_properties(quickstart PROPERTIES TIMEOUT 10)
    endif()
endif()
