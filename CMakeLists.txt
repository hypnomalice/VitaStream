# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain file")
endif()

project(VitaStream VERSION 1.0.0 LANGUAGES C)

if(NOT VITA)
    message(FATAL_ERROR "VitaStream requires the PS Vita (VitaSDK) toolchain")
endif()

add_library(VitaStream STATIC
    src/vstr_lz4.c
    src/vstr_vfs.c
    src/vstr_async.c
    src/vstr_cache.c
)
add_library(VitaStream::VitaStream ALIAS VitaStream)

set_target_properties(VitaStream PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(VitaStream
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_options(VitaStream PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    -ffunction-sections -fdata-sections
    -mcpu=cortex-a9 -mfpu=neon
)

target_link_libraries(VitaStream PUBLIC
    SceKernelThreadMgr_stub
    SceLibKernel_stub
    SceSysmem_stub
    SceIofilemgr_stub
    m
)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS VitaStream
    EXPORT VitaStreamTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/vitastream DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT VitaStreamTargets
    FILE VitaStreamTargets.cmake
    NAMESPACE VitaStream::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaStream
)
configure_package_config_file(
    cmake/VitaStreamConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/VitaStreamConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaStream
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VitaStreamConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VitaStreamConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/VitaStreamConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaStream
)
configure_file(
    cmake/vitastream.pc.in
    "${CMAKE_CURRENT_BINARY_DIR}/vitastream.pc"
    @ONLY
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/vitastream.pc"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)
