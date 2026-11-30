cmake_minimum_required(VERSION 3.24)
project(SimpliFX VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 6.11.2 REQUIRED COMPONENTS Widgets Multimedia Concurrent OpenGL)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavformat
    libavcodec
    libavutil
    libswscale
    libswresample
)

add_subdirectory(libs/signalsmith-stretch)

add_executable(SimpliFX
    src/main.cpp
    src/media_engine.cpp
    src/media_engine.h
    src/gpu_effects.cpp
    src/gpu_effects.h
    resources.qrc
)

if(APPLE)
    set_source_files_properties(icon.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(SimpliFX PRIVATE icon.icns)
    set_target_properties(SimpliFX PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_ICON_FILE icon.icns
    )
endif()

target_link_libraries(SimpliFX PRIVATE Qt6::Widgets Qt6::Multimedia Qt6::Concurrent Qt6::OpenGL PkgConfig::FFMPEG signalsmith-stretch)
target_compile_definitions(SimpliFX PRIVATE QT_NO_CAST_FROM_ASCII QT_NO_CAST_TO_ASCII)

include(GNUInstallDirs)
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

