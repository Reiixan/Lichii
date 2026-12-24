# Symbols of released builds

Every `release-binaries` run keeps the files that turn a crash address into a function, file and line. The programs players download hold none of them.

```sh
tools/nx2/symbolize.py build-740 -p windows-x86_64 0x286f759
tools/nx2/symbolize.py nightly-2026-12-24 -p linux-x86_64-pgo --stack stack.txt
```

It needs `gh`, signed in, and `llvm-symbolizer` (LLVM 14 or newer). It runs on any system for every platform's symbols.

- **Build:** `build-N`, `nightly`, `nightly-YYYY-MM-DD`, a commit, or the version from the first line of a log.
- **Platform:** `windows-x86_64`, `windows-x86_64-pgo`, `linux-x86_64`, `linux-x86_64-pgo`, `linux-aarch64` or `macos-arm64`. PGO and standard builds of one commit have different addresses, and logs don't name the platform. A wrong one gives wrong functions, not an error.
- **Address:** a hex offset from where the module is loaded, as in Lichii's `Host crash` line. `eden-cli+0x10` names another program. `--stack` reads all `module+0x...` frames of a text file, or of standard input with `-`.
- **`--id`:** some commits are built more than once. The script then lists the builds; pick one by the ELF build ID (`readelf -n lichii`), the PDB GUID in a minidump's module list, or the Mach-O UUID.

## What is kept

| Platform | Files | Gives |
|---|---|---|
| Windows | `.pdb` and its `.exe`, which `llvm-symbolizer` needs to read it | Function, file, line, inlined calls |
| Linux | `.debug`, split off before `strip` | The same |
| macOS | `.debug`, made by `dsymutil` | The same |
| Android | Nothing: no workflow releases an Android build | |

Bundled libraries outside `src/` are built without line tables, so their frames show the function only.

The build job fails if a symbol file's ID is not that of the packaged program.

## Where, and for how long

- **All builds:** the `symbols-<platform>-<commit>-<ID>` artifact of the run, for 90 days, GitHub's maximum for a public repository. The run itself expires then too.
- **Stable builds:** also `symbols-<tag>-<platform>-<ID>.zip` in the draft release `symbols`, until someone deletes it. Only people with push access see a draft. Do not publish it. A release holds 1,000 files, about 160 builds.

Artifacts of public repositories and release files are free.

## Builds before this

Older Windows builds have a `symbols-windows-x86_64-<commit>` artifact without the programs. Put its `.pdb` files and the `.exe` files from the release zip in one folder and pass `--symbols <folder>`. Older Linux builds have no symbols. Older macOS programs still hold their function names.
