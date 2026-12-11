// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include "common/net/net.h"

namespace UpdateChecker {

// Stable follows the build-N releases. Nightly follows the one rolling pre-release tagged
// "nightly", rebuilt from nx2 whenever it moves.
enum class Channel { Stable, Nightly };

inline constexpr std::string_view NightlyTag = "nightly";

enum class Failure {
    None,
    // GitHub refused the request because of rate limiting.
    RateLimited,
    // GitHub answered with an HTTP error.
    Http,
    // No usable answer arrived, for example when offline.
    Network,
    // The running build has no build-N or nightly tag or no release platform to compare against.
    NotReleaseBuild,
    // The nightly channel was asked for and no nightly release is published.
    NoNightly,
};

struct CheckResult {
    std::optional<Common::Net::Release> update;
    // The update is on the other channel than the running build. It is not known to be newer, so
    // it is only offered when the player asks for it.
    bool channel_switch{};
    Failure failure{Failure::None};
    int status{};
};

// Classify a failed release request by its HTTP status, or 0 when no response arrived.
Failure ClassifyFailure(int status);

// The channel a build or release with this tag belongs to: build-N is Stable, "nightly" Nightly.
std::optional<Channel> ChannelOfTag(std::string_view tag);

// Whether a build with this tag and platform can be compared against published releases.
bool IsReleaseBuild(std::string_view build_tag, std::string_view platform);

// Whether installing `release` moves a build with `build_tag` to the other channel.
bool IsChannelSwitch(std::string_view build_tag, std::string_view release_tag);

// The key "Skip This Version" stores: the tag, plus the commit for the rolling nightly tag.
std::string SkipKey(const Common::Net::Release& release);

// Stable channel: the newest build-N release with an asset for the platform. A stable build only
// gets one newer than its own; a nightly build gets the newest one, as a channel switch.
std::optional<Common::Net::Release> SelectUpdate(
    std::span<const Common::Net::Release> releases, std::string_view build_tag,
    std::string_view platform, Common::Net::LinuxPackage package = Common::Net::LinuxPackage::Any);

// Nightly channel: the nightly release when it has an asset for the platform and was built from
// another commit than `build_commit`. nx2 only moves forward, so for a nightly build another
// commit is a newer one; a nightly release without a known commit is not offered to one.
std::optional<Common::Net::Release> SelectNightly(
    const Common::Net::Release& nightly, std::string_view build_tag, std::string_view build_commit,
    std::string_view platform, Common::Net::LinuxPackage package = Common::Net::LinuxPackage::Any);

CheckResult Check(Channel channel);
// Checks the running build's own channel.
std::optional<Common::Net::Release> GetUpdate();

} // namespace UpdateChecker
