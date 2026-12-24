# ANGLE as the helper uses it: OpenGL ES 3.0 and EGL on Metal, in one library (docs/MAC-RUNNER.md 4.3).
# The source is WebKit's copy of ANGLE, which has ANGLE's file lists as CMake files; this is what
# WebKit's own CMakeLists.txt does with them, without the rest of WebKit's build.
#
#   cmake -G Ninja -DANGLE_SOURCE=<Source/ThirdParty/ANGLE> <this directory>
cmake_minimum_required(VERSION 3.22)
project(angle C CXX OBJCXX)

set(ANGLE_SOURCE "" CACHE PATH "WebKit's Source/ThirdParty/ANGLE")
if (NOT EXISTS "${ANGLE_SOURCE}/GLESv2.cmake")
    message(FATAL_ERROR "ANGLE_SOURCE is not WebKit's copy of ANGLE: '${ANGLE_SOURCE}'")
endif ()

# What the lists ask.
set(is_apple TRUE)
set(is_mac TRUE)
include("${ANGLE_SOURCE}/Compiler.cmake")
include("${ANGLE_SOURCE}/GLESv2.cmake")
include("${ANGLE_SOURCE}/Metal.cmake")

set(sources
    ${libangle_common_sources}
    ${libangle_common_shader_state_sources}
    ${angle_preprocessor_sources}
    ${angle_translator_glsl_base_sources}
    ${angle_translator_essl_sources}
    ${angle_translator_essl_symbol_table_sources}
    ${angle_translator_glsl_and_vulkan_base_sources}
    ${angle_translator_glsl_sources}
    ${angle_translator_glsl_apple_sources}
    ${angle_translator_sources}
    ${angle_translator_lib_msl_sources}
    ${metal_backend_sources}
    ${libangle_mac_sources}
    ${libangle_gpu_info_util_sources}
    ${libangle_gpu_info_util_mac_sources}
    ${libangle_sources}
    ${libangle_image_util_sources}
    ${xxhash_sources}
    ${libglesv2_entry_point_sources}
    ${libglesv2_sources}
    ${libegl_sources}
    src/common/angle_version_info.cpp
    src/libANGLE/capture/FrameCapture_mock.cpp
    src/libANGLE/capture/serialize_mock.cpp
    third_party/zlib/google/compression_utils_portable.cc
)
list(FILTER sources INCLUDE REGEX "\\.(c|cc|cpp|mm)$")
list(REMOVE_DUPLICATES sources)
list(TRANSFORM sources PREPEND "${ANGLE_SOURCE}/")

add_library(angle SHARED ${sources})
target_include_directories(angle PRIVATE
    "${ANGLE_SOURCE}/WebKit"
    "${ANGLE_SOURCE}/include"
    "${ANGLE_SOURCE}/include/KHR"
    "${ANGLE_SOURCE}/src"
    "${ANGLE_SOURCE}/src/common/base"
    "${ANGLE_SOURCE}/src/common/third_party/xxhash"
    "${ANGLE_SOURCE}/third_party/zlib/google"
)
# The prototypes carry the visibility of the functions that are to be found in the library; ANGLE's
# headers give them one for Android alone. Metal's shaders are compiled from their source when a display
# is opened: Apple's compiler for them comes with Xcode only. The two locks are ANGLE's own default,
# which WebKit does without: QEMU's thread draws and virglrenderer's waits for fences, in contexts that
# share. A command buffer that Metal ends with an error, because of a program that hung the GPU, takes no
# context with it: ANGLE would otherwise refuse every fence and every context from then on. ANGLE asks
# whether that switch is ANGLE_ENABLED and defines that word nowhere, so any value but ours means yes.
set(found "__attribute__((visibility(\"default\")))")
target_compile_definitions(angle PRIVATE
    "EGLAPI=${found}"
    "GL_API=${found}"
    "GL_APICALL=${found}"
    ANGLE_ENABLE_SHARE_CONTEXT_LOCK=1
    ANGLE_ENABLE_CONTEXT_MUTEX=1
    ANGLE_DISABLED=0
    ANGLE_ENABLED=1
    ANGLE_METAL_LOSE_CONTEXT_ON_ERROR=ANGLE_DISABLED
    ANGLE_ENABLE_ESSL
    ANGLE_ENABLE_GLSL
    ANGLE_ENABLE_METAL
    ANGLE_CAPTURE_ENABLED=0
    LIBANGLE_IMPLEMENTATION
    LIBGLESV2_IMPLEMENTATION
    GL_GLES_PROTOTYPES=1
    EGL_EGL_PROTOTYPES=1
    GL_GLEXT_PROTOTYPES
    EGL_EGLEXT_PROTOTYPES
    $<$<CONFIG:Release>:NDEBUG>
)
# As WebKit's Xcode project has them.
set_target_properties(angle PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    OBJCXX_STANDARD 23
    OBJCXX_STANDARD_REQUIRED ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    OBJCXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
# ANGLE's own warnings are not ours to read, but a call that macOS 15 does not have is an error here too;
# -w would silence that one as well.
target_compile_options(angle PRIVATE
    -Wno-everything
    -Werror=unguarded-availability
    $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fno-exceptions -fno-rtti>
    $<$<COMPILE_LANGUAGE:OBJCXX>:-fno-objc-arc -fobjc-weak -fobjc-exceptions -fobjc-call-cxx-cdtors>
)
target_link_libraries(angle PRIVATE
    "-framework CoreGraphics"
    "-framework Foundation"
    "-framework IOKit"
    "-framework IOSurface"
    "-framework Metal"
    "-framework QuartzCore"
    -lz
)
target_link_options(angle PRIVATE -Wl,-dead_strip)
install(TARGETS angle LIBRARY DESTINATION lib)
