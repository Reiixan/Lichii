# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(qt_spotlight_surfaces_tests LANGUAGES CXX)
    enable_testing()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets Test)

add_executable(qt_spotlight_surfaces_tests
    spotlight_surfaces.cpp
    ../../lichii/multiplayer/lobby_room_view.cpp
    ../../lichii/multiplayer/lobby_room_view.h
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dialog.h
    ../../lichii/spotlight/fullscreen_hint.cpp
    ../../lichii/spotlight/fullscreen_hint.h
    ../../lichii/spotlight/menu.cpp
    ../../lichii/spotlight/menu.h
    ../../lichii/spotlight/style.cpp
    ../../lichii/spotlight/style.h
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/big_picture.h
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/theme.h
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/spotlight/widgets.h
    ../../../dist/qt_themes/lichii/spotlight.qrc
    ../../../dist/qt_themes/lichii/style.qrc
    ../../../dist/qt_themes/default/default.qrc
)
target_compile_features(qt_spotlight_surfaces_tests PRIVATE cxx_std_20)
target_compile_definitions(qt_spotlight_surfaces_tests PRIVATE
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
)
target_include_directories(qt_spotlight_surfaces_tests PRIVATE ../..)
target_link_libraries(qt_spotlight_surfaces_tests PRIVATE Qt6::Widgets Qt6::Test)

add_test(NAME qt_spotlight_surfaces COMMAND qt_spotlight_surfaces_tests)
set_tests_properties(qt_spotlight_surfaces PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1"
)

add_test(NAME qt_spotlight_surfaces_fractional COMMAND qt_spotlight_surfaces_tests)
set_tests_properties(qt_spotlight_surfaces_fractional PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1.5"
)
