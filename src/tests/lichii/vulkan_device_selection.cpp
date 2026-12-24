// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "lichii/configuration/vulkan_device_selection.h"

namespace {

using Settings::RendererBackend;

Settings::SwitchableSetting<u32> MakeDeviceSetting(Settings::Linkage& linkage, u32 global_device) {
    Settings::SwitchableSetting<u32> setting{linkage, 0, "vulkan_device",
                                             Settings::Category::Renderer,
                                             Settings::Specialization::RuntimeList};
    setting.SetGlobal(true);
    setting.SetValue(global_device);
    return setting;
}

} // namespace

TEST_CASE("Global graphics save preserves stored Vulkan device when device list is empty",
          "[lichii][vulkan_device_selection]") {
    Settings::Linkage linkage{};
    auto vulkan_device = MakeDeviceSetting(linkage, 2);

    ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, true, true,
                                                    RendererBackend::Vulkan, -1);

    CHECK(vulkan_device.UsingGlobal());
    CHECK(vulkan_device.GetValue() == 2);
}

TEST_CASE("Global graphics save updates Vulkan device when a valid device is selected",
          "[lichii][vulkan_device_selection]") {
    Settings::Linkage linkage{};
    auto vulkan_device = MakeDeviceSetting(linkage, 0);

    ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, true, true,
                                                    RendererBackend::Vulkan, 1);

    CHECK(vulkan_device.UsingGlobal());
    CHECK(vulkan_device.GetValue() == 1);

    ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, true, true,
                                                    RendererBackend::Vulkan, 0);

    CHECK(vulkan_device.UsingGlobal());
    CHECK(vulkan_device.GetValue() == 0);
}

TEST_CASE("Per-game graphics save preserves stored Vulkan device when device list is empty",
          "[lichii][vulkan_device_selection]") {
    Settings::Linkage linkage{};
    auto vulkan_device = MakeDeviceSetting(linkage, 2);

    SECTION("Existing per-game override is preserved") {
        vulkan_device.SetGlobal(false);
        vulkan_device.SetValue(1);

        ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, false, true,
                                                        RendererBackend::Vulkan, -1);

        CHECK_FALSE(vulkan_device.UsingGlobal());
        CHECK(vulkan_device.GetValue() == 1);
        CHECK(vulkan_device.GetValue(true) == 2);
    }

    SECTION("Inherited global device stays global instead of resetting to default") {
        ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, false, true,
                                                        RendererBackend::Vulkan, -1);

        CHECK(vulkan_device.UsingGlobal());
        CHECK(vulkan_device.GetValue() == 2);
    }
}

TEST_CASE("Per-game graphics save writes valid Vulkan device override and restores global when needed",
          "[lichii][vulkan_device_selection]") {
    Settings::Linkage linkage{};
    auto vulkan_device = MakeDeviceSetting(linkage, 2);

    ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, false, true,
                                                    RendererBackend::Vulkan, 1);

    CHECK_FALSE(vulkan_device.UsingGlobal());
    CHECK(vulkan_device.GetValue() == 1);
    CHECK(vulkan_device.GetValue(true) == 2);

    ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, false, false,
                                                    RendererBackend::Vulkan, 0);

    CHECK(vulkan_device.UsingGlobal());
    CHECK(vulkan_device.GetValue() == 2);

    ConfigurationShared::ApplyVulkanDeviceSelection(vulkan_device, true, true,
                                                    RendererBackend::Null, 0);

    CHECK(vulkan_device.UsingGlobal());
    CHECK(vulkan_device.GetValue() == 2);
}
