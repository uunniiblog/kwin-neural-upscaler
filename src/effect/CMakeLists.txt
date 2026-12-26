find_package(KWin REQUIRED)
find_package(KDecoration3 REQUIRED) # comes with KWin's development files
find_package(KF6 6.0 REQUIRED COMPONENTS Config GlobalAccel CoreAddons)
find_package(Qt6 REQUIRED COMPONENTS Widgets)

# installed below, not by the macro
set(KCOREADDONS_INTERNAL_SKIP_PLUGIN_INSTALLATION ON)
kcoreaddons_add_plugin(kwin_neural_upscaler INSTALL_NAMESPACE "kwin/effects/plugins")
unset(KCOREADDONS_INTERNAL_SKIP_PLUGIN_INSTALLATION)
# a folder per build, so that a new one can be loaded without restarting KWin
set_target_properties(kwin_neural_upscaler PROPERTIES BUILD_WITH_INSTALL_RPATH ON)
install(CODE "set(KUP_PLUGIN \"$<TARGET_FILE:kwin_neural_upscaler>\")
set(KUP_BUILDS_DIR \"${KDE_INSTALL_LIBDIR}/kwin-neural-upscaler\")
set(KUP_PLUGIN_DIR \"${KDE_INSTALL_PLUGINDIR}/kwin/effects/plugins\")")
install(SCRIPT ${PROJECT_SOURCE_DIR}/cmake/InstallPlugin.cmake)
# GCC marks inline variables "unique": glibc then shares them between the old
# and the new build in memory, and the new one would run with old values
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-fno-gnu-unique KUP_HAS_NO_GNU_UNIQUE)
target_sources(kwin_neural_upscaler PRIVATE
    main.cpp
    neuralupscaler.cpp
    target.cpp
    inputrouter.cpp
    overlaywindow.cpp
    frame.cpp
    frameimage.cpp
    modelregistry.cpp
    log.cpp
    screenshot.cpp
    usage.cpp
)
# Rebuild the embedded plugin metadata (name, description) when it changes:
# automoc knows neither KWin's factory macro nor the file name inside it.
set_property(TARGET kwin_neural_upscaler APPEND PROPERTY AUTOMOC_MACRO_NAMES KWIN_EFFECT_FACTORY_SUPPORTED)
set_property(TARGET kwin_neural_upscaler APPEND PROPERTY AUTOMOC_DEPEND_FILTERS
    "KWIN_EFFECT_FACTORY" "\"([^\"]+\\.json)\"")
# ... and compile main.cpp again in the same build, not only in the next one
set_source_files_properties(main.cpp PROPERTIES OBJECT_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/metadata.json)
target_compile_definitions(kwin_neural_upscaler PRIVATE KUP_DATADIR="${KUP_DATADIR}" KUP_FRAME_HELPER="${KUP_FRAME_HELPER}")
target_link_libraries(kwin_neural_upscaler PRIVATE
    kupcore
    KWin::kwin
    KDecoration3::KDecoration
    KF6::ConfigCore
    KF6::GlobalAccel
    Qt6::DBus
    Qt6::Gui
    Qt6::Widgets
)
if(KUP_HAS_NO_GNU_UNIQUE)
    target_compile_options(kwin_neural_upscaler PRIVATE -fno-gnu-unique)
endif()
