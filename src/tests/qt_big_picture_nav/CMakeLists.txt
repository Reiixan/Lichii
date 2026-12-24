# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(qt_big_picture_nav_tests LANGUAGES CXX)
    enable_testing()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets Test)

# Keep the real widgets and controller action definitions, but no emulator, HID or user profile.
set(fixtures "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
file(GENERATE OUTPUT "${fixtures}/common/input.h" CONTENT [=[
#pragma once
namespace Common::Input {
struct ButtonStatus {};
struct StickStatus {};
}
]=])
file(GENERATE OUTPUT "${fixtures}/common/settings.h" CONTENT [=[
#pragma once
#include <map>
#include "common/settings_enums.h"
namespace Settings {
class BasicSetting {
public:
    u32 Id() const { return 0; }
    std::string GetLabel() const { return {}; }
    std::string ToStringGlobal() const { return {}; }
    bool GetValue(bool) const { return true; }
};
struct Linkage { std::map<std::string, BasicSetting*> by_key; };
struct Values {
    Linkage linkage;
    BasicSetting speed_limit, use_speed_limit, fps_limit, resolution_setup, frame_gen_type, scaling_filter;
};
inline Values values;
struct ResolutionScalingInfo { float up_factor = 1; };
inline void TranslateResolutionInfo(ResolutionSetup, ResolutionScalingInfo&) {}
}
]=])
file(GENERATE OUTPUT "${fixtures}/qt_common/config/uisettings.h" CONTENT [=[
#pragma once
#include <QSet>
#include "common/settings.h"
namespace UISettings {
inline constexpr u32 AutomaticGameIconSize = 513;
template <auto Value> struct FixedSetting {
    constexpr auto GetValue() const { return Value; }
};
struct Values {
    Settings::Linkage linkage;
    FixedSetting<AutomaticGameIconSize> game_cover_size;
    FixedSetting<false> show_game_name, system_title_bar;
    QSet<u64> favorited_ids;
};
inline Values values;
}
]=])
file(GENERATE OUTPUT "${fixtures}/qt_common/util/vk.h" CONTENT [=[
#pragma once
#include <string>
namespace VkDeviceInfo {
class Record {
public:
    std::string name;
    bool fsr4_capable = false;
};
}
]=])
set(game_list_header "${CMAKE_CURRENT_SOURCE_DIR}/../../qt_common/game_list/game_list_p.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${game_list_header}")
file(STRINGS "${game_list_header}" roles REGEX "static constexpr int .*Role = (Qt::UserRole|SortRole) \\+ [0-9]+;")
list(JOIN roles "\n" roles)
file(GENERATE OUTPUT "${fixtures}/qt_common/game_list/game_list_p.h" CONTENT
"#pragma once
#include <QStandardItem>
enum class GameListItemType { Game, Favorites };
struct GameListItem {
${roles}
};
using GameListItemPath = GameListItem;
")

add_executable(qt_big_picture_nav_tests
    big_picture_nav.cpp
    ../../lichii/configuration/shared_widget.h
    ../../lichii/game/artwork_image.cpp
    ../../lichii/game/console_badge.cpp
    ../../lichii/game/console_badge.h
    ../../lichii/game/folder_badge.cpp
    ../../lichii/game/game_card.cpp
    ../../lichii/game/game_card.h
    ../../lichii/game/game_grid.cpp
    ../../lichii/game/game_grid.h
    ../../lichii/game/search_field.cpp
    ../../lichii/game/search_field.h
    ../../lichii/spotlight/big_picture.cpp
    ../../lichii/spotlight/big_picture.h
    ../../lichii/spotlight/big_picture_boot.cpp
    ../../lichii/spotlight/big_picture_boot.h
    ../../lichii/spotlight/big_picture_nav.cpp
    ../../lichii/spotlight/big_picture_nav.h
    ../../lichii/spotlight/controller_keyboard.cpp
    ../../lichii/spotlight/controller_keyboard.h
    ../../lichii/spotlight/confirm.cpp
    ../../lichii/spotlight/confirm.h
    ../../lichii/spotlight/dialog.cpp
    ../../lichii/spotlight/dialog.h
    ../../lichii/spotlight/dither.cpp
    ../../lichii/spotlight/hero.cpp
    ../../lichii/spotlight/hero.h
    ../../lichii/spotlight/ingame_menu.cpp
    ../../lichii/spotlight/ingame_menu.h
    ../../lichii/spotlight/library_header.cpp
    ../../lichii/spotlight/library_header.h
    ../../lichii/spotlight/menu.cpp
    ../../lichii/spotlight/menu.h
    ../../lichii/spotlight/nextendo_live.h
    ../../lichii/spotlight/settings_page.cpp
    ../../lichii/spotlight/settings_page.h
    ../../lichii/spotlight/style.cpp
    ../../lichii/spotlight/style.h
    ../../lichii/spotlight/theme.cpp
    ../../lichii/spotlight/theme.h
    ../../lichii/spotlight/top_bar.cpp
    ../../lichii/spotlight/top_bar.h
    ../../lichii/spotlight/widgets.cpp
    ../../lichii/spotlight/widgets.h
    ../../lichii/util/sequence_dialog/sequence_dialog.cpp
    ../../lichii/util/sequence_dialog/sequence_dialog.h
    ../../lichii/lichii.qrc
    ../../../dist/qt_themes/lichii/spotlight.qrc
    ../../../dist/qt_themes/lichii/style.qrc
    ../../../dist/qt_themes/default/default.qrc
)
target_compile_features(qt_big_picture_nav_tests PRIVATE cxx_std_20)
target_compile_definitions(qt_big_picture_nav_tests PRIVATE
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
)
if(NOT MSVC)
    target_compile_options(qt_big_picture_nav_tests PRIVATE -Wall -Wextra -Werror)
endif()
target_include_directories(qt_big_picture_nav_tests BEFORE PRIVATE "${fixtures}" ../..)
target_link_libraries(qt_big_picture_nav_tests PRIVATE Qt6::Widgets Qt6::Test)
if(WIN32)
    target_link_libraries(qt_big_picture_nav_tests PRIVATE dwmapi)
endif()

add_test(NAME qt_big_picture_nav COMMAND qt_big_picture_nav_tests)
set_tests_properties(qt_big_picture_nav PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1"
)

add_test(NAME qt_big_picture_nav_fractional COMMAND qt_big_picture_nav_tests)
set_tests_properties(qt_big_picture_nav_fractional PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=1.5"
)
