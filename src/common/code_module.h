// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>

#include "common/common_types.h"

namespace Common {

/// A program or library loaded in this process.
struct CodeModule {
    /// The file's name without its folder
    std::string name;
    u64 base;
    /// What matches it to its symbols: the ELF build ID, PDB GUID or Mach-O UUID in lowercase hex,
    /// as tools/nx2/symbolize.py --id takes it. Empty when the file has none.
    std::string build_id;
};

/// The module that holds a code address. Can wait for the module loader's lock.
[[nodiscard]] std::optional<CodeModule> CodeModuleAt(u64 address);

/// Lichii itself.
[[nodiscard]] std::optional<CodeModule> MainCodeModule();

} // namespace Common
