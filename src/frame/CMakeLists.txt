add_executable(kwin-neural-upscaler-frame main.cpp)
target_link_libraries(kwin-neural-upscaler-frame PRIVATE Qt6::Gui)
install(TARGETS kwin-neural-upscaler-frame DESTINATION ${KDE_INSTALL_LIBEXECDIR})
