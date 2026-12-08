cmake_minimum_required(VERSION 3.22.1)
project(outlast LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(DEFINED ANDROID_ABI AND NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "outlast targets arm64-v8a only (got ${ANDROID_ABI})")
endif()

# Placeholder library target (lifter C++ and platform shims added in later phases).
add_library(outlast SHARED)

find_library(VULKAN_LIB vulkan REQUIRED)
find_library(ANDROID_LIB android REQUIRED)
find_library(LOG_LIB log REQUIRED)

target_link_libraries(outlast PRIVATE
    ${VULKAN_LIB}
    ${ANDROID_LIB}
    ${LOG_LIB}
)
