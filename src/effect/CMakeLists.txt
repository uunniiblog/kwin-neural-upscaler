find_package(KWin REQUIRED)
find_package(KF6 6.0 REQUIRED COMPONENTS Config GlobalAccel CoreAddons)
find_package(Qt6 REQUIRED COMPONENTS Widgets)

kcoreaddons_add_plugin(kwin_neural_upscaler INSTALL_NAMESPACE "kwin/effects/plugins")
target_sources(kwin_neural_upscaler PRIVATE
    main.cpp
    neuralupscaler.cpp
    target.cpp
    inputrouter.cpp
    overlaywindow.cpp
    frame.cpp
    modelregistry.cpp
    log.cpp
    screenshot.cpp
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
    KF6::ConfigCore
    KF6::GlobalAccel
    Qt6::DBus
    Qt6::Gui
    Qt6::Widgets
)
