cmake_minimum_required(VERSION 3.22.1)
project(videocalls_blur LANGUAGES CXX)

add_library(videocalls_blur SHARED camera_segmentation.cpp)
target_compile_features(videocalls_blur PRIVATE cxx_std_17)
target_compile_options(videocalls_blur PRIVATE -Wall -Wextra)
target_link_libraries(videocalls_blur PRIVATE EGL GLESv3 dl)
