cmake_minimum_required(VERSION 3.5)
project(cpplayerfile VERSION 2.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Include standard GNU installation directories (automatically resolves Debian multiarch paths)
include(GNUInstallDirs)

# Option to toggle building a shared (.so / .dll) vs static (.a / .lib) library (Defaults to ON)
option(BUILD_SHARED_LIBS "Build libcpplayerfile as a shared library" ON)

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

# 2. Configure Platform-Specific Compression Backend & Target
if(WIN32)
    message(STATUS "libcpplayerfile: Using miniz backend for Windows")
    add_library(cpplayerfile
        layerfile.cpp
        miniz.c
    )
else()
    message(STATUS "libcpplayerfile: Using system zlib backend for Linux/POSIX")
    find_package(ZLIB REQUIRED)
    add_library(cpplayerfile
        layerfile.cpp
    )
    target_link_libraries(cpplayerfile PUBLIC ZLIB::ZLIB)
endif()

# Set shared library version & SOVERSION (creates libcpplayerfile.so -> libcpplayerfile.so.2 -> libcpplayerfile.so.2.0.0)
set_target_properties(cpplayerfile PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    PUBLIC_HEADER "layerfile.hpp"
)

target_include_directories(cpplayerfile PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    ${JSONCPP_INCLUDE_DIRS}
)

if(JSONCPP_TARGET)
    target_link_libraries(cpplayerfile PUBLIC ${JSONCPP_TARGET})
else()
    target_link_libraries(cpplayerfile PUBLIC ${JSONCPP_LIBRARIES})
endif()

# 3. Installation Rules (Debian / Linux Standard Paths)
install(TARGETS cpplayerfile
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
