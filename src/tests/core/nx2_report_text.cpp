// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/nx2_activity.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/debugger/nx2_report_text.h"

using Core::Nx2Debug::CrashRecord;
using Core::Nx2Debug::JoinLogParts;
using Core::Nx2Debug::Redact;
using Core::Nx2Debug::RedactLog;
using Core::Nx2Debug::SettingsReport;
using Core::Nx2Debug::TrimLog;

namespace {

bool Has(std::string_view text, std::string_view part) {
    return text.find(part) != std::string_view::npos;
}

} // Anonymous namespace

TEST_CASE("Bug report settings hold no names", "[core][nx2_report]") {
    auto& values = Settings::values;
    const std::string user = values.eden_username.GetValue();
    const std::string console = values.device_name.GetValue();
    const std::string card = values.gamecard_path.GetValue();
    const std::string arguments = values.program_args.GetValue();
    const std::string interface = values.network_interface.GetValue();
    const std::string audio = values.audio_output_device_id.GetValue();
    SCOPE_EXIT {
        values.eden_username.SetValue(user);
        values.device_name.SetValue(console);
        values.gamecard_path.SetValue(card);
        values.program_args.SetValue(arguments);
        values.network_interface.SetValue(interface);
        values.audio_output_device_id.SetValue(audio);
    };
    values.eden_username.SetValue("Quillfeather");
    values.device_name.SetValue("Marigold's console");
    values.gamecard_path.SetValue("D:/Bramblewick/card.xci");
    values.program_args.SetValue("--profile Thistledown");
    values.network_interface.SetValue("Fernsby Wi-Fi");
    values.audio_output_device_id.SetValue("Pennywhistle's AirPods");

    const std::string report = SettingsReport();
    for (const char* const name :
         {"Quillfeather", "Marigold", "Bramblewick", "Thistledown", "Fernsby", "Pennywhistle"}) {
        INFO(name);
        REQUIRE_FALSE(Has(report, name));
    }
    REQUIRE(Has(report, "device_name = (changed, left out) (default: Eden)\n"));
    REQUIRE(Has(report, "\n[Miscellaneous] flush_line = "));
    for (std::string_view rest{report}; !rest.empty();) {
        const std::string_view line = rest.substr(0, rest.find('\n'));
        INFO(line);
        REQUIRE(Has(line, " (default: "));
        REQUIRE(line.ends_with(')'));
        rest.remove_prefix(line.size() + 1);
    }
    REQUIRE(Has(report, "log_filter = "));
    REQUIRE(Has(report, "gpu_accuracy = "));
    REQUIRE_FALSE(Has(report, "eden_token"));
}

TEST_CASE("Bug report logs hold no names", "[core][nx2_report]") {
    // Names from an earlier session: none of them is in the current settings.
    const std::string log = RedactLog(
        "[   0.10] Config <Info> common/settings.cpp:185:LogSettings: M- WebService.eden_username: "
        "Quillfeather\n"
        "[   0.10] Config <Info> common/settings.cpp:185:LogSettings: M- System.device_name: "
        "Marigold's console\r\n"
        "[   0.10] Config <Info> common/settings.cpp:185:LogSettings: MC Renderer.gpu_accuracy: "
        "High\n"
        "[   0.10] Config <Info> common/settings.cpp:188:LogSettings: SaveDir: C:\\Users\\Barnaby "
        "Fen\\Lichii\\save\n"
        "[   0.20] Loader <Info> core/loader.cpp:1:Load: /home/tobias/games/a.nsp and "
        "/Users/tobias/b.nsp\n"
        "[   0.30] Service.ACC <Info> acc.cpp:605:StoreWithImage: called, username='Wren O'Dell', "
        "timestamp=01, uuid=0x02\n"
        "[   0.40] Network <Info> network/room.cpp:976:HandleChatPacket: Hazel: my number is 5\n"
        "[   0.50] Frontend <Info> main.cpp:1:Welcome: hello Quillfeather, not Quillfeathers\n");
    for (const char* const name :
         {"Marigold", "Barnaby", "Fen\\", "tobias", "Wren", "Dell", "Hazel", "my number",
          "hello Quillfeather,", "eden_username: Quill"}) {
        INFO(name);
        REQUIRE_FALSE(Has(log, name));
    }
    REQUIRE(Has(log, "WebService.eden_username: (left out)\n"));
    REQUIRE(Has(log, "System.device_name: (left out)\r\n"));
    REQUIRE(Has(log, "Renderer.gpu_accuracy: High\n"));
    REQUIRE(Has(log, "SaveDir: C:\\Users\\user\\Lichii\\save\n"));
    REQUIRE(Has(log, "/home/user/games/a.nsp and /Users/user/b.nsp\n"));
    REQUIRE(Has(log, "username='(left out)', timestamp=01"));
    REQUIRE(Has(log, "HandleChatPacket: (left out)\n"));
    REQUIRE(Has(log, "not Quillfeathers\n"));
}

TEST_CASE("Private log messages with line breaks are left out whole", "[core][nx2_report]") {
    const std::string log = RedactLog(
        "[   0.10] Network <Info> network/room.cpp:976:HandleChatPacket: Hazel: hello\n"
        "my number is 5\n"
        "\n"
        "[laughs] call me\r\n"
        "[   0.20] Config <Info> common/settings.cpp:185:LogSettings: M- System.device_name: "
        "Marigold\nconsole\n"
        "[   0.30] Service.ACC <Info> acc.cpp:605:StoreWithImage: called, username='Wren', "
        "O'Dell\nBriar', timestamp=01, uuid=0x02\n"
        "[   0.40] Render <Error> a.cpp:1:F: first\n"
        "second C:\\USERS\\Barnaby\\a.nsp\n"
        "[  12.50] Frontend <Info> main.cpp:1:Exit: done");
    REQUIRE(log ==
            "[   0.10] Network <Info> network/room.cpp:976:HandleChatPacket: (left out)\r\n"
            "[   0.20] Config <Info> common/settings.cpp:185:LogSettings: M- System.device_name: "
            "(left out)\n"
            "[   0.30] Service.ACC <Info> acc.cpp:605:StoreWithImage: called, username='(left "
            "out)', timestamp=01, uuid=0x02\n"
            "[   0.40] Render <Error> a.cpp:1:F: first\n"
            "second C:\\USERS\\user\\a.nsp\n"
            "[  12.50] Frontend <Info> main.cpp:1:Exit: done");
}

TEST_CASE("A chat message can't pass for another log message", "[core][nx2_report]") {
    const std::string log = RedactLog(
        "[   0.10] Network <Info> network/room.cpp:976:HandleChatPacket: Hazel: phone=123\n"
        ":LogSettings: M- Renderer.gpu_accuracy: High\n"
        "[   0.20] Network <Info> network\\room.cpp:976:HandleChatPacket: Hazel: "
        ":LogSettings: M- Renderer.gpu_accuracy: High\n");
    REQUIRE(log ==
            "[   0.10] Network <Info> network/room.cpp:976:HandleChatPacket: (left out)\n"
            "[   0.20] Network <Info> network\\room.cpp:976:HandleChatPacket: (left out)\n");
}

TEST_CASE("Messages cut by a gap in the log are left out", "[core][nx2_report]") {
    const std::string head = "[   0.10] Frontend <Info> a.cpp:1:F: first\n"
                             "[   0.20] Frontend <Info> a.cpp:2:F: Quillfe";
    const std::string end = "[   9.00] Common <Critical> c.cpp:1:R: Host crash: abort()\n";
    const std::string whole = "[   0.10] Frontend <Info> a.cpp:1:F: first\n" + end;
    REQUIRE(JoinLogParts(head, "network/room.cpp:976:HandleChatPacket: Hazel: Host crash: 123\n"
                               "call me\n" +
                                   end) == whole);
    REQUIRE(JoinLogParts(head, "zel: hello\n" + end) == whole);
    REQUIRE(JoinLogParts("no line end", "no message").empty());
}

TEST_CASE("Redacting keeps text without names as it is", "[core][nx2_report]") {
    for (const std::string text : {"", "/", "/home/", "/home", "a/homes/x", "C:\\Users\\", "Users/",
                                   "no path at all", "/usr/lib/home.so", "libusers/x\n"}) {
        INFO(text);
        REQUIRE(Redact(text) == text);
    }
}

TEST_CASE("The names Lichii starts with are not redacted", "[core][nx2_report]") {
    auto& values = Settings::values;
    const std::string user = values.eden_username.GetValue();
    const std::string console = values.device_name.GetValue();
    SCOPE_EXIT {
        values.eden_username.SetValue(user);
        values.device_name.SetValue(console);
    };
    for (const std::string name : {"Lichii", "Eden", ""}) {
        values.eden_username.SetValue(name);
        values.device_name.SetValue(name);
        const std::string text = "Lichii Version: Lichii build-1, Eden Configuration";
        REQUIRE(Redact(text) == text);
        REQUIRE(Has(RedactLog("[ 0.1] Config <Info> s.cpp:1:LogSettings: M- System.device_name: " +
                              name + "\n[ 0.2] Frontend <Info> qt.cpp:1:Init: " + text),
                    text));
    }
}

TEST_CASE("A trimmed log keeps the first errors of the cut part", "[core][nx2_report]") {
    std::string log = "[   0.0] Frontend <Info> qt.cpp:1:Init: Lichii Version: test\n";
    for (int i = 0; i < 4000; ++i) {
        log += fmt::format("[ {:5}.0] Render <Info> a.cpp:1:F: line {}\n", i, i);
        if (i >= 1500 && i < 1600) {
            log +=
                fmt::format("[ {:5}.1] HW.Memory <Error> memory.cpp:7:Read: unmapped {}\n", i, i);
        }
        if (i == 1550) {
            log += "[  1550.2] HW.GPU <Critical> gpu.cpp:9:G: only once\n";
        }
    }
    constexpr size_t Limit = 32 * 1024;
    const auto trimmed = TrimLog(log, Limit);
    REQUIRE(trimmed.text.size() <= Limit);
    REQUIRE(trimmed.text.starts_with("[   0.0] Frontend"));
    REQUIRE(trimmed.text.ends_with("line 3999\n"));
    REQUIRE(Has(trimmed.text, "unmapped 1500\n"));
    REQUIRE(Has(trimmed.text, "unmapped 1503\n"));
    REQUIRE_FALSE(Has(trimmed.text, "unmapped 1504\n"));
    REQUIRE(Has(trimmed.text, "only once\n"));
    REQUIRE_FALSE(trimmed.note.empty());

    const auto whole = TrimLog(log, log.size());
    REQUIRE(whole.text == log);
    REQUIRE(whole.note.empty());
    // One line longer than the limit has no line end to cut at.
    REQUIRE_NOTHROW(TrimLog(std::string(4 * Limit, 'x'), Limit));
}

TEST_CASE("Only a log that ends in a crash gives a crash record", "[core][nx2_report]") {
    const std::string start =
        "[ 0.0] Frontend <Info> a.cpp:1:F: Lichii Version: build-1\n"
        "[ 1.0] Frontend <Info> a.cpp:2:F: Booting game: 0400486024DEC000 | x | 1\n";
    REQUIRE(CrashRecord(start + "[ 2.0] Render <Error> b.cpp:1:G: bad\n").empty());
    REQUIRE(CrashRecord("").empty());
    const std::string record =
        CrashRecord(start + "[ 2.0] Common <Critical> c.cpp:1:R: Host crash: abort() on thread 7 "
                            "\"GPU\"; stack: lichii.exe+0x10\n");
    REQUIRE(Has(record, "build-1"));
    REQUIRE(Has(record, "0400486024DEC000"));
    REQUIRE(Has(record, "lichii.exe+0x10"));
    REQUIRE_FALSE(
        CrashRecord(start + "[ 2.0] Render.Vulkan <Critical> d.cpp:1:L: Device loss occurred! x\n")
            .empty());
}

TEST_CASE("Changed settings become events without private values", "[core][nx2_report]") {
    auto& values = Settings::values;
    const bool vsync_log = values.log_flush_line.GetValue();
    const std::string console = values.device_name.GetValue();
    SCOPE_EXIT {
        values.log_flush_line.SetValue(vsync_log);
        values.device_name.SetValue(console);
        Core::Nx2Debug::NoteSettings();
    };
    Core::Nx2Debug::NoteSettings();
    const size_t before = Common::Nx2Activity::Events().size();
    Core::Nx2Debug::NoteSettings();
    REQUIRE(Common::Nx2Activity::Events().size() == before);
    values.log_flush_line.SetValue(!vsync_log);
    values.device_name.SetValue("Marigold");
    Core::Nx2Debug::NoteSettings();
    const auto events = Common::Nx2Activity::Events();
    REQUIRE(events.size() == before + 1);
    REQUIRE(Has(events.back().text, "flush_line"));
}
