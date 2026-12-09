cmake_minimum_required(VERSION 3.25)
cmake_policy(VERSION 3.25)
set(CMAKE_CXX_STANDARD 20)

project(soupbincpp VERSION 1.0 DESCRIPTION "nasdaq_soup_bin_tcp" LANGUAGES CXX)

# e.g. -DSOUPBIN_SANITIZER=thread or -DSOUPBIN_SANITIZER=address,undefined
set(SOUPBIN_SANITIZER "" CACHE STRING "Comma separated list of sanitizers to build with")
if(SOUPBIN_SANITIZER)
    add_compile_options(-fsanitize=${SOUPBIN_SANITIZER} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${SOUPBIN_SANITIZER})
endif()

add_subdirectory( test )
