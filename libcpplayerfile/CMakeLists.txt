cmake_minimum_required(VERSION 3.5)
project(layerfile VERSION 2.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 1. Locate JsonCpp
find_package(jsoncpp CONFIG QUIET)
if(TARGET JsonCpp::JsonCpp)
    set(JSONCPP_TARGET JsonCpp::JsonCpp)
elseif(TARGET jsoncpp_lib)
    set(JSONCPP_TARGET jsoncpp_lib)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(JSONCPP REQUIRED jsoncpp)
endif()

# 2. Configure Platform-Specific Compression Backend
if(WIN32)
    message(STATUS "Layerfile: Using miniz backend for Windows")
    add_library(layerfile STATIC
        layerfile.cpp
        miniz.c
    )
else()
    message(STATUS "Layerfile: Using system zlib backend for Linux/POSIX")
    find_package(ZLIB REQUIRED)
    add_library(layerfile STATIC
        layerfile.cpp
    )
    target_link_libraries(layerfile PUBLIC ZLIB::ZLIB)
endif()

target_include_directories(layerfile PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${JSONCPP_INCLUDE_DIRS}
)

if(JSONCPP_TARGET)
    target_link_libraries(layerfile PUBLIC ${JSONCPP_TARGET})
else()
    target_link_libraries(layerfile PUBLIC ${JSONCPP_LIBRARIES})
endif()

# 3. Example Executable
add_executable(layerfile_demo main.cpp)
target_link_libraries(layerfile_demo PRIVATE layerfile)
