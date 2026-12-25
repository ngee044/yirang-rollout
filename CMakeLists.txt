cmake_minimum_required(VERSION 3.21)

set(PROGRAM_NAME "yirang-rollout")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED TRUE)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/out")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

project(${PROGRAM_NAME} VERSION 0.1.0 LANGUAGES CXX)
set(YIRANG_VERSION "${PROJECT_VERSION}")

if (MSVC AND VCPKG_TARGET_TRIPLET MATCHES "-static$")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(BUILD_TESTS "Build unit tests (gtest)" ON)

if (WIN32)
    add_compile_definitions(
        _WIN32_WINNT=0x0A00
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
endif()

if (MSVC)
    add_compile_options(/utf-8 /MP /W3 /permissive-)
else()
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
    set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -D_DEBUG")
endif()

if (UNIX AND NOT APPLE)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

find_package(Threads REQUIRED)

set(BUILD_DATABASE_LIB OFF CACHE BOOL "Build database library")
set(BUILD_NETWORK_LIB OFF CACHE BOOL "Build network library")
set(BUILD_REDIS_LIB OFF CACHE BOOL "Build redis library")
set(BUILD_RABBIT_MQ_LIB OFF CACHE BOOL "Build rabbitmq library")
set(BUILD_KAFKA_LIB OFF CACHE BOOL "Build kafka library")
set(BUILD_SAMPLES OFF CACHE BOOL "Build samples")

set(BUILD_AWS_LIB ON CACHE BOOL "Build aws library" FORCE)
add_subdirectory(.cpptoolkit)
include(scripts/CppToolkitCompat.cmake)

add_subdirectory(RolloutKit)
add_subdirectory(YirangAgent)
add_subdirectory(DeployCLI)

if (BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if (MINGW AND VCPKG_TARGET_TRIPLET MATCHES "-static$")
    target_link_options(YirangAgent PRIVATE -static)
    target_link_options(DeployCLI PRIVATE -static)
endif()

include(packaging/Notices.cmake)
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR WIN32)
    include(packaging/Agent.cmake)
endif()

if (WIN32)
    set(application_manifest "${CMAKE_CURRENT_SOURCE_DIR}/scripts/utf8.manifest")
    if (MINGW)
        enable_language(RC)
        file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/utf8.rc" CONTENT "1 24 \"${application_manifest}\"\n")
        set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/utf8.rc" PROPERTIES OBJECT_DEPENDS "${application_manifest}")
        set(application_manifest "${CMAKE_CURRENT_BINARY_DIR}/utf8.rc")
    endif()
    foreach(app IN ITEMS DeployCLI YirangAgent ProcessFixture ${PROGRAM_NAME}Test)
        if (TARGET ${app})
            target_sources(${app} PRIVATE "${application_manifest}")
        endif()
    endforeach()
endif()
