# Quick Start

For downloads and upgrading from earlier installs, start with the [Lichii README](../../README.md#downloads-and-setup). Use only software and system files you are authorized to copy and use. Lichii does not provide games, keys or firmware, or download sources for them. Dumping from your own console does not by itself establish permission for every use.

## Windows

### Prerequisites

- The [latest Microsoft Visual C++ Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist?view=msvc-170#latest-supported-redistributable-version).
  - Lichii will not launch without it; see [Troubleshooting](./Troubleshoot.md) if it exits with no log.
- Firmware, keys, and games dumped from your console.

### Steps

1. Download a release from [GitHub Releases](https://github.com/zortos293/Lichii/releases) (see [The Basics](./Basics.md) and [Architectures](./Architectures.md)).
2. Extract the archive to the folder where you want to keep Lichii.
   - To run Lichii completely portable (storing all data next to the executable), create a `user` folder alongside `lichii.exe`.
3. Run `lichii.exe`.
   - An unsigned build may trigger a Windows SmartScreen prompt. Verify the download came from [GitHub Releases](https://github.com/zortos293/Lichii/releases) before deciding whether to run it.
4. Close the initial missing decryption keys notice with **OK**.
5. Go to **Tools > Install Decryption Keys** and select your `prod.keys` file.
6. Go to **Tools > Install Firmware** (**From Folder** or **From ZIP**) and select your firmware.
7. Add the folder containing your games to the library.
8. Configure your controller under **Emulation > Configure > Controls** and click **OK**.
9. Double-click a game to launch it.

## Steamdeck

### Prerequisites

- Firmware, keys, and games dumped from your console.

### Steps

1. Switch to SteamOS Desktop Mode.
2. Download the Linux x86_64 AppImage (or `.tar.gz`) from [GitHub Releases](https://github.com/zortos293/Lichii/releases) and save it somewhere accessible.
3. Launch the AppImage (confirm execution on first run if prompted), or if using the `.tar.gz` archive, extract it and run `lichii/lichii`.
4. If Lichii offers to import existing data from another installation, choose whether to import or start fresh.
5. Go to **Tools > Install Decryption Keys** and select your `prod.keys` file.
6. Go to **Tools > Install Firmware** (**From Folder** or **From ZIP**) and select your firmware.
7. Add your games directory, configure your controller, and launch a game.

## macOS

macOS support relies on MoltenVK (macOS 15 or newer on Apple Silicon).

Users on Apple Silicon Linux may also look at [Asahi Linux](https://wiki.gentoo.org/wiki/Project:Asahi/Guide) for KosmicKrisp support.

On Apple Silicon, Lichii defaults to Dynarmic (JIT) and offers an experimental
Hypervisor backend in the CPU settings. See [Architectures](Architectures.md) for its requirements.
The Linux NCE backend requires 4 KiB host pages, so it is unavailable in a typical Asahi Linux setup.

### Allowing Lichii to Run on macOS

Release macOS builds are ad-hoc signed rather than notarized, so macOS Gatekeeper blocks them on first launch.

You can either right-click `lichii.app` and choose **Open**, remove the quarantine attribute (`xattr -dr com.apple.quarantine lichii.app`), or approve it in System Settings:

1. Open **System Settings > Privacy & Security**.
2. Scroll down to the **Security** section and click **Open Anyway** next to the notice for Lichii.
3. Confirm **Open Anyway** and enter your administrator password when prompted.
