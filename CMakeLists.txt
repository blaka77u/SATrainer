cmake_minimum_required(VERSION 3.18)
project(SATrainer CXX)
set(CMAKE_CXX_STANDARD 17)

set(IMGUI imgui)
add_library(SATrainer SHARED
  main.cpp
  ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp
  ${IMGUI}/imgui_widgets.cpp ${IMGUI}/backends/imgui_impl_opengl3.cpp)

target_include_directories(SATrainer PRIVATE ${IMGUI} ${IMGUI}/backends aml aml/include)
target_compile_definitions(SATrainer PRIVATE IMGUI_IMPL_OPENGL_ES3)
target_compile_options(SATrainer PRIVATE -O2 -fvisibility=hidden -w)
target_link_libraries(SATrainer log EGL GLESv3)

file(GLOB AML_SRC ${CMAKE_SOURCE_DIR}/aml/mod/*.cpp)
target_sources(SATrainer PRIVATE ${AML_SRC})
