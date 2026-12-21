// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"
#include "tests/core/system_test_context.h"

namespace {

class NvMapWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

} // namespace

TEST_CASE("NVMap shares guest pages until the last handle owner releases them",
          "[core][nvdrv][nvmap_device_share]") {
    using namespace Service::Nvidia;
    using Devices::nvmap;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    NvMapWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT { process->Close(kernel); };
    auto& table = process->GetPageTable();
    Kernel::KProcessAddress heap{};
    constexpr u32 size = 0x4000;
    REQUIRE(table.SetMaxHeapSize(size).IsSuccess());
    REQUIRE(table.SetHeapSize(&heap, size).IsSuccess());

    NvCore::Container container{system.Host1x()};
    nvmap device{system, container};
    const auto session = container.OpenSession(process);
    constexpr DeviceFD fd = 1;
    device.OnOpen(session, fd);
    SCOPE_EXIT {
        device.OnClose(fd);
        container.CloseSession(session);
    };
    const auto allocate = [&]() -> u32 {
        nvmap::IocCreateParams create{};
        create.size = size;
        REQUIRE(device.IocCreate(create) == NvResult::Success);
        nvmap::IocAllocParams alloc{};
        alloc.handle = create.handle;
        alloc.address = GetInteger(heap);
        alloc.align = Kernel::PageSize;
        REQUIRE(device.IocAlloc(alloc, fd) == NvResult::Success);
        return create.handle;
    };
    const auto release = [&](u32 id) {
        nvmap::IocFreeParams free{};
        free.handle = id;
        REQUIRE(device.IocFree(free, fd) == NvResult::Success);
        CHECK(free.address == GetInteger(heap));
        CHECK(free.size == size);
    };
    const auto check_shares = [&](u16 count) {
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page{};
        REQUIRE(table.QueryInfo(&info, &page, heap).IsSuccess());
        CHECK(info.m_device_use_count == count);
        CHECK(info.m_attribute == (count ? Kernel::KMemoryAttribute::DeviceShared
                                         : Kernel::KMemoryAttribute::None));
        CHECK(info.m_permission == Kernel::KMemoryPermission::UserReadWrite);
        Kernel::KPageGroup group{kernel, table.GetBlockInfoManager()};
        constexpr auto owner = Kernel::ConvertToKMemoryPermission(Kernel::Svc::MemoryPermission::None);
        const auto result = table.LockForTransferMemory(&group, heap, size, owner);
        CHECK(result.raw == (count ? Kernel::ResultInvalidCurrentMemory : ResultSuccess).raw);
        if (result.IsSuccess()) {
            REQUIRE(table.UnlockForTransferMemory(heap, size, group).IsSuccess());
            group.Close(kernel);
        }
    };

    auto& file = container.GetNvMapFile();
    const u32 id = allocate();
    auto buffer = std::make_shared<Service::android::NvGraphicBuffer>();
    buffer->buffer_id = id;
    auto graphic = std::make_unique<Service::android::GraphicBuffer>(file, buffer);
    check_shares(1);
    SECTION("the guest releases first") {
        release(id);
        check_shares(1);
        graphic.reset();
    }
    SECTION("the display releases first") {
        graphic.reset();
        check_shares(1);
        release(id);
    }
    SECTION("a handle lookup outlives both releases") {
        auto held = file.GetHandle(id);
        REQUIRE(held);
        graphic.reset();
        release(id);
        check_shares(1);
        held.reset();
    }
    SECTION("another allocation of the same pages remains live") {
        const u32 other = allocate();
        check_shares(2);
        release(id);
        graphic.reset();
        check_shares(1);
        release(other);
    }
    CHECK_FALSE(file.GetHandle(id));
    check_shares(0);
}
