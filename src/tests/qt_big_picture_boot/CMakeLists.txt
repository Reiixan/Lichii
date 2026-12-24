# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(qt_big_picture_boot_tests LANGUAGES CXX)
    enable_testing()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets Test)

add_executable(qt_big_picture_boot_tests
    big_picture_boot.cpp
    ../../lichii/spotlight/big_picture_boot.cpp
    ../../lichii/spotlight/big_picture_boot.h
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/theme.h
    ../../../dist/qt_themes/lichii/spotlight.qrc
)
target_compile_features(qt_big_picture_boot_tests PRIVATE cxx_std_20)
target_compile_definitions(qt_big_picture_boot_tests PRIVATE
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
    LICHII_MARK_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../../../dist/branding/lichii_icon.png"
)
if(NOT MSVC)
    target_compile_options(qt_big_picture_boot_tests PRIVATE -Wall -Wextra -Werror)
endif()
target_include_directories(qt_big_picture_boot_tests PRIVATE ../..)
target_link_libraries(qt_big_picture_boot_tests PRIVATE Qt6::Widgets Qt6::Test)

add_test(NAME qt_big_picture_boot COMMAND qt_big_picture_boot_tests)
set_tests_properties(qt_big_picture_boot PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1"
)
