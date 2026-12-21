// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The channel switch and the commit-aware skip key follow Eglantine's Daily channel (Aidan
// Kinzett, Djihads80/Eglantine a39b614822 and e1b287e623), adapted to Lichii's build-N and
// rolling nightly tags.

#include <charconv>
#include "common/logging.h"
#include "common/scm_rev.h"
#include "frontend_common/update_checker.h"

namespace UpdateChecker {

namespace {

std::optional<u64> ParseBuildNumber(std::string_view tag) {
    constexpr std::string_view prefix = "build-";
    if (!tag.starts_with(prefix)) {
        return std::nullopt;
    }
    tag.remove_prefix(prefix.size());
    u64 number{};
    const auto [end, error] = std::from_chars(tag.data(), tag.data() + tag.size(), number);
    if (error != std::errc{} || end != tag.data() + tag.size() || number == 0) {
        return std::nullopt;
    }
    return number;
}

} // namespace

Failure ClassifyFailure(int status) {
    if (status == 403 || status == 429) {
        return Failure::RateLimited;
    }
    return status >= 400 ? Failure::Http : Failure::Network;
}

std::optional<Channel> ChannelOfTag(std::string_view tag) {
    if (tag == NightlyTag) {
        return Channel::Nightly;
    }
    if (ParseBuildNumber(tag)) {
        return Channel::Stable;
    }
    return std::nullopt;
}

bool IsReleaseBuild(std::string_view build_tag, std::string_view platform) {
    return ChannelOfTag(build_tag) && !platform.empty();
}

bool IsChannelSwitch(std::string_view build_tag, std::string_view release_tag) {
    return ChannelOfTag(build_tag) != ChannelOfTag(release_tag);
}

std::string SkipKey(const Common::Net::Release& release) {
    if (release.tag != NightlyTag || release.commit.empty()) {
        return release.tag;
    }
    return release.tag + "@" + release.commit;
}

std::optional<Common::Net::Release> SelectUpdate(std::span<const Common::Net::Release> releases,
                                                 std::string_view build_tag,
                                                 std::string_view platform,
                                                 Common::Net::LinuxPackage package) {
    const auto channel = ChannelOfTag(build_tag);
    if (!channel) {
        return std::nullopt;
    }
    u64 newest = channel == Channel::Stable ? *ParseBuildNumber(build_tag) : 0;

    const Common::Net::Release* selected = nullptr;
    for (const auto& release : releases) {
        const auto number = ParseBuildNumber(release.tag);
        if (number && *number > newest && !release.GetPlatformAssets(platform, package).empty()) {
            newest = *number;
            selected = &release;
        }
    }
    return selected ? std::make_optional(*selected) : std::nullopt;
}

std::optional<Common::Net::Release> SelectNightly(const Common::Net::Release& nightly,
                                                  std::string_view build_tag,
                                                  std::string_view build_commit,
                                                  std::string_view platform,
                                                  Common::Net::LinuxPackage package) {
    const auto channel = ChannelOfTag(build_tag);
    if (!channel || nightly.tag != NightlyTag ||
        nightly.GetPlatformAssets(platform, package).empty()) {
        return std::nullopt;
    }
    if (!nightly.commit.empty() && nightly.commit == build_commit) {
        return std::nullopt;
    }
    if (channel == Channel::Nightly && nightly.commit.empty()) {
        return std::nullopt;
    }
    return nightly;
}

CheckResult Check(Channel channel) {
    const std::string_view build_tag = Common::g_build_release_tag;
    const std::string_view platform = Common::g_build_release_platform;
    if (!IsReleaseBuild(build_tag, platform)) {
        return {.failure = Failure::NotReleaseBuild};
    }

    std::optional<Common::Net::Release> update;
    if (channel == Channel::Nightly) {
        const auto result = Common::Net::GetRelease(NightlyTag);
        if (!result.ok) {
            if (result.status == 404) {
                return {.failure = Failure::NoNightly, .status = result.status};
            }
            LOG_WARNING(Frontend, "Update check failed with status {}", result.status);
            return {.failure = ClassifyFailure(result.status), .status = result.status};
        }
        update = SelectNightly(*result.release, build_tag, Common::g_scm_rev, platform,
                               Common::Net::CurrentLinuxPackage());
    } else {
        const auto list = Common::Net::GetReleases();
        if (!list.ok) {
            LOG_WARNING(Frontend, "Update check failed with status {}", list.status);
            return {.failure = ClassifyFailure(list.status), .status = list.status};
        }
        update =
            SelectUpdate(list.releases, build_tag, platform, Common::Net::CurrentLinuxPackage());
    }

    if (!update) {
        return {};
    }
    LOG_INFO(Frontend, "Received update {} ({})", update->title, update->commit);
    const bool channel_switch = IsChannelSwitch(build_tag, update->tag);
    return {.update = std::move(update), .channel_switch = channel_switch};
}

std::optional<Common::Net::Release> GetUpdate() {
    const auto channel = ChannelOfTag(Common::g_build_release_tag);
    return Check(channel.value_or(Channel::Stable)).update;
}

} // namespace UpdateChecker
