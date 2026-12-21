cmake_minimum_required(VERSION 3.22.1)
project(vkbench LANGUAGES C CXX)

add_library(vkbench SHARED vkbench.cpp)

target_include_directories(vkbench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Vulkan REQUIRED)
target_link_libraries(vkbench PRIVATE Vulkan::Vulkan android log)
