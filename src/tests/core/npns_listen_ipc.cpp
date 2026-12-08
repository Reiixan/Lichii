// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "core/hle/ipc.h"
#include "core/hle/service/npns/npns.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"
#include "tests/audio_core/sysmix_test_context.h"

TEST_CASE("NPNS accepts a PID-bearing ListenToMyApplicationId request", "[core][npns]") {
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };

    Service::ServerManager server{context.system};
    server.SkipLoop();
    const auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    const std::array factories{Service::NPNS::CreateUserService,
                               Service::NPNS::CreateSystemService};
    for (const auto create : factories) {
        const auto service = create(context.system);
        CAPTURE(service->GetServiceName());

        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::RequestWithContext);
        header.enable_handle_descriptor.Assign(true);
        header.data_size.Assign(10);
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(true);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        words[0] = header.raw_low;
        words[1] = header.raw_high;
        words[2] = handles.raw_high;
        words[8] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[10] = 26;

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service->InvokeRequest(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
        const auto* reply = request.CommandBuffer();
        REQUIRE(reply[4] == Common::MakeMagic('S', 'F', 'C', 'O'));
        CHECK(reply[6] == ResultSuccess.raw);
    }
}
