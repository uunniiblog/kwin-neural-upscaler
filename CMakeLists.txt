cmake_minimum_required(VERSION 3.22)
project(kwin-neural-upscaler VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(ECM 6.0 REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)

option(BUILD_EFFECT "Build the KWin effect" ON)
option(BUILD_BENCH "Build the headless kupscale-bench tool" ON)

find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui DBus)
find_package(PkgConfig REQUIRED)
pkg_check_modules(EPOXY REQUIRED IMPORTED_TARGET epoxy)

set(KUP_DATADIR "${KDE_INSTALL_FULL_DATADIR}/kwin-neural-upscaler")
set(KUP_FRAME_HELPER "${KDE_INSTALL_FULL_LIBEXECDIR}/kwin-neural-upscaler-frame")

add_subdirectory(src/core)
if(BUILD_EFFECT)
    add_subdirectory(src/effect)
    add_subdirectory(src/frame)
    add_subdirectory(src/settings)
endif()
if(BUILD_BENCH)
    add_subdirectory(src/bench)
endif()

install(DIRECTORY models/ DESTINATION ${KDE_INSTALL_DATADIR}/kwin-neural-upscaler/models
        FILES_MATCHING PATTERN "*.vnm" PATTERN "*.txt")
# models for this machine only (not redistributable, ignored by git)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/models-private)
    install(DIRECTORY models-private/ DESTINATION ${KDE_INSTALL_DATADIR}/kwin-neural-upscaler/models
            FILES_MATCHING PATTERN "*.vnm")
endif()
install(PROGRAMS scripts/kupscale DESTINATION ${KDE_INSTALL_BINDIR})
