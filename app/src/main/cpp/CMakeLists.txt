cmake_minimum_required(VERSION 3.22.1)
project(probe CXX)

# v45: vkbench.cpp is the only source left. The EGL/GLES probe and presentation pipeline of
# v1 to v44 is gone, so EGL and GLES are no longer linked.
add_library(probe SHARED vkbench.cpp)
target_link_libraries(probe log android vulkan)
