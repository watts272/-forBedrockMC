cmake_minimum_required(VERSION 3.18)
project(shader_host CXX)

set(CMAKE_CXX_STANDARD 17)

add_library(shader_host SHARED shader_host.cpp)
target_link_libraries(shader_host EGL GLESv3 log)
