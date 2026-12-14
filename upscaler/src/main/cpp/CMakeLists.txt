cmake_minimum_required(VERSION 3.22.1)
project(upscaler LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(YOLOKIT_NATIVE "${CMAKE_CURRENT_SOURCE_DIR}/../../../../yolokit/src/main/cpp")
set(ncnn_DIR "${YOLOKIT_NATIVE}/ncnn/${ANDROID_ABI}/lib/cmake/ncnn")
find_package(ncnn REQUIRED)

add_library(yolokit_upscaler SHARED upscale.cpp "${YOLOKIT_NATIVE}/qnn_context.cpp")
target_include_directories(yolokit_upscaler PRIVATE "${YOLOKIT_NATIVE}")
set_source_files_properties(upscale.cpp "${YOLOKIT_NATIVE}/qnn_context.cpp"
    PROPERTIES COMPILE_OPTIONS "-fexceptions")

if(ANDROID_ABI STREQUAL "arm64-v8a" AND EXISTS "${QNN_SDK_ROOT}/include/QNN/QnnInterface.h")
    target_compile_definitions(yolokit_upscaler PRIVATE HAVE_QNN=1)
    target_include_directories(yolokit_upscaler PRIVATE "${QNN_SDK_ROOT}/include/QNN")
endif()

# ncnn is static in both modules. Keep its Vulkan state local to each library.
set(exports "${CMAKE_CURRENT_SOURCE_DIR}/upscaler.map")
target_compile_options(yolokit_upscaler PRIVATE -fvisibility=hidden -fvisibility-inlines-hidden)
target_link_options(yolokit_upscaler PRIVATE
    "-Wl,--version-script=${exports}" "-Wl,--no-undefined-version" "-Wl,-z,relro" "-Wl,-z,now")
set_property(TARGET yolokit_upscaler APPEND PROPERTY LINK_DEPENDS "${exports}")
target_link_libraries(yolokit_upscaler PRIVATE ncnn android jnigraphics log dl)
