# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(qt_window_frame_tests
    window_frame.cpp
    ../../lichii/game/search_field.cpp
    ../../lichii/game/search_field.h
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dialog.h
    ../../lichii/spotlight/menu.cpp
    ../../lichii/spotlight/menu.h
    ../../lichii/spotlight/style.cpp
    ../../lichii/spotlight/style.h
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/big_picture.h
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/theme.h
    ../../lichii/spotlight/top_bar.cpp
    ../../lichii/spotlight/top_bar.h
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/spotlight/widgets.h
    ../../../dist/qt_themes/lichii/spotlight.qrc
)
target_include_directories(qt_window_frame_tests PRIVATE ../..)
target_link_libraries(qt_window_frame_tests PRIVATE
    common core qt_common frontend_common input_common video_core Qt6::Widgets Qt6::Test ${PLATFORM_LIBRARIES}
)
if(WIN32)
    target_link_libraries(qt_window_frame_tests PRIVATE dwmapi)
    add_test(NAME qt_window_frame COMMAND qt_window_frame_tests)
else()
    add_test(NAME qt_window_frame COMMAND qt_window_frame_tests -platform offscreen)
endif()
if(NOT MSVC)
    target_compile_options(qt_window_frame_tests PRIVATE -Wno-unused-variable -Wno-missing-field-initializers)
endif()
