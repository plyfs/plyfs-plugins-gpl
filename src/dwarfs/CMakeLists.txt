cmake_minimum_required(VERSION 3.28)
project(plyfs_dwarfs_reader LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    message(FATAL_ERROR "The release reader requires MSVC x64")
endif()

find_package(dwarfs 0.15.6 EXACT CONFIG REQUIRED)

add_library(plyfs_dwarfs_reader SHARED wrap_dwarfs.cpp)
set_target_properties(plyfs_dwarfs_reader PROPERTIES
    OUTPUT_NAME dwarfs
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)
target_compile_definitions(plyfs_dwarfs_reader PRIVATE NOMINMAX)
target_link_libraries(plyfs_dwarfs_reader PRIVATE dwarfs::dwarfs_reader)
