# User Handbook - The Basics

## Introduction

Lichii is a very complicated piece of software, there are many knobs and toggles that can be configured. Most of these are invisible to normal users, however, power users may be able to leverage them to their advantage.

This handbook primarily describes such knobs and toggles. Normal configuration options are described within the emulator itself and will not be covered in detail.

## Requirements

The emulator is demanding on hardware and requires a mid-range or better PC/device (Switch 2 titles also need sufficient RAM and swap/pagefile; see [Troubleshooting](Troubleshoot.md)).

The CPU must support FMA for an optimal gameplay experience. The GPU needs to support Vulkan 1.1 ([compatibility list](https://vulkan.gpuinfo.org/)).

If your GPU doesn't support or is just behind by a minor version on Linux/*nix, see Mesa environment variables in [Graphics](Graphics.md#mesa-environment-variable-hacks).

## Releases and versions

Download releases only from Lichii's [GitHub Releases](https://github.com/zortos293/Lichii/releases):

- **Stable releases** (`Lichii YYYY.MM.N`, tagged `build-N`): Recommended for most users.
- **Nightly pre-releases** (tagged `nightly`): Automated builds from `nx2` containing the latest fixes and changes, with higher risk of regressions.

## User configuration

### Configuration directories

Lichii will store configuration files in the following directories:

- **Windows**: `%APPDATA%\lichii` (`config` and `cache` are subfolders of it).
- **Android**: Data is stored internally.
- **Linux, macOS, FreeBSD, Solaris, OpenBSD, HaikuOS**: `$XDG_DATA_HOME/lichii`, `$XDG_CACHE_HOME/lichii`, `$XDG_CONFIG_HOME/lichii`. If a variable is unset (or not an absolute path), the defaults are `$HOME/.local/share/lichii`, `$HOME/.cache/lichii` and `$HOME/.config/lichii`.

If a `user` directory is present, that will override all global configuration directories and the emulator will use the `user` directory instead. On Windows it must be next to `lichii.exe`; on other platforms it must be in the current working directory.

### Environment variables

Throughout the handbook, environment variables are mentioned. These are often either global (system wide) or local (set in a script, bound only to the current session). It's heavily recommended to use them in a local context only, as this allows you to rollback changes easily (if for example, there are regressions setting them).

The recommended way is to create a `.bat` file alongside the emulator `.exe`; contents of which could resemble something like:

```bat
set "__GL_THREADED_OPTIMIZATIONS=1"
set "SOME_OTHER_VAR=1"
lichii.exe
```

Android doesn't have a convenient way to set environment variables.

For other platforms, the recommended method is using a shell script:

```sh
export __GL_THREADED_OPTIMIZATIONS=1
export SOME_OTHER_VAR=1
./lichii
```

Then just running `chmod +x script.sh && source script.sh`.

## Compatibility list

After stopping a game in the desktop app, you can right-click it and choose **More > Submit compatibility report…** to send an opt-in report to the [Lichii compatibility site](https://lichii.zortos.me); see [Opt-in desktop compatibility reports](../compatibility-report.md). [EmuReady](https://www.emuready.com/) has more fine-grained compatibility information for multiple emulators/forks as well.
