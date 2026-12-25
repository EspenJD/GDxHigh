cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if ("${CMAKE_SYSTEM_NAME}" STREQUAL "iOS" OR IOS)
    set(CMAKE_OSX_ARCHITECTURES "arm64")
else()
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64")
endif()
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

project(ExtraHighQuality VERSION 1.0.0)

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS src/*.cpp)
add_library(${PROJECT_NAME} SHARED ${SOURCES})

target_include_directories(${PROJECT_NAME} PUBLIC include)
target_include_directories(${PROJECT_NAME} PRIVATE src)

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Unable to find Geode SDK! Please define GEODE_SDK environment variable to point to Geode")
else()
    message(STATUS "Found Geode: $ENV{GEODE_SDK}")
endif()

set(FMT_MODULE OFF CACHE BOOL "Disable fmt C++ module target for clang-cl compatibility" FORCE)
add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

# PNG decompression (src/image). Only the zlib decompressor is needed, linked statically.
CPMAddPackage(
    NAME libdeflate
    GITHUB_REPOSITORY ebiggers/libdeflate
    GIT_TAG v1.25
    OPTIONS
        "LIBDEFLATE_BUILD_SHARED_LIB OFF"
        "LIBDEFLATE_BUILD_GZIP OFF"
        "LIBDEFLATE_COMPRESSION_SUPPORT OFF"
        "LIBDEFLATE_GZIP_SUPPORT OFF"
    EXCLUDE_FROM_ALL YES
)
target_link_libraries(${PROJECT_NAME} libdeflate_static)

if (WIN32)
    target_link_libraries(${PROJECT_NAME} winhttp bcrypt)
endif()

setup_geode_mod(${PROJECT_NAME})
