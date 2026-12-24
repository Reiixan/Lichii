# Bug-report bundle

A bug bundle is one zip that Lichii writes when the player presses the **Report a Bug** hotkey
(Ctrl+F12 by default) or picks **Help → Report a Bug**. It works while a game runs, is paused, is
stuck or loads, and with no game at all, for a game that never starts. The debug server's
`capture_bundle` method writes the same zip. Lichii takes the screenshot and starts the frame
capture the moment the player asks, then opens a panel with the screenshot and one optional line of
text while the game goes on. A build with a report server sends the zip (see [Sending](#sending));
others save it. The zip goes to `<log dir>/bug-reports/`, named

    lichii-bug-<build>-<program id>-<YYYYMMDD-HHMMSS>.zip

for example `lichii-bug-build-177-0400486024DEC000-20261113-201500.zip`. `<build>` is the release tag
(`build-177`) or, for a build without one, `dev-<short sha>`. The time is the player's local time.
The log gets a `Bug report written: <path>` line.

Each part is collected on its own thread with its own time limit, so one that hangs in a lock or in
the driver does not hold up the others. It is then listed in `bundle.json` under `incomplete`, with
what it had until then in the zip. A game that shows no frame for 15 s gets no frame capture.

The zip stays under a size limit. A saved one stays under 19 MiB, which fits Discord's 20 MB upload
limit for free accounts and GitHub's 25 MB attachment limit. One that is sent stays under 100 MiB,
or the server's own limit when that is lower. Optional parts that don't fit are left out and listed in `bundle.json` under `dropped`. A file too big for the room left does not keep the smaller files
behind it out. Sampled textures are ordered so a capped bundle keeps the inputs that matter: they
are grouped by the pass that sampled them, the groups are taken from the latest pass back, and one
image from every pass is kept before any pass gets a second. A bundle that fits only part of the set
then still carries a sample of each pass, and the passes it keeps in depth are the ones nearest the
present. Textures a compute dispatch sampled have no pass number and come first. The zip holds game
textures and shaders, so it goes privately to
the maintainers, never into a public channel or issue.

A bundle is not anonymous: it has a screenshot, logs, and the names of folders, game files and mods.
[bug-report-privacy.md](bug-report-privacy.md) tells players what a report holds, who sees it and how
to get it deleted. Lichii shows that page from the panel and from **Settings → Diagnostics**, so it
has to stay true when the bundle or the report server changes.
These are taken out of its text files, also from the logs and crash records of earlier sessions:

- the PC's user name, and the folder after `Users` or `home` in any path
- the Web Service and Multiplayer settings, and every setting that holds text the player or the PC
  chose, such as the console's name, paths, addresses and audio devices. `settings.txt` says only
  whether such a setting was changed
- the Lichii user name and the console's name anywhere in a log that lists them
- profile names and what was said in a multiplayer room
- `eden_crash.dmp`: it holds raw memory with user names, so `bundle.json` only says when it was written

If a late graphics pass is missing because the GPU readback reached its 1 GiB cap, set
`EDEN_NX2_FRAME_DUMP_FIRST_PASS` to a nonzero pass index before starting Lichii and capture once
with Ctrl+F12. For example, `220` retains graphics pass 220 and later, their sampled inputs and
the present source. Earlier passes still count, so the pass IDs do not renumber. This mode skips
compute and buffer readbacks, and records the guest texture header as `tic_raw` beside the
backing image's guest format and `native_tiling` flag. It also applies to direct frame dumps.
Remove the setting after the capture; `0` leaves the usual whole-frame mode in place.

Browse a bundle with `python3 -I tools/nx2/bundle_index.py <zip> [--out DIR]`. It unpacks the zip
(refusing absolute paths, `..`, symlinks, more than 20000 entries or more than 2 GiB), writes
`index.html` with the summary and a shaders table, and builds `frame/index.html` with
`frame_dump_index.py`.

## Sending

`LICHII_BUG_REPORT_URL` sets the report server when Lichii is built. It is empty by default: then
nothing is sent, and **Save** writes the zip. With a server, the panel has **Send**, and a link that
saves a smaller zip to share by hand. `release-binaries` sets it only for the stable and nightly builds
that Lichii publishes from `nx2`; forks and test runs keep it empty. `src/frontend_common/bug_report_upload.h` holds the client. The
server and the upload API are in `tools/bug-reports-server/`.

- Lichii asks the server for its size limit when the panel opens, and never sends anything of the
  report before the player presses **Send**.
- The upload runs on one low-priority thread, in the part size the server gives. A lost part is sent
  again. After a restart or a lost connection, Lichii asks which parts arrived and sends the rest. It
  waits 2 s after a failure, then longer up to 5 minutes, and gives up after a week.
- Each report has its own file in `<Lichii folder>/bug-reports/` with its random key, which is made for
  that report alone and never reused. The key is not in the zip, the log or the window. There is no
  install ID.
- The zip is deleted only after the server confirms the whole file. When it can't be sent, it stays in
  `<log dir>/bug-reports/`.
- **Cancel** stops the upload and asks the server to delete what it has.
- The server gives the report its ID, `LR-XXXX-XXXX`. It is safe to post. The last ones are in
  **Settings → Diagnostics**.
- Besides the zip, the server gets the description, the build, the OS, the game's title, ID and
  version, the GPU and driver, `state`, and the zip's size and SHA-256.

## Files

Parts are added in this order while they fit; those before the screenshot are small.

| Path | What |
|---|---|
| `bundle.json` | Manifest, schema below. Read this first. |
| `README.md` | Short guide for maintainers. |
| `system.json` | OS, CPU, RAM, and the Vulkan device: name, driver, API version, device-local memory, extensions and features. |
| `settings.txt` | Every setting as `[Category] name = value (default: x)`, with `(global: y)` before the default where this game overrides it. A setting left out for privacy reads `(changed, left out)` or `(unchanged)`; its default is the build's own value, never the player's. |
| `mods.json` | Update, DLC, mods and cheats the patch manager reports for the game, with enabled flags. |
| `frame_times.json` | The last 10 s of guest presents: fps, percentiles, VSync buckets, stutters, every interval and the longest. |
| `frame_history.json` | Up to the last 5 minutes: frames and the longest frame of each second, oldest first, and every frame over 50 ms with how long ago it was. |
| `activity.json` | What Lichii was doing, read without emulator locks: the last game frame, the loading screen's last step, the GPU queue (submitted and completed ticks, the last 64 submits), the GPU thread's command queue, `working_now` (every thread waiting for the GPU, building a pipeline, presenting or decoding video, and for how long), the last 128 and the slowest 32 pipeline builds, and a counter set for each audio stream and video decoder. |
| `memory.json` | RAM and commit of the process and the PC, and under `gpu` the heaps, budgets and memory types in use. |
| `events.txt` | What happened since Lichii started: boots, failed loads, pauses, changed settings and sleep, with times in UTC. |
| `threads-host.txt` | Every named thread (Windows) or every thread (Linux, macOS) of Lichii, looked at three times 0.5 s apart: CPU use and each different call stack. Frames are `module+0xoffset`; resolve them with `tools/nx2/symbolize.py` and the build, platform and build ID in `bundle.json` (see [symbols.md](symbols.md)). A list of the modules with their build IDs follows the stacks. On Linux, frames are return addresses found on the stack, so a few can be left over from earlier calls. |
| `threads-guest.txt` | Every guest thread: priority, core, state, what it waits for (condition variable or arbiter key, lock and its holder) and its call stack. |
| `crashes/<time>.txt` | Earlier sessions that ended in a crash or a lost GPU, at most five: build, game, crash lines and the last 48 KiB of the log. Lichii makes them at its next start and keeps them in `<log dir>/crash-records/`. |
| `screenshot.png` | The presented frame, at most 1080 lines. |
| `frame/manifest.jsonl` | The frame dump manifest (`EDEN_NX2_FRAME_DUMP` with `_SAMPLED`, see [debugging-tools.md](debugging-tools.md)). Previews are JPEGs (`"png": null, "preview": "<name>.jpg"`) of at most 512 pixels a side; stats come from the full-precision data. `.raw.zst` files are not written (`"raw": null`). Sampled textures keep every level of their view, BCn and ASTC decoded for the preview (`"decoded"`). They take at most half the 1 GiB capture budget and none more than 64 MiB, so the passes after them still fit: a mip chain that does not fit loses its finest levels first (`"levels_skipped_for_size"`), and one whose coarsest level does not fit is listed with `"skipped": "size"`. |
| `frame/shaders/shaders.jsonl` | One line per pipeline the frame used, schema below. |
| `logs/eden_log.txt` | This session's log, read from the file the logger writes (`eden_log_2.txt` when `eden_log.txt` was busy; the part's `note` says so). It is whole when it takes at most a quarter of the size limit compressed. Otherwise it keeps the first 1 MiB, the last 6 MiB and, between them, the first four warnings and errors of each source line from the part that was cut. |
| `frame/shaders/native/` | Native programs as `EDEN_NX2_SHADER_DUMP` names them: `<key>-gfx-<addr>.bin` with `.header.bin`, `<key>-cs-<addr>.bin`; a program without a native key is `<hash>-maxwell-<addr>.bin`. |
| `frame/shaders/pipelines/` | Graphics pipeline cache keys (`<hash>.key.bin`) and compute QMDs (`<hash>.qmd.bin`). |
| `frame/shaders/spirv/` | The SPIR-V each stage was built from: `<pipeline>-<stage>.spv`, `<shader>-cs.spv`. SPIR-V is there only for pipelines already built (`built` in `shaders.jsonl`). |
| `frame/*.jpg` | The present source, pass colour targets, compute storage images, then sampled textures ordered nearest the present first (see the size limit above). |
| `logs/eden_log.txt.old` | The previous session's log (`<log>.old.txt` on disk), trimmed the same way. |

## bundle.json

```json
{
  "format": "lichii-bug-bundle",
  "version": 1,
  "created": "2026-11-13T20:15:00Z",
  "trigger": "ui",
  "description": "",
  "build": { "tag": "build-177", "name": "...", "version": "...", "scm_rev": "...", "branch": "nx2",
             "date": "2026-11-12T03:14:15Z", "platform": "windows-x86_64-pgo", "package": "pgo",
             "build_id": "0f3c5a7e9b1d4f60a2c4e6f8091b2d3f" },
  "game": { "title": "...", "program_id": "0400486024DEC000", "version": "1.0.1", "switch2": true },
  "system": { "os": "...", "cpu": "AMD Ryzen 9 5900X", "threads": 24, "ram_mib": 32768 },
  "gpu": { "renderer": "vulkan", "device": "...", "driver": "...", "api": "1.4.303" },
  "state": "running",
  "last_game_frame_s_ago": 0.012,
  "earlier_crashes": [ "20261112-184210" ],
  "crash_dump_on_pc": null,
  "incomplete": [ { "what": "guest threads", "error": "did not finish within 8 s" } ],
  "frame": { "captured": true, "error": "", "preview_max": 512, "preview": "jpeg", "frame": 51234,
             "images": 640, "passes": 118, "draws": 2961, "dispatches": 214, "pipelines": 163,
             "programs": 151, "truncated": false },
  "frame_times": { "seconds": 10, "frames": 299, "fps": 29.9, "p99_ms": 41.2, "stutters": 3 },
  "size_limit": 19922944,
  "bytes": 18813012,
  "parts": [ { "path": "logs/eden_log.txt", "bytes": 1203311, "note": "..." } ],
  "dropped": [ { "what": "frame sampled textures", "files": 412, "bytes": 51200000, "reason": "size limit" } ]
}
```

- `build.date` is when the build was made, in UTC as RFC 3339.
- `build.platform` is the package's platform, `build.package` is `standard` or `pgo`, and
  `build.build_id` is the ELF build ID, PDB GUID or Mach-O UUID of the running program in lowercase
  hex. Pick symbols by `build_id`: one commit is built as both packages, sometimes more than once,
  and the wrong symbols give wrong function names without an error. `platform` and `package` are
  null in a build that is not a release package.
- `trigger` is `ui` (hotkey or Help menu) or `debug_server`.
- `state` is `menu` (no game; `game` and `gpu` are null), `loading`, `running`, `paused` or `stuck`: no
  frame for 5 s, or no first frame and no step of the loading screen for 60 s.
- `description` is what the player typed, possibly empty. Treat it as untrusted text.
- `frame.captured` is false when the capture could not run (Null backend, paused, loading, timed out);
  `frame.error` says why. `screenshot_error` appears when the screenshot failed.
- `bytes` is the size of the whole zip, `bundle.json` included. Each part's `bytes` is its
  compressed size in the zip.
- Readers ignore fields they don't know. A new field does not bump `version`; a changed meaning does.

## shaders.jsonl

```json
{"kind":"graphics","pipeline":"<key hash>","key":"pipelines/<hash>.key.bin","key_bytes":1056,"built":true,
 "hashes":["<stage shader hash>", ...],"programs":[<program>, ...],"spirv":[{"stage":1,"file":"spirv/<hash>-1.spv"}]}
{"kind":"compute","shader":"<hash>","qmd":"pipelines/<hash>.qmd.bin","built":true,"program":<program>,"spirv":"spirv/<hash>-cs.spv"}
```

A program is `{"slot":N,"hash":"...","native_key":"...","address":"0x...","code":"native/<name>.bin","header":"native/<name>.header.bin"}`
(slot 6 is compute; `header` is null when there is none). Paths are relative to `frame/shaders/`.

## Reserved for a trace option

A later "bundle + GPU trace" option adds `trace/` files and a `trace` object in `bundle.json`.
Format 1 readers ignore both.
