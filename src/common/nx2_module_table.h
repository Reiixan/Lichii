// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>
#include <string>

#include <fmt/format.h>

#include "common/code_module.h"

namespace Nx2Sampler {

/// The modules of a stack report's frames.
class ModuleTable {
public:
    /// The address as module+offset, or alone when it is in no module, such as JIT code.
    std::string Describe(u64 address) {
        const auto module = Common::CodeModuleAt(address);
        if (!module) {
            return fmt::format("(jit) {:#x}", address);
        }
        build_ids.try_emplace(module->name, module->build_id);
        return fmt::format("{}+{:#x}", module->name, address - module->base);
    }

    /// Each module with its build ID, to find its symbols.
    [[nodiscard]] std::string List() const {
        std::string text = "\nmodules, with their build ID, PDB GUID or UUID:\n";
        for (const auto& [name, id] : build_ids) {
            text += fmt::format("  {} {}\n", name, id.empty() ? "(none)" : id);
        }
        return text;
    }

private:
    std::map<std::string, std::string> build_ids;
};

} // namespace Nx2Sampler
