find_package(Qt6 REQUIRED COMPONENTS Widgets DBus)
find_package(KF6 6.0 REQUIRED COMPONENTS Config CoreAddons WidgetsAddons XmlGui KIO DBusAddons WindowSystem)

add_executable(kwin-neural-upscaler-settings
    main.cpp
    settingsdialog.cpp
    ../effect/screenshot.cpp
)
target_include_directories(kwin-neural-upscaler-settings PRIVATE ../effect)
target_compile_definitions(kwin-neural-upscaler-settings PRIVATE KUP_VERSION="${PROJECT_VERSION}")
target_link_libraries(kwin-neural-upscaler-settings PRIVATE
    Qt6::Widgets
    Qt6::DBus
    KF6::ConfigCore
    KF6::CoreAddons
    KF6::WidgetsAddons
    KF6::XmlGui
    KF6::KIOWidgets
    KF6::DBusAddons
    KF6::WindowSystem
)
install(TARGETS kwin-neural-upscaler-settings DESTINATION ${KDE_INSTALL_BINDIR})
install(FILES kwin-neural-upscaler-settings.desktop DESTINATION ${KDE_INSTALL_APPDIR})
