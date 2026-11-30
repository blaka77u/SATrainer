cmake_minimum_required(VERSION 3.18)
project(SATrainer C CXX)
set(CMAKE_CXX_STANDARD 17)
file(GLOB A64_SRC a64/*.cpp)
add_library(SATrainer SHARED main.cpp ${A64_SRC}
  imgui/imgui.cpp imgui/imgui_draw.cpp imgui/imgui_tables.cpp imgui/imgui_widgets.cpp
  imgui/backends/imgui_impl_opengl3.cpp)
target_include_directories(SATrainer PRIVATE imgui imgui/backends a64)
target_compile_definitions(SATrainer PRIVATE IMGUI_IMPL_OPENGL_ES3)
target_compile_options(SATrainer PRIVATE -O2 -w)
target_link_options(SATrainer PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(SATrainer log EGL GLESv3 dl)
