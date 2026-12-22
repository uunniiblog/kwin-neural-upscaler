add_executable(kupscale-bench main.cpp)
target_link_libraries(kupscale-bench PRIVATE kupcore Qt6::Gui)
install(TARGETS kupscale-bench DESTINATION ${KDE_INSTALL_BINDIR})
