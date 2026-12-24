// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_data_broker.h"
#include "core/hle/service/am/frontend/applet_web_browser_types.h"
#include "core/hle/service/am/frontend/applets.h"
#include "core/hle/service/am/service/storage.h"
#include "tests/common/restore_eden_path.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Service::AM;
using namespace Service::AM::Frontend;

/// An offline page request, with a DocumentKind value longer than the applet's.
std::vector<u8> OfflineRequest(DocumentKind kind) {
    std::vector<u8> data(sizeof(WebArgHeader));
    WebArgHeader header{};
    header.shim_kind = ShimKind::Offline;
    const auto add = [&](WebArgInputTLVType type, const void* value, std::size_t value_size,
                         std::size_t size) {
        WebArgInputTLV tlv{};
        tlv.input_tlv_type = type;
        tlv.arg_data_size = static_cast<u16>(size);
        const std::size_t offset = data.size();
        data.resize(offset + sizeof(tlv) + size);
        std::memcpy(data.data() + offset, &tlv, sizeof(tlv));
        std::memcpy(data.data() + offset + sizeof(tlv), value, value_size);
        ++header.total_tlv_entries;
    };
    constexpr std::string_view path = "agreement.htdocs/index.html";
    constexpr u64 system_data_id = 0x0100000000000801;
    add(WebArgInputTLVType::DocumentPath, path.data(), path.size(), 0xC00);
    add(WebArgInputTLVType::DocumentKind, &kind, sizeof(kind), 0x100);
    add(WebArgInputTLVType::SystemDataID, &system_data_id, sizeof(system_data_id),
        sizeof(system_data_id));
    std::memcpy(data.data(), &header, sizeof(header));
    data.resize(0x2000);
    return data;
}

} // namespace

// Kirby and the Forgotten Land - Nintendo Switch 2 Edition shows its agreement with this applet, and
// its SDK aborts with 2162-0001 when the reply is not a WebCommonReturnValue.
TEST_CASE("The Switch 2 web applet replies with a web result", "[core][am][applets]") {
    struct Case {
        bool web_applet_disabled;
        LibraryAppletMode mode;
        DocumentKind kind;
        WebExitReason exit_reason;
    };
    constexpr std::array cases{
        Case{true, LibraryAppletMode::AllForeground, DocumentKind::OfflineHtmlPage,
             WebExitReason::EndButtonPressed},
        // Nothing shows a page that starts hidden, so the game must not wait for it.
        Case{false, LibraryAppletMode::AllForegroundInitiallyHidden, DocumentKind::SystemDataPage,
             WebExitReason::WindowClosed},
        Case{false, LibraryAppletMode::AllForegroundInitiallyHidden, DocumentKind{0xFFFFFFF0},
             WebExitReason::WindowClosed},
    };

    ScopedSystemTestContext environment;
    const auto previous_cache = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
    const bool previous_disable = Settings::values.disable_web_applet.GetValue();
    SCOPE_EXIT {
        Settings::values.disable_web_applet.SetValue(previous_disable);
        Tests::RestoreEdenPath(Common::FS::EdenPath::CacheDir, previous_cache);
    };
    // The applet extracts only the shared fonts that are missing, and there is no NAND to read.
    const auto cache = environment.Directory() / "cache";
    std::filesystem::create_directories(cache / "fonts");
    for (const char* const font :
         {"FontStandard", "FontChineseSimplified", "FontExtendedChineseSimplified",
          "FontChineseTraditional", "FontKorean", "FontNintendoExtended", "FontNintendoExtended2"}) {
        std::ofstream{cache / "fonts" / (std::string{font} + ".ttf")};
    }
    Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, cache);

    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    FrontendAppletHolder holder{system};
    holder.SetDefaultAppletsIfMissing();

    for (const Case& test : cases) {
        CAPTURE(test.web_applet_disabled, static_cast<u32>(test.kind));
        Settings::values.disable_web_applet.SetValue(test.web_applet_disabled);

        const auto applet =
            std::make_shared<Applet>(system, std::make_unique<Service::Process>(system), false);
        const auto broker = std::make_shared<AppletDataBroker>(system);
        applet->applet_id = static_cast<AppletId>(0x1000032);
        applet->caller_applet_broker = broker;
        const auto frontend = holder.GetApplet(applet, applet->applet_id, test.mode);
        REQUIRE(frontend != nullptr);

        broker->GetInData().Push(kernel, std::make_shared<IStorage>(
                                             system, std::vector<u8>(sizeof(CommonArguments))));
        broker->GetInData().Push(
            kernel, std::make_shared<IStorage>(system, OfflineRequest(test.kind)));
        frontend->Initialize();
        frontend->Execute();

        std::shared_ptr<IStorage> reply;
        REQUIRE(broker->GetOutData().Pop(kernel, &reply).IsSuccess());
        const auto data = reply->GetData();
        REQUIRE(data.size() == sizeof(WebCommonReturnValue));
        WebCommonReturnValue result;
        std::memcpy(&result, data.data(), sizeof(result));
        CHECK(result.exit_reason == test.exit_reason);
        CHECK(result.last_url_size == 0);
        CHECK(broker->GetOutData().Pop(kernel, &reply).IsError());
        CHECK(applet->is_completed);
    }
}
