// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <thread>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include "common/httplib.h"
#include "common/net/net.h"
#include "frontend_common/update_checker.h"

namespace {

Common::Net::Release MakeRelease(std::string tag, std::string filename) {
    const nlohmann::json json{
        {"tag_name", tag},
        {"name", "Lichii nx2 " + tag},
        {"prerelease", true},
        {"assets",
         {{{"browser_download_url",
            "https://github.com/zortos293/Lichii/releases/download/" + tag + "/" + filename}}}},
    };
    return Common::Net::Release::FromJson(json, "https://api.github.com", "zortos293/Lichii")
        .value();
}

} // namespace

TEST_CASE("Lichii updates compare build numbers, not tag strings", "[updater]") {
    const auto releases = std::array{
        MakeRelease("build-9", "lichii-windows-x86_64.zip"),
        MakeRelease("build-100", "lichii-windows-x86_64.zip"),
        MakeRelease("build-99", "lichii-windows-x86_64.zip"),
    };
    const auto update = UpdateChecker::SelectUpdate(releases, "build-70", "windows-x86_64");
    REQUIRE(update);
    CHECK(update->tag == "build-100");
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-100", "windows-x86_64"));
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-101", "windows-x86_64"));
    CHECK_FALSE(UpdateChecker::SelectUpdate({}, "build-70", "windows-x86_64"));
}

TEST_CASE("Lichii ignores dev builds and malformed release tags", "[updater]") {
    const std::string tag =
        GENERATE("", "nx2", "v0.2.0", "abc123-nx2", "nx2-build-71", "build-", "build-0", "build--1",
                 "build-+71", "build-71junk", "build- 71", "build-18446744073709551616");
    const auto releases = std::array{MakeRelease("build-71", "lichii-windows-x86_64.zip")};
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, tag, "windows-x86_64"));
    auto invalid = releases;
    invalid[0].tag = tag;
    invalid[0].assets = {"https://github.com/zortos293/Lichii/releases/download/" + tag +
                         "/lichii-windows-x86_64.zip"};
    CHECK_FALSE(UpdateChecker::SelectUpdate(invalid, "build-70", "windows-x86_64"));
}

TEST_CASE("Only builds with a release tag and platform compare against releases", "[updater]") {
    CHECK(UpdateChecker::IsReleaseBuild("build-71", "windows-x86_64"));
    CHECK(UpdateChecker::IsReleaseBuild("build-260", "linux-x86_64-pgo"));
    CHECK_FALSE(UpdateChecker::IsReleaseBuild("build-71", ""));
    const std::string tag =
        GENERATE("", "nx2", "abc1234567-nx2", "build-", "build-0", "build-71junk");
    CHECK_FALSE(UpdateChecker::IsReleaseBuild(tag, "windows-x86_64"));
}

TEST_CASE("A build newer than every release is never offered an older one", "[updater]") {
    const auto releases = std::array{
        MakeRelease("build-250", "lichii-windows-x86_64.zip"),
        MakeRelease("build-249", "lichii-windows-x86_64.zip"),
    };
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-260", "windows-x86_64"));
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-250", "windows-x86_64"));
    const auto update = UpdateChecker::SelectUpdate(releases, "build-249", "windows-x86_64");
    REQUIRE(update);
    CHECK(update->tag == "build-250");
}

TEST_CASE("Lichii selects only the matching platform and PGO variant", "[updater]") {
    const std::string platform =
        GENERATE("windows-x86_64", "windows-x86_64-pgo", "linux-x86_64", "linux-x86_64-pgo",
                 "linux-aarch64", "linux-aarch64-pgo", "macos-arm64");
    auto release = MakeRelease("build-71", "unrelated.zip");
    for (const auto name :
         {"windows-x86_64.zip", "windows-x86_64-pgo.zip", "linux-x86_64.tar.gz",
          "linux-x86_64-pgo.tar.gz", "linux-aarch64.tar.gz", "linux-aarch64-pgo.tar.gz",
          "macos-arm64.zip", "linux-x86_64.AppImage", "linux-x86_64-pgo.AppImage",
          "linux-aarch64.AppImage", "linux-aarch64-pgo.AppImage"}) {
        release.assets.push_back(
            "https://github.com/zortos293/Lichii/releases/download/build-71/lichii-" +
            std::string{name});
    }
    const auto selected = release.GetPlatformAssets(platform);
    REQUIRE(selected.size() == 1);
    CHECK(selected[0].filename ==
          "lichii-" + platform + (platform.starts_with("linux-") ? ".AppImage" : ".zip"));
    CHECK(selected[0].url == "https://github.com");
    CHECK(selected[0].path ==
          "/zortos293/Lichii/releases/download/build-71/" + selected[0].filename);
    CHECK_FALSE(release.GetPlatformAssets("android-arm64").size());
    CHECK_FALSE(release.GetPlatformAssets("").size());
}

TEST_CASE("Lichii skips releases without its asset and falls back to Linux archives", "[updater]") {
    const auto releases = std::array{
        MakeRelease("build-73", "lichii-linux-x86_64.AppImage"),
        MakeRelease("build-71", "lichii-linux-x86_64-pgo.tar.gz"),
        MakeRelease("build-72", "lichii-linux-aarch64-pgo.AppImage"),
    };
    const auto update = UpdateChecker::SelectUpdate(releases, "build-70", "linux-x86_64");
    REQUIRE(update);
    CHECK(update->tag == "build-73");
    CHECK(update->GetPlatformAssets("linux-x86_64")[0].filename == "lichii-linux-x86_64.AppImage");
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-70", "windows-x86_64"));

    const auto archive = UpdateChecker::SelectUpdate(releases, "build-70", "linux-x86_64-pgo",
                                                     Common::Net::LinuxPackage::Archive);
    REQUIRE(archive);
    CHECK(archive->tag == "build-71");
    CHECK(archive->GetPlatformAssets("linux-x86_64-pgo", Common::Net::LinuxPackage::Archive)[0]
              .filename == "lichii-linux-x86_64-pgo.tar.gz");
}

TEST_CASE("PGO builds fall back to the standard asset, standard builds never get PGO", "[updater]") {
    auto release = MakeRelease("build-71", "lichii-windows-x86_64.zip");
    const auto pgo = release.GetPlatformAssets("windows-x86_64-pgo");
    REQUIRE(pgo.size() == 1);
    CHECK(pgo[0].name == "Standard");
    CHECK(pgo[0].filename == "lichii-windows-x86_64.zip");

    release.assets.push_back(
        "https://github.com/zortos293/Lichii/releases/download/build-71/lichii-windows-x86_64-pgo.zip");
    const auto preferred = release.GetPlatformAssets("windows-x86_64-pgo");
    REQUIRE(preferred.size() == 1);
    CHECK(preferred[0].name == "PGO");
    CHECK(preferred[0].filename == "lichii-windows-x86_64-pgo.zip");
    CHECK(release.GetPlatformAssets("windows-x86_64")[0].filename == "lichii-windows-x86_64.zip");

    const auto pgo_only = MakeRelease("build-72", "lichii-windows-x86_64-pgo.zip");
    CHECK(pgo_only.GetPlatformAssets("windows-x86_64").empty());
    CHECK_FALSE(UpdateChecker::SelectUpdate(std::array{pgo_only}, "build-70", "windows-x86_64"));
    CHECK(UpdateChecker::SelectUpdate(std::array{pgo_only}, "build-70", "windows-x86_64-pgo"));
    CHECK(release.GetPlatformAssets("macos-arm64-pgo").empty());
}

TEST_CASE("Linux installs only get the package they were installed from", "[updater]") {
    auto release = MakeRelease("build-71", "lichii-linux-x86_64.AppImage");
    release.assets.push_back(
        "https://github.com/zortos293/Lichii/releases/download/build-71/lichii-linux-x86_64.tar.gz");
    CHECK(release.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::AppImage)[0]
              .filename == "lichii-linux-x86_64.AppImage");
    CHECK(release.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::Archive)[0]
              .filename == "lichii-linux-x86_64.tar.gz");

    const auto appimage_only = MakeRelease("build-72", "lichii-linux-x86_64.AppImage");
    CHECK(appimage_only.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::Archive)
              .empty());
}

TEST_CASE("Linux ARM64 PGO installs update to the newer standard package", "[updater]") {
    using Common::Net::LinuxPackage;
    const auto package = GENERATE(LinuxPackage::AppImage, LinuxPackage::Archive);
    const std::string extension = package == LinuxPackage::AppImage ? ".AppImage" : ".tar.gz";
    const std::string other_extension =
        package == LinuxPackage::AppImage ? ".tar.gz" : ".AppImage";
    const auto releases = std::array{
        MakeRelease("build-501", "lichii-linux-aarch64-pgo" + extension),
        MakeRelease("build-502", "lichii-linux-aarch64" + extension),
        MakeRelease("build-503", "lichii-linux-x86_64-pgo" + extension),
        MakeRelease("build-504", "lichii-linux-aarch64" + other_extension),
    };
    const auto update = UpdateChecker::SelectUpdate(releases, "build-500", "linux-aarch64-pgo",
                                                    package);
    REQUIRE(update);
    CHECK(update->tag == "build-502");
    const auto assets = update->GetPlatformAssets("linux-aarch64-pgo", package);
    REQUIRE(assets.size() == 1);
    CHECK(assets[0].name == "Standard");
    CHECK(assets[0].filename == "lichii-linux-aarch64" + extension);
}

TEST_CASE("Asset digest and size come from the release JSON", "[updater]") {
    const std::string sha(64, 'A');
    const nlohmann::json json{
        {"tag_name", "build-71"},
        {"assets",
         {{{"browser_download_url",
            "https://github.com/zortos293/Lichii/releases/download/build-71/"
            "lichii-windows-x86_64.zip"},
           {"size", u64{1234}},
           {"digest", "sha256:" + sha}},
          {{"browser_download_url",
            "https://github.com/zortos293/Lichii/releases/download/build-71/"
            "lichii-linux-x86_64.AppImage"},
           {"size", u64{5}},
           {"digest", "sha256:zz"}},
          {{"browser_download_url",
            "https://github.com/zortos293/Lichii/releases/download/build-71/"
            "lichii-linux-x86_64.tar.gz"},
           {"digest", "md5:abc"}}}},
    };
    const auto release =
        Common::Net::Release::FromJson(json, "https://api.github.com", "zortos293/Lichii").value();
    const auto windows = release.GetPlatformAssets("windows-x86_64");
    REQUIRE(windows.size() == 1);
    CHECK(windows[0].sha256 == std::string(64, 'a'));
    CHECK(windows[0].size == 1234);
    const auto appimage = release.GetPlatformAssets("linux-x86_64");
    REQUIRE(appimage.size() == 1);
    CHECK(appimage[0].sha256.empty());
    CHECK(appimage[0].size == 5);
    const auto archive =
        release.GetPlatformAssets("linux-x86_64", Common::Net::LinuxPackage::Archive);
    REQUIRE(archive.size() == 1);
    CHECK(archive[0].sha256.empty());
    CHECK(archive[0].size == 0);
}

TEST_CASE("Failed release requests are classified by status", "[updater]") {
    CHECK(UpdateChecker::ClassifyFailure(403) == UpdateChecker::Failure::RateLimited);
    CHECK(UpdateChecker::ClassifyFailure(429) == UpdateChecker::Failure::RateLimited);
    CHECK(UpdateChecker::ClassifyFailure(404) == UpdateChecker::Failure::Http);
    CHECK(UpdateChecker::ClassifyFailure(500) == UpdateChecker::Failure::Http);
    CHECK(UpdateChecker::ClassifyFailure(0) == UpdateChecker::Failure::Network);
    CHECK(UpdateChecker::ClassifyFailure(200) == UpdateChecker::Failure::Network);
}

TEST_CASE("Lichii does not select Eden or lookalike download URLs", "[updater]") {
    const std::string url = GENERATE(
        "https://github.com/eden-emu/eden/releases/download/build-71/lichii-windows-x86_64.zip",
        "https://github.com/zortos293/Lichii/releases/download/build-70/lichii-windows-x86_64.zip",
        "https://github.com/zortos293/Lichii/releases/download/build-71/"
        "not-lichii-windows-x86_64.zip",
        "https://github.com.example.com/zortos293/Lichii/releases/download/build-71/"
        "lichii-windows-x86_64.zip");
    auto release = MakeRelease("build-71", "lichii-windows-x86_64.zip");
    release.assets = {url};
    CHECK(release.GetPlatformAssets("windows-x86_64").empty());
}

TEST_CASE("GitHub failures and invalid JSON produce no releases", "[updater]") {
    const std::string_view json =
        GENERATE("", "not JSON", R"({"message":"API rate limit exceeded"})", "null", "[]",
                 R"([{"tag_name":42}])", R"([{"tag_name":"build-71","assets":null}])",
                 R"([{"tag_name":"build-71","draft":true}])");
    CHECK(Common::Net::Release::ListFromJson(json, "https://api.github.com", "zortos293/Lichii")
              .empty());
}

TEST_CASE("GitHub optional fields can be null or missing", "[updater]") {
    const std::string_view json = R"([{"tag_name":"build-71","name":null,"body":null}])";
    const auto releases =
        Common::Net::Release::ListFromJson(json, "https://api.github.com", "zortos293/Lichii");
    REQUIRE(releases.size() == 1);
    CHECK(releases[0].title == "build-71");
    CHECK(releases[0].assets.empty());
    CHECK(releases[0].html_url == "https://github.com/zortos293/Lichii/releases/tag/build-71");
}

TEST_CASE("Release requests handle HTTP failures without throwing", "[updater]") {
    const int status = GENERATE(200, 403, 429, 500);
    httplib::Server server;
    server.Get("/releases", [status](const httplib::Request& request, httplib::Response& response) {
        response.status =
            request.get_header_value("User-Agent") == "Lichii" &&
                    request.get_header_value("Accept") == "application/vnd.github+json"
                ? status
                : 400;
        response.set_content("[]", "application/json");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    const std::jthread listener([&server](std::stop_token stop) {
        const std::stop_callback stop_server(stop, [&server] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    const auto response =
        Common::Net::MakeRequest("http://127.0.0.1:" + std::to_string(port), "/releases");
    CHECK(response.has_value() == (status == 200));
}

namespace {

constexpr std::string_view NightlyCommit = "1111111111111111111111111111111111111111";
constexpr std::string_view OtherCommit = "2222222222222222222222222222222222222222";

Common::Net::Release MakeNightly(std::string_view commit,
                                 std::string filename = "lichii-windows-x86_64.zip") {
    const nlohmann::json json{
        {"tag_name", "nightly"},
        {"name", "Lichii nightly"},
        {"prerelease", true},
        {"body", fmt::format("Nightly build of `nx2` at {}.", commit)},
        {"assets",
         {{{"browser_download_url",
            "https://github.com/zortos293/Lichii/releases/download/nightly/" + filename}}}},
    };
    return Common::Net::Release::FromJson(json, "https://api.github.com", "zortos293/Lichii")
        .value();
}

} // namespace

TEST_CASE("Build-N tags are Stable and the nightly tag is Nightly", "[updater]") {
    CHECK(UpdateChecker::ChannelOfTag("build-71") == UpdateChecker::Channel::Stable);
    CHECK(UpdateChecker::ChannelOfTag("nightly") == UpdateChecker::Channel::Nightly);
    CHECK_FALSE(UpdateChecker::ChannelOfTag("Nightly"));
    CHECK_FALSE(UpdateChecker::ChannelOfTag("nightly-1"));
    CHECK(UpdateChecker::IsReleaseBuild("nightly", "linux-x86_64"));
    CHECK_FALSE(UpdateChecker::IsReleaseBuild("nightly", ""));
    CHECK(UpdateChecker::IsChannelSwitch("nightly", "build-596"));
    CHECK(UpdateChecker::IsChannelSwitch("build-596", "nightly"));
    CHECK_FALSE(UpdateChecker::IsChannelSwitch("build-596", "build-597"));
    CHECK_FALSE(UpdateChecker::IsChannelSwitch("nightly", "nightly"));
}

TEST_CASE("A release's commit comes from its notes, else from a SHA target", "[updater]") {
    CHECK(MakeNightly(NightlyCommit).commit == NightlyCommit);

    nlohmann::json json{{"tag_name", "build-596"},
                        {"target_commitish", std::string{OtherCommit}},
                        {"body", "Automatic build of `nx2` at " + std::string{NightlyCommit}}};
    const auto from_notes = Common::Net::Release::FromJson(json, "https://api.github.com", "r");
    REQUIRE(from_notes);
    CHECK(from_notes->commit == NightlyCommit);

    json["body"] = "Notes without a commit; a longer hex run " + std::string{NightlyCommit} + "a";
    const auto from_target = Common::Net::Release::FromJson(json, "https://api.github.com", "r");
    REQUIRE(from_target);
    CHECK(from_target->commit == OtherCommit);

    json["target_commitish"] = "nx2";
    const auto unknown = Common::Net::Release::FromJson(json, "https://api.github.com", "r");
    REQUIRE(unknown);
    CHECK(unknown->commit.empty());
}

TEST_CASE("A nightly build is offered the nightly of another commit", "[updater]") {
    const auto nightly = MakeNightly(NightlyCommit);
    const auto update =
        UpdateChecker::SelectNightly(nightly, "nightly", OtherCommit, "windows-x86_64");
    REQUIRE(update);
    CHECK(update->tag == "nightly");
    CHECK_FALSE(UpdateChecker::IsChannelSwitch("nightly", update->tag));
    CHECK_FALSE(UpdateChecker::SelectNightly(nightly, "nightly", NightlyCommit, "windows-x86_64"));
    CHECK_FALSE(UpdateChecker::SelectNightly(nightly, "nightly", OtherCommit, "macos-arm64"));
    CHECK_FALSE(UpdateChecker::SelectNightly(MakeNightly("unknown"), "nightly", OtherCommit,
                                             "windows-x86_64"));
    CHECK_FALSE(UpdateChecker::SelectNightly(nightly, "", OtherCommit, "windows-x86_64"));
    auto other_tag = nightly;
    other_tag.tag = "build-700";
    CHECK_FALSE(UpdateChecker::SelectNightly(other_tag, "nightly", OtherCommit, "windows-x86_64"));
}

TEST_CASE("Switching channels offers the other channel's newest build as a switch", "[updater]") {
    const auto nightly = MakeNightly(NightlyCommit, "lichii-linux-x86_64.tar.gz");
    const auto to_nightly = UpdateChecker::SelectNightly(
        nightly, "build-596", OtherCommit, "linux-x86_64", Common::Net::LinuxPackage::Archive);
    REQUIRE(to_nightly);
    CHECK(UpdateChecker::IsChannelSwitch("build-596", to_nightly->tag));
    CHECK_FALSE(UpdateChecker::SelectNightly(nightly, "build-596", NightlyCommit, "linux-x86_64",
                                             Common::Net::LinuxPackage::Archive));

    // Stable never offers the nightly, and a nightly build gets the newest stable release even
    // when its number is lower than the run that built the nightly.
    const auto releases = std::array{
        MakeRelease("build-596", "lichii-linux-x86_64.tar.gz"),
        MakeRelease("build-457", "lichii-linux-x86_64.tar.gz"),
        nightly,
    };
    const auto stable = UpdateChecker::SelectUpdate(releases, "nightly", "linux-x86_64",
                                                    Common::Net::LinuxPackage::Archive);
    REQUIRE(stable);
    CHECK(stable->tag == "build-596");
    CHECK(UpdateChecker::IsChannelSwitch("nightly", stable->tag));
    CHECK_FALSE(UpdateChecker::SelectUpdate(releases, "build-596", "linux-x86_64",
                                            Common::Net::LinuxPackage::Archive));
}

TEST_CASE("Skipping a nightly skips only that commit", "[updater]") {
    CHECK(UpdateChecker::SkipKey(MakeNightly(NightlyCommit)) ==
          "nightly@" + std::string{NightlyCommit});
    CHECK(UpdateChecker::SkipKey(MakeNightly(OtherCommit)) !=
          UpdateChecker::SkipKey(MakeNightly(NightlyCommit)));
    CHECK(UpdateChecker::SkipKey(MakeRelease("build-596", "lichii-windows-x86_64.zip")) ==
          "build-596");
}
