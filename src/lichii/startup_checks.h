// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

constexpr char STARTUP_CHECK_ENV_VAR[] = "LICHII_DO_STARTUP_CHECKS";
constexpr char ENV_VAR_ENABLED_TEXT[] = "ON";

bool CheckEnvVars();
void StartupChecks(const char* arg0, bool* has_broken_vulkan, bool perform_vulkan_check);
