# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(qt_settings_tests
    settings.cpp
    ../../lichii/bug_report_dialog.cpp
    ../../lichii/bug_report_privacy.qrc
    ../../lichii/bug_report_privacy_dialog.cpp
    ../../lichii/configuration/configuration_shared.cpp
    ../../lichii/configuration/shared_widget.cpp
    ../../lichii/game/search_field.cpp
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dither.cpp
    ../../lichii/spotlight/fullscreen_hint.cpp
    ../../lichii/spotlight/menu.cpp
    ../../lichii/spotlight/quick_settings.cpp
    ../../lichii/spotlight/settings_page.cpp
    ../../lichii/spotlight/style.cpp
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/top_bar.cpp
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/util/controller_navigation.cpp
    ../../../dist/qt_themes/lichii/spotlight.qrc
)
target_include_directories(qt_settings_tests PRIVATE ../..)
target_link_libraries(qt_settings_tests PRIVATE
    common core qt_common frontend_common input_common video_core Qt6::Widgets Qt6::Test SDL3::SDL3 ${PLATFORM_LIBRARIES}
)
if(WIN32)
    target_link_libraries(qt_settings_tests PRIVATE dwmapi)
endif()
if(NOT MSVC)
    target_compile_options(qt_settings_tests PRIVATE -Wno-unused-variable -Wno-missing-field-initializers)
endif()
add_test(NAME qt_settings COMMAND qt_settings_tests -platform offscreen)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(pc_trial_tests EXCLUDE_FROM_ALL pc_trial.cpp ../../lichii/pc_trial.cpp)
    target_include_directories(pc_trial_tests PRIVATE ../..)
    target_link_libraries(pc_trial_tests PRIVATE common qt_common frontend_common input_common
                          Qt6::Widgets ${PLATFORM_LIBRARIES})
endif()
