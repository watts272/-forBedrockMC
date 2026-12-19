cmake_minimum_required(VERSION 3.18)
project(shader_host CXX)

set(CMAKE_CXX_STANDARD 17)

# 把 Dobby 放到 ./dobby 目录（含 dobby.h 和 libdobby.a / 源码），按你的实际路径改
add_subdirectory(dobby EXCLUDE_FROM_ALL)

add_library(shader_host SHARED shader_host.cpp)
target_include_directories(shader_host PRIVATE dobby/include)
target_link_libraries(shader_host dobby EGL GLESv3 log)
