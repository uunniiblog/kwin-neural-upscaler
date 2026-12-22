add_library(kupcore STATIC
    model.cpp
    glutil.cpp
    convnet.cpp
    upscaler.cpp
    source.cpp
    changes.cpp
)
target_include_directories(kupcore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(kupcore PUBLIC Qt6::Core Qt6::Gui PkgConfig::EPOXY)
