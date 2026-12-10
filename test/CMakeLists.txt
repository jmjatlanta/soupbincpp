include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    DOWNLOAD_EXTRACT_TIMESTAMP ON
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

add_executable(soupbin_tests
    soupbin_server_tests.cpp
    soupbin_tests.cpp
)

target_link_libraries(soupbin_tests
    PRIVATE
        soupbincpp::soupbincpp
        soupbin_warnings
        GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(soupbin_tests)
