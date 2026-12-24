# AGENTS

See `docs/Coding.md` for technical coding guidance.

Keep comments to a reasonable level. Do not overexplain or add/remove comments from unrelated parts of the codebase.

## Game bug reports

Users report game bugs with Lichii logs (`eden_log.txt`, `eden_log.txt.old`). Each `Booting game: <program id>` line starts a session; the build is on the first line (`Lichii Version: ... | nx2-<sha>`). Known program ids:

| Program id | Game |
|---|---|
| 040074A01BF12000 | Donkey Kong Bananza |
| 040077201BE50000 | Kirby Air Riders |
| 0400B7C00933A000 | Pikmin 4 |
| 04007C6028AA8000 | Yoshi and the Mysterious Book (demo) |
| 0400D4201C6EA000 | Mario Tennis Fever |
| 0400E88025B1A000 | Star Fox |
| 04007EF01F8AE000 | Fire Emblem: Fortune's Weave |
| 0400C3F00006E000 | Mario Kart World |
| 04008E001F098000 | Nintendo Switch Sports Resort |
| 0400A3A01EE4C000 | Pokémon Pokopia |
| 0400A4802437E000 | Drag x Drive Global Jam |
| 040041E0212AE000 | Fast Fusion |
| 04008A90274EC000 | Minecraft Switch 2 Edition |
| 04005B902517C000 | Kirby Air Riders Global Test Ride |
| 040057C02159A000 | Nintendo Switch 2 Welcome Tour |
| 040004F027560000 | Orbitals Global Friends Pass |
| 0400380020056000 | Raiders |
| 0400D1D02399A000 | The Duskbloods network test |
| 0400486024DEC000 | The Legend of Zelda: Ocarina of Time |
| 0400245021D2C000 | Yoshi and the Mysterious Book |
| 0400DDB020648000 | Cyberpunk 2077: Ultimate Edition |
| 04009570209F8000 | Hogwarts Legacy |
| 0100606026F12000 | Final Fantasy Resonance |
| 0100B8A026F14000 | Final Fantasy Resonance (1.0.1) |
| 010038B015560000 | Final Fantasy Tactics - The Ivalice Chronicles (Switch 1) |
| 01007E301AA90000 | Professor Layton and the New World of Steam (Switch 1) |
| 0100EA80032EA000 | New Super Mario Bros. U Deluxe (Switch 1) |
| 010019A01E2F2000 | Metroid Prime 4: Beyond (Switch 1) |
| 040019A01E2F2001 | Metroid Prime 4: Beyond - Nintendo Switch 2 Edition |
| 010012101468C000 | Metroid Prime Remastered (Switch 1) |
| 0100152000022000 | Mario Kart 8 Deluxe (Switch 1) |
| 0400152000022000 | Mario Kart 8 Deluxe - Nintendo Switch 2 Edition |
| 040032B023CA4000 | Orbitals |
| 0400921025B32000 | Sonic Frontiers (Switch 2 Edition) |
| 04003F40232DE000 | Hyrule Warriors: Age of Imprisonment |
| 010015100B514000 | Super Mario Bros. Wonder (Switch 1) |
| 040015100B514001 | Super Mario Bros. Wonder - Nintendo Switch 2 Edition + Meetup in Bellabel Park |
| 0400965017338001 | Super Mario Party Jamboree - Nintendo Switch 2 Edition + Jamboree TV |
| 01004D300C5AE000 | Kirby and the Forgotten Land (Switch 1) |
| 04004D300C5AE001 | Kirby and the Forgotten Land - Nintendo Switch 2 Edition |
| 01007EF00011E000 | The Legend of Zelda: Breath of the Wild (Switch 1) |
| 01008DD013200000 | Ori and the Will of the Wisps (Switch 1) |
| 0100F2C0115B6000 | The Legend of Zelda: Tears of the Kingdom (Switch 1) |
| 0400F2C0115B6001 | The Legend of Zelda: Tears of the Kingdom - Nintendo Switch 2 Edition |
| 01006D0017F7A000 | Mario & Luigi: Brothership (Switch 1) |
| 010051F0207B2000 | Tomodachi Life: Living the Dream (Switch 1) |
| 01006BB00C6F0000 | The Legend of Zelda: Link's Awakening (Switch 1) |
| 01002DA013484000 | The Legend of Zelda: Skyward Sword HD (Switch 1) |
| 01003EC027CC8000 | Deep Rock Galactic: Survivor (Switch 1) |
| 01006F8002326000 | Animal Crossing: New Horizons (Switch 1) |
| 01001F5010DFA000 | Pokémon Legends: Arceus (Switch 1) |
| 01006A800016E000 | Super Smash Bros. Ultimate (Switch 1) |
| 01003BC0000A0000 | Splatoon 2 (US) |
| 0100F8F0000A2000 | Splatoon 2 (EU) |
| 01003C700009C000 | Splatoon 2 (JP) |
| 0100C2500FC20000 | Splatoon 3 (all regions) |
| 01005D2011EA8000 | Kingdom Hearts: Melody of Memory (Switch 1) |
| 0100F43008C44000 | Pokémon Legends Z-A |
| 0400FF500E34A001 | Xenoblade Chronicles: Definitive Edition - Nintendo Switch 2 Edition |
| 0400E95004038001 | Xenoblade Chronicles 2 - Nintendo Switch 2 Edition |
| 040074F013262001 | Xenoblade Chronicles 3 - Nintendo Switch 2 Edition |
| 0400453019AA8001 | Xenoblade Chronicles X: Definitive Edition - Nintendo Switch 2 Edition |
| 04003DC020784000 | Shine Post: Be Your Idol! |
| 040091C0232EE000 | Persona 3 Reload |
| 040023502410A000 | Cronos: The New Dawn |
| 0400FD8022DAA000 | Super Mario Galaxy 2 |

Add ids here when a report identifies a new game.

## Before writing a fix

Start here for every incoming issue or PR, including performance work, before proposing a fix or writing code.

1. Lichii is a fork of [Eglantine](https://github.com/Eglantine-Community/Eglantine). If `upstream` is missing, run `git remote add upstream https://github.com/Eglantine-Community/Eglantine.git`. Run `git fetch origin && git fetch upstream` and check `upstream/nx2` for comparison only. Never request or perform a sync with Eglantine. Don't merge its branches into Lichii or rebase onto them. Work from Lichii's own base even when it is behind.
2. Search Lichii and Eglantine by game, program ID, symptom, error text, and subsystem. Check open and closed issues and PRs, including merged PRs (`gh issue list -R OWNER/REPO --state all --search "TERM" --limit 300`, `gh pr list -R OWNER/REPO --state all --search "TERM" --limit 300`). If either returns 300 results, narrow the search or page through the rest. Search branches and commits, including unmerged work (`git branch -r`, `git log --all -i --grep="TERM"`).
3. Check other relevant emulators, including [nxnative](https://github.com/seedds/nxnative) for Switch 2 and [Eden](https://git.eden-emu.dev/eden-emu/eden) for Switch 1. Read the diffs, comments, and dependencies. On GitHub, run `gh pr diff NUMBER -R OWNER/REPO`. For Eden, append `/files` to the PR URL to open the [Forgejo diff](https://git.eden-emu.dev/eden-emu/eden/pulls/3606/files). Use logs, traces, or measurements to confirm the same root cause. Don't guess from titles or symptoms.
4. Select individual PRs or commits that fix the same root cause. Port only the changes and dependencies the fix needs. Adapt them to preserve Lichii-specific features, follow the license, credit the authors, and link the source PR or commit. Write a new fix only if none applies. In that case, note what you checked and why any candidates didn't fit.
5. Verify the fix against the original symptom. For performance work, report before-and-after measurements with the same workload, hardware, and settings.

## Live debug server

Every debug package on the PC launches with `EDEN_NX2_DEBUG_SERVER=127.0.0.1:6545` (in the env argument of `build-fix.sh`; `EDEN_NX2_DEBUG_DIR=<dir>` moves its dumps). Ask the running game from bash on the PC with native Windows Python; MSYS `python` rejects `C:/` paths.

```sh
PY=/c/Users/Zortos/AppData/Local/Programs/Python/Python314/python.exe
$PY -I C:/lx/src/tools/nx2/debug_mcp.py --server 127.0.0.1:6545 --call '{"method":"status"}'
$PY -I C:/lx/src/tools/nx2/debug_mcp.py --server 127.0.0.1:6545 --call '{"method":"screenshot"}' --out C:/Users/Zortos/.capy/work/lichii-debug/shot.png
```

Methods: `status`, `frame_times` (`seconds`, `refresh_hz`), `screenshot`, `log_tail` (`after`, `contains`), `log_filter`, `capture_frame` (a frame dump, taken now; `sampled`, `index`), `capture_image`, `capture_bundle` (the Report a Bug zip, see `docs/nx2/bug-bundle.md`), `reject_shaders` (`EDEN_NX2_REJECT_HASH` at runtime; `"reject": false` restores), `trace_record` (a GPU trace; `seconds`, `presents`, `path`), `trace_stop`, `trace_status`, `render_follower` (`on`: post draws to GPURender or not, live), `host_timing` (`stats`), `sample` (host thread profiler, Windows only), `read_memory`, `search_memory` and `read_gpu_memory` (read only), `input` and `input_sequence` (buttons and sticks; only when the owner has put the controller down), `speed_limit` (`on`; `--call` only). Without `--call` the script is a stdio MCP server. See `docs/nx2/debug-mcp.md` for parameters.

- Try a live experiment (screenshot, `reject_shaders` A/B, `capture_frame`, `log_tail`) before asking the owner for a new build or shortcut.
- Use full 16-hex-digit hashes; shorter ones are refused.
- Restore every hash you reject before you finish.
- Never start or stop the emulator, except under the isolated-test exception below. If nothing listens, ask the owner to launch the game.
- Isolated-test exception: for a game investigation the owner has authorized on Desktop-pc, the one assigned operator may start and stop their own test instance. The PC must be idle, and the instance must be fully isolated from the host session's D-Bus, display, input and audio. A virtual display alone is not isolation. It must also have its own data directory and debug server endpoint, so it can't change the owner's saves, settings or caches, or send commands to the owner's game. If you can't confirm all of this, don't launch.
- The exception never covers the owner's live session. Don't start, stop, send input to or otherwise touch it as part of an isolated test.
- Keep sessions light while the owner plays: one request at a time, no capture loops, `sampled` only when you need pass inputs.

## RenderDoc and the live server

Use both for graphics investigations. The live server provides emulator state, native shader hashes, logs and reversible shader A/B tests. [RenderDoc](https://github.com/baldurk/renderdoc) inspects the translated Vulkan frame: draw and dispatch state, resource contents, pixel history and shader debugging where supported. Prefer it over extending our dumps when it already exposes the missing evidence.

- Use the live server to identify the failing scene and programs, then capture one affected frame with RenderDoc. Find the first incorrect output and inspect its inputs, bindings, blend/depth state and resource dependencies. Record the build, settings, event IDs and shader hashes so the two views can be correlated.
- The existing integration is `src/core/tools/renderdoc.cpp`, gated by `enable_renderdoc_hotkey`. It requires RenderDoc to be loaded into the process; enabling the hotkey alone does not load it. Ask the owner to launch the capture-enabled package. The start and stop rule and its isolated-test exception under "Live debug server" apply here too. Never inject into a running emulator without the owner's approval.
- [renderdoc-mcp](https://github.com/Linkingooo/renderdoc-mcp) is a third-party replay adapter, not part of RenderDoc. Pin and inspect its version, use a compatible RenderDoc Python module, and verify a real capture opens before relying on it. If an extension, pixel-history query or shader debug operation is unsupported, report that limit rather than treating missing data as a clean result.
- Keep `.rdc` captures on the owner's PC: they can contain game shaders, textures and buffers. Do not upload them to public issues or services. Share only the specific permitted evidence needed for the investigation.
- Capture and replay can alter timing or hide races. Compare with an uncaptured live run before ruling out a synchronization bug. Distinguish measured GPU counters from adapter estimates; use CPU/thread and frame traces for emulator performance.
- A shader replacement that reduces fog or exposure can be a useful visual comparison, but is not proof of an emulator fix. Trace the original pipeline's first incorrect result before shipping a change. Matching shader arithmetic alone does not validate bindings, synchronization or input data.

## Debugging tools

Before guessing at a cause, find the symptom in `docs/nx2/debugging-tools.md` and use the tool it names. It covers player bug bundles, wrong images, shaders and shader caches, macros and command lists, performance and stutter, guest threads and timing, the GPU render thread, buffers and textures, video, audio, file reads, device loss, hangs, out of memory and crashes. Document new diagnostic tools there, not here.

GPU traces, shader caches, shader and RADV dumps, macro captures and bug bundles can hold game data: keep them private.

## How work is split

- When a round covers several games that each need real investigation, give each game its own subagent and run them in parallel. Handle a quick lookup or a short log read directly.
- Small research (upstream PR and issue surveys, log reading): a cheap model, the current DeepSeek Flash at max reasoning when its endpoint is available.
- Hard fixes (emulation, shaders, GPU): the current GPT Astra at high reasoning.
- When an Astra subagent can't find the cause, switch that subagent to the current Claude Opus at high reasoning.
- The main thread (Opus) orchestrates and reviews.

## Builds

- Cloud machines build with clang and Ninja for compile and unit-test checks.
- The build the owner tests runs on the owner's Windows PC (DESKTOP-4UD89UT, Ryzen 9 5900X), built with clang using 12 jobs (`cmake --build <dir> --parallel 12`).
- On the PC the toolchain is clang-cl (LLVM 22) with the VS 2022 SDK, Qt 6.8.3 in `C:/lx/qt`, Ninja and sccache. Source is `C:/lx/src`, the persistent build dir is `C:/lx/build`, and `C:/lx/configure.sh` holds the configure flags. Build and package a fix with one command: `bash C:/lx/build-fix.sh <branch> <build-name> "<Game> - <fix>" ["ENV=VAL ..."] ["log filter"]`.
- Every round of fixes gets one debug build on that PC in `C:\Users\Zortos\.capy\work\lichii-debug\<build>\` and a desktop shortcut `Lichii Debug - <Game> - <fix>` that launches it with the owner's existing user data and keeps the log next to the build, so the owner can run it and send the log back.
- Bundle a round's candidate fixes into one build behind env switches, so the owner tests one package and A/Bs it live through the debug server instead of one build per idea.

## Toggles and merging

- Experiment switches (env flags that pick between candidate fixes) never merge to nx2. A proven fix ships as unconditional behaviour, and a disproven one is dropped.
- Diagnostic tools (frame dump, `EDEN_NX2_REJECT_HASH`, traces, the debug server) stay in nx2, off unless their variable is set.
