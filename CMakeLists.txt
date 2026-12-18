# Allows global toolchain to be set using GLOBAL_TOOLCHAIN env
# Note: needs to happen before project is set
if(DEFINED ENV{GLOBAL_TOOLCHAIN})
    message("Set toolchain $ENV{GLOBAL_TOOLCHAIN}")
    set(CMAKE_TOOLCHAIN_FILE $ENV{GLOBAL_TOOLCHAIN})
endif()

cmake_minimum_required(VERSION 3.10 FATAL_ERROR)
project(NukeCGDenoiser)

set(CMAKE_MODULE_PATH "CMake;${CMAKE_MODULE_PATH};${CMAKE_SOURCE_DIR}/cmake/Modules")
set(CMAKE_POSITION_INDEPENDENT_CODE TRUE)

find_package(Nuke REQUIRED)
find_package(OpenImageDenoise REQUIRED)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

function(add_plugin PLUGIN_NAME)
    add_nuke_plugin(${PLUGIN_NAME} ${ARGN})
    target_compile_definitions(${PLUGIN_NAME} PRIVATE FN_PLUGIN)
    target_link_libraries(${PLUGIN_NAME} PUBLIC OpenImageDenoise::OpenImageDenoise)
    if(APPLE)
        # OIDN dylibs are staged next to the plugin in oidn/lib. libtbb is not
        # staged: OIDN resolves @rpath/libtbb.12.dylib to Nuke's own copy.
        set_target_properties(${PLUGIN_NAME} PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "@loader_path/oidn/lib")
    endif()
endfunction()

add_plugin(Denoiser
    src/denoiser.cpp
    src/denoiser_oidn.cpp
    src/denoiser_optix.cpp
    src/core/aov_patterns.cpp
    src/core/channel_io.cpp
    src/core/stage_timer.cpp
    src/core/idle_timer.cpp
    src/core/oidn_session.cpp
    src/core/oidn_device.cpp
    src/core/temporal.cpp
)
target_include_directories(Denoiser PRIVATE ${CMAKE_SOURCE_DIR}/src)

# OptiX device (Windows). Headers only: the denoiser ships in the NVIDIA driver and
# nvcuda.dll is loaded at run time. OPTIX_ROOT = an OptiX SDK or a checkout of
# github.com/NVIDIA/optix-dev; CUDA_HEADERS_ROOT = any folder with include/cuda.h
# (a CUDA toolkit, or the nvidia-cuda-runtime-cu12 wheel). Missing = no OptiX device.
if(WIN32)
    find_path(OPTIX_INCLUDE_DIR optix.h
        HINTS ${OPTIX_ROOT} ENV OPTIX_ROOT ENV OptiX_INSTALL_DIR PATH_SUFFIXES include)
    find_path(CUDA_DRIVER_INCLUDE_DIR cuda.h
        HINTS ${CUDA_HEADERS_ROOT} ENV CUDA_HEADERS_ROOT ENV CUDA_PATH PATH_SUFFIXES include)
    if(OPTIX_INCLUDE_DIR AND CUDA_DRIVER_INCLUDE_DIR)
        message(STATUS "OptiX device: on (${OPTIX_INCLUDE_DIR})")
        target_sources(Denoiser PRIVATE
            src/core/cuda_driver.cpp
            src/core/optix_context.cpp
            src/core/optix_denoiser.cpp
            src/core/optix_session.cpp
            src/core/pinned_memory.cpp)
        target_include_directories(Denoiser PRIVATE ${OPTIX_INCLUDE_DIR} ${CUDA_DRIVER_INCLUDE_DIR})
        target_compile_definitions(Denoiser PRIVATE DENOISER_HAS_OPTIX)

        add_executable(optix_test EXCLUDE_FROM_ALL
            src/test/test_optix.cpp
            src/core/stage_timer.cpp
            src/core/idle_timer.cpp
            src/core/cuda_driver.cpp
            src/core/optix_context.cpp
            src/core/optix_denoiser.cpp
            src/core/optix_session.cpp
            src/core/pinned_memory.cpp)
        target_include_directories(optix_test PRIVATE ${OPTIX_INCLUDE_DIR} ${CUDA_DRIVER_INCLUDE_DIR})
        set_target_properties(optix_test PROPERTIES CXX_STANDARD 17)
        target_compile_definitions(optix_test PRIVATE NOMINMAX)
    else()
        message(STATUS "OptiX device: off (set OPTIX_ROOT and CUDA_HEADERS_ROOT)")
    endif()
endif()

# The temporal core has no Nuke or OIDN dependency, so its tests run standalone.
add_executable(temporal_test EXCLUDE_FROM_ALL
    src/test/test_temporal.cpp
    src/core/temporal.cpp
)
target_include_directories(temporal_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
set_target_properties(temporal_test PROPERTIES CXX_STANDARD 17)