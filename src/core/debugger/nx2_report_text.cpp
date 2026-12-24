// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <map>
#include <mutex>
#include <unordered_map>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <fmt/format.h>

#include "common/nx2_activity.h"
#include "common/settings.h"
#include "common/settings_common.h"
#include "core/debugger/nx2_report_text.h"

namespace Core::Nx2Debug {
namespace {

constexpr std::string_view LeftOut = "(left out)";
constexpr std::string_view SettingsFunction = ":LogSettings: ";

bool IsPrivateCategory(Settings::Category category) {
    return category == Settings::Category::WebService ||
           category == Settings::Category::Multiplayer;
}

bool IsText(const Settings::BasicSetting& setting) {
    return !setting.IsIntegral() && !setting.IsEnum() && !setting.IsFloatingPoint();
}

bool IsWordByte(char c) {
    // Bytes of a multi-byte character count as letters.
    return std::isalnum(static_cast<unsigned char>(c)) != 0 ||
           static_cast<unsigned char>(c) >= 0x80;
}

/// Replaces a name where it stands as a word, so a short one doesn't take other words apart.
void ReplaceWord(std::string& text, std::string_view word, std::string_view with) {
    if (word.size() < 2) {
        return;
    }
    std::string out;
    size_t copied = 0;
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1)) {
        const size_t end = at + word.size();
        if (at < copied || (at != 0 && IsWordByte(text[at - 1]) && IsWordByte(word.front())) ||
            (end < text.size() && IsWordByte(text[end]) && IsWordByte(word.back()))) {
            continue;
        }
        out.append(text, copied, at - copied);
        out += with;
        copied = end;
    }
    if (copied != 0) {
        out.append(text, copied);
        text = std::move(out);
    }
}

/// The folder after Users or home names a user of the PC, who need not be the one logged in.
std::string RedactHomeFolders(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    size_t copied = 0;
    for (size_t at = 0; at < text.size();) {
        const size_t slash = text.find_first_of("/\\", at);
        if (slash == std::string::npos) {
            break;
        }
        const std::string_view rest = std::string_view{text}.substr(slash + 1);
        size_t name = std::string::npos;
        for (const std::string_view folder : {"Users", "home"}) {
            if (boost::algorithm::istarts_with(rest, folder)) {
                name = slash + 1 + folder.size();
            }
        }
        const size_t separators = name;
        while (name < text.size() && (text[name] == '/' || text[name] == '\\')) {
            ++name;
        }
        if (name >= text.size() || name == separators) {
            at = slash + 1;
            continue;
        }
        const size_t end = (std::min)(text.find_first_of("/\\\r\n\"'<>|:*?", name), text.size());
        out.append(text, copied, name - copied);
        out += "user";
        copied = end;
        at = end;
    }
    out.append(text, copied);
    return out;
}

/// Whether the player chose this name. New configurations start with "Lichii", older ones with the
/// setting's default.
bool IsChosenName(std::string_view name) {
    return !name.empty() && name != "Lichii" && name != "Eden";
}

void RedactChosenNames(std::string& text) {
    for (const auto* const setting :
         {&Settings::values.eden_username, &Settings::values.device_name}) {
        if (const std::string name = setting->GetValue(); IsChosenName(name)) {
            ReplaceWord(text, name, "(name)");
        }
    }
}

std::string_view NextLine(std::string_view& rest) {
    const size_t end = rest.find('\n');
    const std::string_view line = rest.substr(0, end == std::string_view::npos ? end : end + 1);
    rest.remove_prefix(line.size());
    return line;
}

/// Whether a log message starts on this line: "[   0.123456] ...". A message with line breaks goes
/// on in lines without it.
bool StartsMessage(std::string_view line) {
    if (!line.starts_with('[')) {
        return false;
    }
    line.remove_prefix((std::min)(line.find_first_not_of(' ', 1), line.size()));
    const auto digits = [&line] {
        const size_t count = (std::min)(line.find_first_not_of("0123456789"), line.size());
        line.remove_prefix(count);
        return count != 0;
    };
    if (!digits() || !line.starts_with('.')) {
        return false;
    }
    line.remove_prefix(1);
    return digits() && line.starts_with("] ");
}

/// One log message with all its lines.
std::string_view NextMessage(std::string_view& rest) {
    const std::string_view all = rest;
    size_t size = NextLine(rest).size();
    while (!rest.empty() && !StartsMessage(rest)) {
        size += NextLine(rest).size();
    }
    return all.substr(0, size);
}

std::string_view WithoutLineEnd(std::string_view line) {
    while (line.ends_with('\n') || line.ends_with('\r')) {
        line.remove_suffix(1);
    }
    return line;
}

/// "Class <Level> file:line:function" of a log line, which every line of one LOG statement shares.
std::string_view Source(std::string_view line) {
    const size_t begin = line.find("] ");
    const size_t level = line.find("> ", begin);
    const size_t message = level == std::string_view::npos ? level : line.find(": ", level);
    return begin == std::string_view::npos || message == std::string_view::npos
               ? std::string_view{}
               : line.substr(begin + 2, message - begin - 2);
}

bool IsAtLeastWarning(std::string_view source) {
    return source.find("<Warning>") != std::string_view::npos ||
           source.find("<Error>") != std::string_view::npos ||
           source.find("<Critical>") != std::string_view::npos;
}

bool IsCrashLine(std::string_view line) {
    return line.find("Host crash:") != std::string_view::npos ||
           line.find("Device loss occurred") != std::string_view::npos ||
           line.find("Device fault") != std::string_view::npos ||
           line.find("the GPU driver lost the Vulkan device") != std::string_view::npos;
}

} // Anonymous namespace

bool IsPrivateSetting(const Settings::BasicSetting& setting) {
    if (IsPrivateCategory(setting.GetCategory())) {
        return true;
    }
    const std::string& label = setting.GetLabel();
    return IsText(setting) && label != "log_filter" && label != "post_shader_chain";
}

std::string Redact(std::string text) {
    for (const char* const variable : {"LOGNAME", "USERNAME", "USER"}) {
        if (const char* const name = std::getenv(variable); name != nullptr && *name != '\0') {
            boost::replace_all(text, name, "user");
        }
    }
    RedactChosenNames(text);
    return RedactHomeFolders(text);
}

std::string RedactLog(std::string log) {
    std::vector<std::string> private_labels;
    for (const auto& [category, settings] : Settings::values.linkage.by_category) {
        for (const Settings::BasicSetting* const setting : settings) {
            if (IsPrivateSetting(*setting)) {
                private_labels.push_back(setting->GetLabel());
            }
        }
    }
    std::ranges::sort(private_labels);
    const std::array private_categories{
        std::string{Settings::TranslateCategory(Settings::Category::WebService)},
        std::string{Settings::TranslateCategory(Settings::Category::Multiplayer)},
    };

    std::vector<std::string> names;
    std::string out;
    out.reserve(log.size());
    std::string_view rest{log};
    while (!rest.empty()) {
        const std::string_view message = NextMessage(rest);
        const std::string_view text = WithoutLineEnd(message);
        const std::string_view line_end = message.substr(text.size());
        const auto leave_out = [&](size_t from, size_t to) {
            out += text.substr(0, from);
            out += LeftOut;
            out += text.substr(to);
            out += line_end;
        };
        // Only what comes before the message says who logged it: a chat message can hold anything.
        const size_t level = text.find("> ");
        const size_t said = level == std::string_view::npos ? level : text.find(": ", level);
        const std::string_view source =
            said == std::string_view::npos ? text : text.substr(0, said + 2);
        // [time] Config <Info> common/settings.cpp:185:LogSettings: M- System.device_name: value
        if (const size_t function = source.find(SettingsFunction);
            function != std::string_view::npos) {
            const size_t name = function + SettingsFunction.size() + 3;
            const size_t dot = text.find('.', name);
            const size_t colon = text.find(": ", name);
            if (dot != std::string_view::npos && colon != std::string_view::npos && dot < colon) {
                const std::string_view category = text.substr(name, dot - name);
                const std::string_view label = text.substr(dot + 1, colon - dot - 1);
                if (std::ranges::find(private_categories, category) != private_categories.end() ||
                    std::ranges::binary_search(private_labels, label)) {
                    const std::string_view value = text.substr(colon + 2);
                    if ((label == "eden_username" || label == "device_name") &&
                        IsChosenName(value)) {
                        names.emplace_back(value);
                    }
                    leave_out(colon + 2, text.size());
                    continue;
                }
            }
        } else if (source.find("network/room.cpp:") != std::string_view::npos ||
                   source.find("network\\room.cpp:") != std::string_view::npos) {
            leave_out(source.size(), text.size());
            continue;
        } else if (constexpr std::string_view Profile = "username='";
                   text.find(Profile) != std::string_view::npos) {
            const size_t begin = text.find(Profile) + Profile.size();
            // A name may hold anything, even a quote and a comma: up to the value after it.
            const size_t next = text.rfind("', timestamp=");
            leave_out(begin, next != std::string_view::npos && next >= begin ? next : text.size());
            continue;
        }
        out += message;
    }
    for (const std::string& name : names) {
        ReplaceWord(out, name, "(name)");
    }
    return Redact(std::move(out));
}

std::string SettingsReport() {
    std::string out;
    for (const auto& [category, settings] : Settings::values.linkage.by_category) {
        if (IsPrivateCategory(category)) {
            continue;
        }
        for (const Settings::BasicSetting* const setting : settings) {
            const bool hidden = IsPrivateSetting(*setting);
            const std::string value = setting->ToString();
            out += fmt::format("[{}] {} = {}", Settings::TranslateCategory(category),
                               setting->GetLabel(),
                               !hidden                               ? value
                               : value == setting->DefaultToString() ? "(unchanged)"
                                                                     : "(changed, left out)");
            if (setting->Switchable() && !setting->UsingGlobal()) {
                out += hidden ? " (set for this game)"
                              : fmt::format(" (global: {})", setting->ToStringGlobal());
            }
            // The default is the build's own value, so a private setting's is safe to name.
            out += fmt::format(" (default: {})\n", setting->DefaultToString());
        }
    }
    return Redact(std::move(out));
}

void NoteSettings() {
    static std::mutex mutex;
    static std::unordered_map<std::string, std::string> known;
    std::scoped_lock lock{mutex};
    const bool first = known.empty();
    for (const auto& [category, settings] : Settings::values.linkage.by_category) {
        for (const Settings::BasicSetting* const setting : settings) {
            if (IsPrivateSetting(*setting)) {
                continue;
            }
            std::string value = setting->ToString();
            const auto [entry, added] = known.try_emplace(
                fmt::format("{}.{}", Settings::TranslateCategory(category), setting->GetLabel()),
                value);
            if (entry->second != value) {
                if (!first && !added) {
                    Common::Nx2Activity::AddEvent(
                        fmt::format("Setting {}: {} -> {}", entry->first, entry->second, value));
                }
                entry->second = std::move(value);
            }
        }
    }
}

std::string JoinLogParts(std::string_view head, std::string_view tail) {
    std::string out{head.substr(0, head.rfind('\n') + 1)};
    do {
        void(NextLine(tail));
    } while (!tail.empty() && !StartsMessage(tail));
    out += tail;
    return out;
}

TrimmedLog TrimLog(std::string log, size_t limit) {
    if (log.size() <= limit) {
        return {std::move(log), {}};
    }
    const std::string_view all{log};
    const auto line_begin = [&](size_t at) {
        const size_t end = all.rfind('\n', at);
        return end == std::string_view::npos ? 0 : end + 1;
    };
    const size_t head = line_begin(limit / 8);
    const size_t tail = line_begin(log.size() - limit / 8 * 6);
    const size_t kept_limit = limit / 8;

    constexpr u32 PerSource = 4;
    std::string kept;
    size_t kept_lines = 0;
    std::unordered_map<std::string_view, u32> seen;
    std::string_view rest = all.substr(head, tail - head);
    while (!rest.empty() && kept.size() < kept_limit) {
        const std::string_view line = NextLine(rest);
        const std::string_view source = Source(line);
        if (IsAtLeastWarning(source) && seen[source]++ < PerSource) {
            kept += line;
            ++kept_lines;
        }
    }
    const double mib = 1024.0 * 1024.0;
    TrimmedLog trimmed;
    trimmed.text = log.substr(0, head);
    trimmed.text += fmt::format(
        "[... {:.1f} MiB cut by the bug report. The first warnings and errors of each kind in it: "
        "{} lines ...]\n",
        static_cast<double>(tail - head) / mib, kept_lines);
    trimmed.text += kept;
    trimmed.text += "[... the end of the log ...]\n";
    trimmed.text += all.substr(tail);
    trimmed.note =
        fmt::format("trimmed: first {:.1f} MiB, last {:.1f} MiB and {} warnings and "
                    "errors from between, of {:.1f} MiB",
                    static_cast<double>(head) / mib, static_cast<double>(log.size() - tail) / mib,
                    kept_lines, static_cast<double>(log.size()) / mib);
    return trimmed;
}

std::string CrashRecord(std::string_view log) {
    constexpr size_t LastBytes = 48 * 1024;
    constexpr size_t MaxCrashLines = 40;
    std::string_view version;
    std::string_view boot;
    std::string crash;
    size_t crash_lines = 0;
    for (std::string_view rest = log; !rest.empty();) {
        const std::string_view line = NextLine(rest);
        if (version.empty() && line.find("Lichii Version:") != std::string_view::npos) {
            version = line;
        } else if (line.find("Booting game:") != std::string_view::npos) {
            boot = line;
        } else if (IsCrashLine(line) && crash_lines < MaxCrashLines) {
            crash += line;
            ++crash_lines;
        }
    }
    if (crash.empty()) {
        return {};
    }
    std::string_view end = log.substr(log.size() - (std::min)(log.size(), LastBytes));
    if (end.size() != log.size()) {
        void(NextLine(end));
    }
    return fmt::format("{}{}{}\nThe end of that log:\n{}", version, boot, crash, end);
}

} // namespace Core::Nx2Debug
