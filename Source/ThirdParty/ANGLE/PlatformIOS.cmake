include(PlatformCocoa.cmake)

find_library(QUARTZCORE_LIBRARY QuartzCore)

list(REMOVE_ITEM ANGLE_SOURCES
    src/common/gl/cgl/FunctionsCGL.cpp
    src/common/gl/cgl/FunctionsCGL.h
    src/common/system_utils_mac.cpp
)

list(APPEND ANGLE_SOURCES
    src/common/system_utils_ios.cpp
)

list(APPEND ANGLE_SOURCES
    ${libangle_gpu_info_util_ios_sources}
    src/libANGLE/renderer/driver_utils_ios.mm
)

list(APPEND ANGLEGLESv2_LIBRARIES
    ${QUARTZCORE_LIBRARY}
)

if (WEBKIT_IOS6)
    list(REMOVE_ITEM ANGLE_SOURCES ${metal_backend_sources} ${angle_translator_lib_msl_sources})
    list(REMOVE_ITEM ANGLE_DEFINITIONS ANGLE_ENABLE_METAL)

    list(APPEND ANGLE_SOURCES ${gl_backend_sources})
    list(APPEND ANGLE_DEFINITIONS ANGLE_ENABLE_OPENGL ANGLE_ENABLE_EAGL)

    find_library(OPENGLES_FRAMEWORK OpenGLES)
    list(APPEND ANGLEGLESv2_LIBRARIES ${OPENGLES_FRAMEWORK})
endif ()
