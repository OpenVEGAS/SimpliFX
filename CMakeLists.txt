cmake_minimum_required(VERSION 3.25)
project(SimpliFX VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 6.12.1 REQUIRED COMPONENTS Widgets Multimedia Concurrent OpenGL)

if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(SIMPLIFX_FFMPEG_ROOT "" CACHE PATH "Target-compiled FFmpeg prefix for Android/iOS")
    if(NOT SIMPLIFX_FFMPEG_ROOT)
        message(FATAL_ERROR "Set SIMPLIFX_FFMPEG_ROOT to a target-compiled FFmpeg prefix for Android/iOS")
    endif()
    find_path(SIMPLIFX_FFMPEG_INCLUDE_DIR libavformat/avformat.h
        PATHS "${SIMPLIFX_FFMPEG_ROOT}/include" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
    set(SIMPLIFX_FFMPEG_LIBRARIES)
    foreach(component avformat avcodec swscale swresample avutil)
        find_library(SIMPLIFX_FFMPEG_${component}_LIBRARY NAMES ${component}
            PATHS "${SIMPLIFX_FFMPEG_ROOT}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
        list(APPEND SIMPLIFX_FFMPEG_LIBRARIES "${SIMPLIFX_FFMPEG_${component}_LIBRARY}")
    endforeach()
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
        libavformat libavcodec libavutil libswscale libswresample)
    set(SIMPLIFX_FFMPEG_LIBRARIES PkgConfig::FFMPEG)
endif()

add_subdirectory(libs/signalsmith-stretch)

qt_add_executable(SimpliFX
    src/main.cpp
    src/media_engine.cpp
    src/media_engine.h
    src/gpu_effects.cpp
    src/gpu_effects.h
    resources.qrc
)

if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set_source_files_properties(icon.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(SimpliFX PRIVATE icon.icns)
    set_target_properties(SimpliFX PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_ICON_FILE icon.icns
    )
endif()

if(ANDROID)
    set_target_properties(SimpliFX PROPERTIES
        QT_ANDROID_PACKAGE_NAME "org.simplifx.editor"
        QT_ANDROID_APP_NAME "SimpliFX"
        QT_ANDROID_APP_ICON "@drawable/ic_launcher"
        QT_ANDROID_PACKAGE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/android"
    )
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(ios_asset_catalog "${CMAKE_CURRENT_SOURCE_DIR}/ios/Assets.xcassets")
    target_sources(SimpliFX PRIVATE "${ios_asset_catalog}")
    set_source_files_properties("${ios_asset_catalog}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_target_properties(SimpliFX PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.simplifx.editor"
        MACOSX_BUNDLE_BUNDLE_NAME "SimpliFX"
        XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME "AppIcon"
    )
endif()

target_link_libraries(SimpliFX PRIVATE Qt6::Widgets Qt6::Multimedia Qt6::Concurrent Qt6::OpenGL ${SIMPLIFX_FFMPEG_LIBRARIES} signalsmith-stretch)
if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    target_include_directories(SimpliFX PRIVATE "${SIMPLIFX_FFMPEG_INCLUDE_DIR}")
endif()
target_compile_definitions(SimpliFX PRIVATE QT_NO_CAST_FROM_ASCII QT_NO_CAST_TO_ASCII)

include(GNUInstallDirs)
if(NOT ANDROID)
    install(TARGETS SimpliFX
        BUNDLE DESTINATION .
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )

    set(CPACK_PACKAGE_NAME "SimpliFX")
    set(CPACK_PACKAGE_VENDOR "SimpliFX Contributors")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "A simple video editor")
    set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
    set(CPACK_PACKAGE_CONTACT "SimpliFX contributors")
    set(CPACK_RPM_PACKAGE_LICENSE "MIT")
    include(CPack)
endif()

