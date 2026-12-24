// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/httplib.h"
#include "frontend_common/bug_report_upload.h"
#include "tests/common/temp_dir.h"

namespace {

using namespace std::chrono_literals;
using nlohmann::json;
using State = BugReports::Update::State;
using Problem = BugReports::Update::Problem;

constexpr u64 PartBytes = 1000;

/// The upload API in memory. `fail` can answer a request first.
class FakeServer {
public:
    struct Report {
        std::string id;
        u64 bytes{};
        std::map<u64, std::string> parts;
        bool received{};
    };

    FakeServer() {
        const auto route = [this](auto handler) {
            return [this, handler](const httplib::Request& request, httplib::Response& response) {
                std::scoped_lock lock{mutex};
                calls.push_back(request.method + " " + request.path);
                if (fail && fail(request, response)) {
                    return;
                }
                handler(request, response);
            };
        };
        server.Post("/v1/reports", route([this](const auto& request, auto& response) {
                        const json summary = json::parse(request.body);
                        last_summary = summary;
                        const std::string key = request.get_header_value("Authorization");
                        auto& report = reports[key];
                        if (report.id.empty()) {
                            report.id = fmt::format("LR-7K3M-{:04}", ++created);
                            report.bytes = summary["file"]["bytes"];
                        }
                        Show(report, response);
                    }));
        server.Get(R"(/v1/reports/([^/]+))", route([this](const auto& request, auto& response) {
                       if (Report* const report = Find(request, response)) {
                           Show(*report, response);
                       }
                   }));
        server.Put(R"(/v1/reports/([^/]+)/parts/(\d+))",
                   route([this](const auto& request, auto& response) {
                       if (Report* const report = Find(request, response)) {
                           report->parts[std::stoull(request.matches[2].str())] = request.body;
                           response.status = 204;
                       }
                   }));
        server.Post(R"(/v1/reports/([^/]+)/complete)",
                    route([this](const auto& request, auto& response) {
                        if (Report* const report = Find(request, response)) {
                            report->received = true;
                            Show(*report, response);
                        }
                    }));
        server.Delete(R"(/v1/reports/([^/]+))", route([this](const auto& request, auto& response) {
                          if (Find(request, response)) {
                              reports.erase(request.get_header_value("Authorization"));
                              response.status = 204;
                          }
                      }));
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread{[this] { server.listen_after_bind(); }};
        server.wait_until_ready();
    }

    ~FakeServer() {
        server.stop();
        thread.join();
    }

    std::string Url() const {
        return fmt::format("http://127.0.0.1:{}", port);
    }

    static void Refuse(httplib::Response& response, int status, const std::string& code) {
        response.status = status;
        response.set_content(json{{"error", {{"code", code}, {"message", ""}}}}.dump(),
                             "application/json");
    }

    /// The bytes of the one report that arrived.
    std::string Received() {
        std::scoped_lock lock{mutex};
        std::string out;
        for (const auto& [key, report] : reports) {
            if (report.received) {
                for (const auto& [index, part] : report.parts) {
                    out += part;
                }
            }
        }
        return out;
    }

    size_t Count(const std::string& call) {
        std::scoped_lock lock{mutex};
        return static_cast<size_t>(std::ranges::count(calls, call));
    }

    bool WaitCount(const std::string& call, size_t count) {
        const auto until = std::chrono::steady_clock::now() + 20s;
        while (Count(call) < count) {
            if (std::chrono::steady_clock::now() > until) {
                return false;
            }
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }

    std::mutex mutex;
    std::map<std::string, Report> reports;
    std::vector<std::string> calls;
    std::function<bool(const httplib::Request&, httplib::Response&)> fail;
    json last_summary;

private:
    Report* Find(const httplib::Request& request, httplib::Response& response) {
        const auto it = reports.find(request.get_header_value("Authorization"));
        if (it == reports.end() || it->second.id != request.matches[1].str()) {
            Refuse(response, 404, "not_found");
            return nullptr;
        }
        return &it->second;
    }

    static void Show(const Report& report, httplib::Response& response) {
        json out = {{"id", report.id}, {"state", report.received ? "received" : "uploading"}};
        if (!report.received) {
            out["part_bytes"] = PartBytes;
            out["part_count"] = (report.bytes + PartBytes - 1) / PartBytes;
            out["received_parts"] = json::array();
            for (const auto& [index, part] : report.parts) {
                out["received_parts"].push_back(index);
            }
        }
        response.set_content(out.dump(), "application/json");
    }

    httplib::Server server;
    std::thread thread;
    int port{};
    int created{};
};

class Updates {
public:
    BugReports::Queue::Listener Listener() {
        return [this](const BugReports::Update& update) {
            std::scoped_lock lock{mutex};
            all.push_back(update);
            changed.notify_all();
        };
    }

    std::optional<BugReports::Update> Wait(State state) {
        return WaitAny({state});
    }

    std::optional<BugReports::Update> WaitAny(std::initializer_list<State> states) {
        std::unique_lock lock{mutex};
        const auto find = [&] {
            return std::ranges::find_first_of(all, states, {}, &BugReports::Update::state);
        };
        if (!changed.wait_for(lock, 20s, [&] { return find() != all.end(); })) {
            return std::nullopt;
        }
        return *find();
    }

private:
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<BugReports::Update> all;
};

struct Setup {
    Setup() {
        for (int i = 0; content.size() < PartBytes * 3 + 500; ++i) {
            content += std::to_string(i);
        }
        content.resize(PartBytes * 3 + 500);
        std::ofstream{zip, std::ios::binary} << content;
    }

    BugReports::Queue::Options Options(const std::string& url) const {
        return {.server = url, .directory = directory / "queue", .first_retry = 5ms};
    }

    json Summary() const {
        return BugReports::Summary({{"created", "2026-12-23T15:04:05Z"},
                                    {"game", {{"title", "Lychee Kart"}, {"switch2", true}}}});
    }

    Tests::TempDir directory{"lichii-report-upload"};
    std::filesystem::path zip = directory / "lichii-bug-test.zip";
    std::string content;
};

} // Anonymous namespace

TEST_CASE("A bug report goes only to a safe address", "[frontend_common][report_upload]") {
    using BugReports::CheckedServer;
    REQUIRE(CheckedServer("https://bugs.example.org/") == "https://bugs.example.org");
    REQUIRE(CheckedServer("http://127.0.0.1:8770") == "http://127.0.0.1:8770");
    for (const char* const url :
         {"", "http://bugs.example.org", "http://127.0.0.1.example.org", "https://", "ftp://a",
          "bugs.example.org", "https://user@example.org", "https://example.org/path"}) {
        INFO(url);
        REQUIRE(CheckedServer(url).empty());
    }
}

TEST_CASE("A report's summary keeps to the server's limits", "[frontend_common][report_upload]") {
    std::string title;
    for (int i = 0; i < 300; ++i) {
        title += "\u00e9";
    }
    const json summary = BugReports::Summary(
        {{"created", "2026-12-23T15:04:05Z"},
         {"description", "Road went pink"},
         {"build", {{"tag", "build-731"}, {"scm_rev", "0d1788a"}, {"branch", "nx2"}}},
         {"system", {{"os", "Windows 11"}, {"cpu", "secret"}}},
         {"game", {{"title", title}, {"program_id", "0400486024DEC000"}, {"switch2", true}}},
         {"gpu", nullptr},
         {"state", "stuck"}});
    REQUIRE(summary["schema"] == 1);
    REQUIRE(summary["kind"] == "manual");
    REQUIRE(summary["build"]["commit"] == "0d1788a");
    REQUIRE(summary["platform"]["os_version"] == "Windows 11");
    REQUIRE(summary["game"]["title"].get<std::string>().size() == 400);
    REQUIRE(summary["gpu"].is_null());
    REQUIRE(summary["state"] == "stuck");
    REQUIRE(summary.dump().find("secret") == std::string::npos);
}

TEST_CASE("A report arrives whole, and its ZIP goes after that",
          "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    Updates updates;
    const auto options = setup.Options(server.Url());
    BugReports::Queue queue{options, updates.Listener()};
    queue.Add(setup.zip, setup.Summary());
    const auto sent = updates.Wait(State::Sent);
    REQUIRE(sent);
    REQUIRE(sent->id == "LR-7K3M-0001");
    REQUIRE(server.Received() == setup.content);
    REQUIRE(server.last_summary["file"]["bytes"] == setup.content.size());
    REQUIRE_FALSE(std::filesystem::exists(setup.zip));
    const auto reports = BugReports::SentReports(options.directory);
    REQUIRE(reports.size() == 1);
    REQUIRE(reports[0].id == "LR-7K3M-0001");
    REQUIRE(reports[0].game == "Lychee Kart");
}

TEST_CASE("Failed parts are sent again", "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    int requests = 0;
    server.fail = [&](const httplib::Request& request, httplib::Response& response) {
        if (request.method != "PUT" || ++requests % 2 == 0) {
            return false;
        }
        FakeServer::Refuse(response, requests % 3 == 0 ? 422 : 503,
                           requests % 3 == 0 ? "part_mismatch" : "not_accepting");
        return true;
    };
    Updates updates;
    BugReports::Queue queue{setup.Options(server.Url()), updates.Listener()};
    queue.Add(setup.zip, setup.Summary());
    REQUIRE(updates.Wait(State::Sent));
    REQUIRE(server.Received() == setup.content);
}

TEST_CASE("An unfinished upload goes on after a restart", "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    server.fail = [](const httplib::Request& request, httplib::Response& response) {
        if (request.method != "PUT" || !request.path.ends_with("/2")) {
            return false;
        }
        FakeServer::Refuse(response, 503, "not_accepting");
        return true;
    };
    const auto options = setup.Options(server.Url());
    {
        Updates updates;
        BugReports::Queue queue{options, updates.Listener()};
        queue.Add(setup.zip, setup.Summary());
        const auto waiting = updates.Wait(State::Waiting);
        REQUIRE(waiting);
        REQUIRE(waiting->problem == Problem::Busy);
        REQUIRE(waiting->id == "LR-7K3M-0001");
    }
    REQUIRE(std::filesystem::exists(setup.zip));
    {
        std::scoped_lock lock{server.mutex};
        server.fail = nullptr;
    }
    Updates updates;
    BugReports::Queue queue{options, updates.Listener()};
    const auto sent = updates.Wait(State::Sent);
    REQUIRE(sent);
    REQUIRE(sent->id == "LR-7K3M-0001");
    REQUIRE(server.Received() == setup.content);
    REQUIRE(server.Count("PUT /v1/reports/LR-7K3M-0001/parts/0") == 1);
}

TEST_CASE("A report waits while there is no connection", "[frontend_common][report_upload]") {
    const Setup setup;
    std::string dead;
    {
        FakeServer server;
        dead = server.Url();
    }
    Updates updates;
    BugReports::Queue queue{setup.Options(dead), updates.Listener()};
    queue.Add(setup.zip, setup.Summary());
    const auto waiting = updates.Wait(State::Waiting);
    REQUIRE(waiting);
    REQUIRE(waiting->problem == Problem::Offline);
    REQUIRE(waiting->id.empty());
    REQUIRE(std::filesystem::exists(setup.zip));
}

TEST_CASE("A report the server lost is made again once", "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    bool always = false;
    SECTION("and arrives") {}
    SECTION("then given up") {
        always = true;
    }
    bool lost = false;
    server.fail = [&](const httplib::Request& request, httplib::Response&) {
        if (request.path.ends_with("/parts/1") && (always || !lost)) {
            lost = true;
            server.reports.clear();
        }
        return false;
    };
    Updates updates;
    BugReports::Queue queue{setup.Options(server.Url()), updates.Listener()};
    queue.Add(setup.zip, setup.Summary());
    if (always) {
        const auto failed = updates.Wait(State::Failed);
        REQUIRE(failed);
        REQUIRE(failed->problem == Problem::Refused);
        REQUIRE(std::filesystem::exists(setup.zip));
        {
            std::scoped_lock lock{server.mutex};
            server.fail = nullptr;
        }
        queue.Retry(setup.zip);
    }
    const auto sent = updates.Wait(State::Sent);
    REQUIRE(sent);
    REQUIRE(sent->id == (always ? "LR-7K3M-0003" : "LR-7K3M-0002"));
    REQUIRE(server.Received() == setup.content);
}

TEST_CASE("A report over the server's limit is given back", "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    server.fail = [](const httplib::Request&, httplib::Response& response) {
        response.status = 413;
        response.set_content(R"({"error":{"code":"too_large","message":"","max_bytes":3000}})",
                             "application/json");
        return true;
    };
    Updates updates;
    BugReports::Queue queue{setup.Options(server.Url()), updates.Listener()};
    queue.Add(setup.zip, setup.Summary());
    const auto failed = updates.Wait(State::Failed);
    REQUIRE(failed);
    REQUIRE(failed->problem == Problem::TooLarge);
    REQUIRE(failed->max_bytes == 3000);
    REQUIRE(std::filesystem::exists(setup.zip));
}

TEST_CASE("A cancelled report is deleted on the server and kept on the PC",
          "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    server.fail = [](const httplib::Request& request, httplib::Response& response) {
        if (request.method != "PUT") {
            return false;
        }
        FakeServer::Refuse(response, 503, "not_accepting");
        return true;
    };
    Updates updates;
    const auto options = setup.Options(server.Url());
    BugReports::Queue queue{options, updates.Listener()};
    queue.Add(setup.zip, setup.Summary());
    REQUIRE(updates.Wait(State::Waiting));
    queue.Cancel(setup.zip);
    REQUIRE(updates.Wait(State::Cancelled));
    const auto until = std::chrono::steady_clock::now() + 20s;
    while (server.Count("DELETE /v1/reports/LR-7K3M-0001") == 0 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(5ms);
    }
    {
        std::scoped_lock lock{server.mutex};
        REQUIRE(server.reports.empty());
    }
    REQUIRE(std::filesystem::exists(setup.zip));
}

TEST_CASE("A report cancelled just before Lichii closes is not sent later",
          "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    server.fail = [](const httplib::Request& request, httplib::Response&) {
        if (request.method == "PUT") {
            std::this_thread::sleep_for(300ms);
        }
        return false;
    };
    const auto options = setup.Options(server.Url());
    {
        Updates updates;
        BugReports::Queue queue{options, updates.Listener()};
        queue.Add(setup.zip, setup.Summary());
        const auto until = std::chrono::steady_clock::now() + 20s;
        while (server.Count("PUT /v1/reports/LR-7K3M-0001/parts/0") == 0 &&
               std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(5ms);
        }
        queue.Cancel(setup.zip);
    }
    Updates updates;
    BugReports::Queue queue{options, updates.Listener()};
    const auto until = std::chrono::steady_clock::now() + 20s;
    while (server.Count("DELETE /v1/reports/LR-7K3M-0001") == 0 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(5ms);
    }
    {
        std::scoped_lock lock{server.mutex};
        REQUIRE(server.reports.empty());
    }
    REQUIRE(server.Count("POST /v1/reports/LR-7K3M-0001/complete") == 0);
    REQUIRE(std::filesystem::exists(setup.zip));
}

TEST_CASE("A report is either sent or cancelled, never half of each",
          "[frontend_common][report_upload]") {
    for (int i = 0; i < 60; ++i) {
        INFO(i);
        const Setup setup;
        FakeServer server;
        Updates updates;
        BugReports::Queue queue{setup.Options(server.Url()), updates.Listener()};
        queue.Add(setup.zip, setup.Summary());
        const auto until = std::chrono::steady_clock::now() + 20s;
        while (server.Received().empty() && std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::microseconds{i * 20});
        queue.Cancel(setup.zip);
        const auto end = updates.WaitAny({State::Sent, State::Cancelled});
        REQUIRE(end);
        if (end->state == State::Sent) {
            REQUIRE_FALSE(std::filesystem::exists(setup.zip));
            REQUIRE_FALSE(server.Received().empty());
            continue;
        }
        REQUIRE(std::filesystem::exists(setup.zip));
        while (!server.Received().empty() && std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
        }
        REQUIRE(server.Received().empty());
    }
}

TEST_CASE("A refused delete of a cancelled report is kept for later",
          "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    server.fail = [](const httplib::Request& request, httplib::Response& response) {
        if (request.method == "PUT") {
            FakeServer::Refuse(response, 503, "not_accepting");
            return true;
        }
        if (request.method == "DELETE") {
            response.status = 403;
            return true;
        }
        return false;
    };
    const auto options = setup.Options(server.Url());
    {
        Updates updates;
        BugReports::Queue queue{options, updates.Listener()};
        queue.Add(setup.zip, setup.Summary());
        REQUIRE(updates.Wait(State::Waiting));
        queue.Cancel(setup.zip);
        REQUIRE(server.WaitCount("DELETE /v1/reports/LR-7K3M-0001", 1));
    }
    {
        std::scoped_lock lock{server.mutex};
        server.fail = nullptr;
    }
    Updates updates;
    BugReports::Queue queue{options, updates.Listener()};
    REQUIRE(server.WaitCount("DELETE /v1/reports/LR-7K3M-0001", 2));
    std::scoped_lock lock{server.mutex};
    REQUIRE(server.reports.empty());
}

TEST_CASE("A cancel that can't be saved still leaves nothing to send later",
          "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    server.fail = [](const httplib::Request& request, httplib::Response& response) {
        if (request.method != "PUT") {
            return false;
        }
        FakeServer::Refuse(response, 503, "not_accepting");
        return true;
    };
    const auto options = setup.Options(server.Url());
    const auto record = options.directory / "lichii-bug-test.json";
    {
        Updates updates;
        BugReports::Queue queue{options, updates.Listener()};
        queue.Add(setup.zip, setup.Summary());
        REQUIRE(updates.Wait(State::Waiting));
        // A folder in its place keeps the mark from being written.
        std::filesystem::create_directories(options.directory / "lichii-bug-test.json.cancelled" /
                                            "x");
        queue.Cancel(setup.zip);
        REQUIRE_FALSE(std::filesystem::exists(record));
        REQUIRE(server.WaitCount("DELETE /v1/reports/LR-7K3M-0001", 1));
    }
    REQUIRE(std::filesystem::exists(setup.zip));
}

#ifndef _WIN32
TEST_CASE("A cancel that can't be saved is not undone by a save already running",
          "[frontend_common][report_upload]") {
    const Setup setup;
    FakeServer server;
    const auto options = setup.Options(server.Url());
    const auto record = options.directory / "lichii-bug-test.json";
    const auto partial = options.directory / "lichii-bug-test.json.partial";
    server.fail = [&](const httplib::Request& request, httplib::Response& response) {
        if (request.method == "DELETE") {
            FakeServer::Refuse(response, 503, "not_accepting");
            return true;
        }
        // Saving the new ID waits until something reads this pipe.
        if (request.method == "POST" && request.path == "/v1/reports") {
            mkfifo(partial.c_str(), 0600);
        }
        return false;
    };
    Updates updates;
    BugReports::Queue queue{options, updates.Listener()};
    queue.Add(setup.zip, setup.Summary());
    REQUIRE(server.WaitCount("POST /v1/reports", 1));
    std::this_thread::sleep_for(200ms);
    std::filesystem::create_directories(options.directory / "lichii-bug-test.json.cancelled" / "x");
    std::thread cancel{[&] { queue.Cancel(setup.zip); }};
    std::this_thread::sleep_for(200ms);
    const int pipe = open(partial.c_str(), O_RDONLY | O_NONBLOCK);
    cancel.join();
    const bool deleted = server.WaitCount("DELETE /v1/reports/LR-7K3M-0001", 1);
    close(pipe);
    REQUIRE(deleted);
    REQUIRE_FALSE(std::filesystem::exists(record));
    REQUIRE(std::filesystem::exists(setup.zip));
}
#endif
