// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

namespace Core::Nx2Debug {

/// Held by a bug report's capture and by each of its parts while they use the running game's
/// kernel, GPU and loader. System's teardown frees those only after every hold is gone, also when a
/// part outlived its report.
class SessionUse {
public:
    /// Empty while a game is being torn down.
    [[nodiscard]] static std::shared_ptr<const SessionUse> Begin();
    /// Whether the holders should finish: a teardown has begun.
    [[nodiscard]] static bool Ending();

    /// For the teardown: no new holds from here on, then the wait for the ones there are.
    static void BeginTeardown();
    static void WaitForAll();
    static void EndTeardown();

    ~SessionUse();
    SessionUse(const SessionUse&) = delete;
    SessionUse& operator=(const SessionUse&) = delete;

private:
    SessionUse() = default;
};

} // namespace Core::Nx2Debug
