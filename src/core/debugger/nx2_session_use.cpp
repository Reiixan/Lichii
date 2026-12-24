// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <condition_variable>
#include <mutex>

#include "common/common_types.h"
#include "common/logging.h"
#include "core/debugger/nx2_session_use.h"

namespace Core::Nx2Debug {

namespace {

struct Holds {
    std::mutex mutex;
    std::condition_variable changed;
    u32 count{};
    bool ending{};
};

Holds& State() {
    static Holds holds;
    return holds;
}

} // Anonymous namespace

std::shared_ptr<const SessionUse> SessionUse::Begin() {
    auto& holds = State();
    std::scoped_lock lock{holds.mutex};
    if (holds.ending) {
        return nullptr;
    }
    std::shared_ptr<const SessionUse> use{new SessionUse};
    ++holds.count;
    return use;
}

SessionUse::~SessionUse() {
    auto& holds = State();
    std::scoped_lock lock{holds.mutex};
    --holds.count;
    holds.changed.notify_all();
}

bool SessionUse::Ending() {
    auto& holds = State();
    std::scoped_lock lock{holds.mutex};
    return holds.ending;
}

void SessionUse::BeginTeardown() {
    auto& holds = State();
    std::scoped_lock lock{holds.mutex};
    holds.ending = true;
}

void SessionUse::WaitForAll() {
    auto& holds = State();
    std::unique_lock lock{holds.mutex};
    if (holds.count != 0) {
        LOG_INFO(Debug, "Waiting for {} parts of a bug report", holds.count);
        holds.changed.wait(lock, [&holds] { return holds.count == 0; });
    }
}

void SessionUse::EndTeardown() {
    auto& holds = State();
    std::scoped_lock lock{holds.mutex};
    holds.ending = false;
}

} // namespace Core::Nx2Debug
