// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include <fmt/format.h>

namespace Core::Nx2Debug {

/// Whether a TimedPart's work has ended.
class PartState {
public:
    [[nodiscard]] bool WaitEnded(std::chrono::steady_clock::time_point until) {
        std::unique_lock lock{mutex};
        return changed.wait_until(lock, until, [this] { return ended; });
    }

protected:
    std::mutex mutex;
    std::condition_variable changed;
    bool ended = false;
};

/// One part of a bug report, made on its own thread: work stuck in a lock or in the driver is left
/// behind when its time is up, and what it handed over before that is used. The work must own what
/// it uses, or hold it with a SessionUse.
template <typename T>
class TimedPart {
public:
    /// Hands over a first version, for work whose last steps can block.
    using Early = std::function<void(T)>;

    struct Outcome {
        std::optional<T> value;
        /// Why the value is missing or only the early one, empty when the work finished
        std::string error;
    };

    template <typename Work>
    TimedPart(std::chrono::milliseconds limit_, Work work)
        : shared{std::make_shared<Shared>()}, limit{limit_},
          deadline{std::chrono::steady_clock::now() + limit_} {
        try {
            std::thread{[shared = shared, work = std::move(work)] {
                std::optional<T> value;
                std::string error;
                try {
                    value = work(Early{[&shared](T early) { shared->SetEarly(std::move(early)); }});
                } catch (const std::exception& failure) {
                    error = failure.what();
                }
                shared->End(std::move(value), std::move(error));
            }}.detach();
        } catch (const std::exception& failure) {
            shared->End(std::nullopt, failure.what());
        }
    }

    /// Waits for the work until its time is up or stop is set.
    [[nodiscard]] Outcome Take(const std::atomic<bool>& stop) {
        using namespace std::chrono_literals;
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            const bool last = now >= deadline || stop.load(std::memory_order_relaxed);
            if (shared->WaitEnded(last ? now : (std::min)(deadline, now + 50ms)) || last) {
                return shared->Get(limit);
            }
        }
    }

    [[nodiscard]] std::shared_ptr<PartState> State() const {
        return shared;
    }

private:
    struct Shared : PartState {
        void SetEarly(T early) {
            std::scoped_lock lock{mutex};
            outcome.value = std::move(early);
        }
        void End(std::optional<T> value, std::string error) {
            {
                std::scoped_lock lock{mutex};
                if (value) {
                    outcome.value = std::move(value);
                }
                outcome.error = std::move(error);
                ended = true;
            }
            changed.notify_all();
        }
        Outcome Get(std::chrono::milliseconds allowed) {
            std::scoped_lock lock{mutex};
            Outcome result = outcome;
            if (!ended) {
                result.error = fmt::format("did not finish within {:.0f} s",
                                           static_cast<double>(allowed.count()) / 1000.0);
            }
            return result;
        }

        Outcome outcome;
    };

    std::shared_ptr<Shared> shared;
    std::chrono::milliseconds limit;
    std::chrono::steady_clock::time_point deadline;
};

} // namespace Core::Nx2Debug
