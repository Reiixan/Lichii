# Debug video playback

Use a separate capture directory for each game and each run. Keep the emulator's
log filter at `*:Info` or include `Service:Info HW.GPU:Info`. Do not enable the
experimental EOS-release override for the first run.

## Capture the failing scene

In PowerShell, before launching the debug build:

```powershell
New-Item -ItemType Directory -Force C:\video-debug\decoded, C:\video-debug\presented
$env:EDEN_NX2_VDEC_TRACE = "1"
$env:EDEN_NX2_VDEC_DUMP = "C:\video-debug\decoded"
$env:EDEN_NX2_FRAME_CAPTURE = "C:\video-debug\presented"
$env:EDEN_NX2_FRAME_CAPTURE_EVERY = "30"
Remove-Item Env:EDEN_NX2_VDEC_EOS_RELEASE_NOW -ErrorAction SilentlyContinue
```

On Linux:

```sh
mkdir -p "$HOME/video-debug/decoded" "$HOME/video-debug/presented"
export EDEN_NX2_VDEC_TRACE=1
export EDEN_NX2_VDEC_DUMP="$HOME/video-debug/decoded"
export EDEN_NX2_FRAME_CAPTURE="$HOME/video-debug/presented"
export EDEN_NX2_FRAME_CAPTURE_EVERY=30
unset EDEN_NX2_VDEC_EOS_RELEASE_NOW
```

1. Launch the emulator from that shell and reproduce the movie without skipping it.
2. Save the complete emulator log and both capture directories.
3. Restart the emulator, select a new capture directory, and repeat while skipping the movie.
4. Record the game ID, build commit, GPU driver, video-decoder setting, and the point where you skipped.

For Yoshi, capture both the title movie and the story intro after New Game.
For Kirby Air Riders, capture from before entering the cutscene through the crash.

## Read the trace

Search the log for `nx2:vdec trace`. In the never-starts case below there is no
`present` trace line (it needs a prior video write), so time the first present
from the `nx2:vi2 229 present #1` line instead.

- `submit` records packet size, timestamp, EOS, and the input queue length. Eight queued packets suppress the readiness signal but do not reject a submission. Older builds logged `input full` and rejected packets; Mario Tennis advances past those packets instead of retrying, corrupting VP9 reference frames.
- `decode` records codec, whether FFmpeg opened, pictures produced, the total decoded-frame count, and whether a flush discards those pictures.
- `write` records the output image, CPU address, GPU address, device address, layout, timestamp, and EOS. `gpu_known=false` means no GPU address was established, not that GPU address zero is valid.
- `present` compares the presented image and device address with the latest decoded image write. `same_image` and `same_device` are direct identity comparisons, not proof that the game sampled the video texture. A game can blit the movie into another surface, and a ring can present an older decoded image.
- `release wait`, `handout`, `output`, `output empty`, `flush`, `stop`, `complete fences`, `synthetic EOS`, and `destroy` show the skip/teardown sequence and fence progress.

Decoded PGM captures include the output image ID in their filenames so concurrent
movies do not overwrite one another's captures. They sample the first channel every 120 output frames. For NV12
that channel is luma; for RGBA/BGRA it is one color channel, not a full-color image.
GPU-read block-linear output is captured before swizzling. Presented TGA captures
show what the renderer displays. A nonblack decoded capture beside a black TGA
narrows the failure to the path after decoding, but does not identify the failing GPU pass by itself.

## Compare synchronization and decoder modes

Only after saving the baseline, repeat with `EDEN_NX2_SYNC_SUBMIT=1`.
This enables #123's bounded wait after GPU submissions. It is off by default
because the fork already snapshots command buffers. It can reduce performance
or log a two-second timeout when the GPU needs more guest work.
Unset it or set it to `0` for the normal path.

Repeat with the emulator's video-decoder setting on CPU and then GPU.
Keep the logs separate. AV1 requires an FFmpeg build with an AV1 decoder;
the existing MSVC/Linux AV1 package selection does not establish MinGW support.

## When playback never starts

A log that stops after `create decoder service`, `configure`, `event`, and one or
more `register output` lines, with no `start`, no `submit`, and no `decode`, means
the client has not begun playback. The decoder service is idle and has nothing to
decode; a black frame at that point is not evidence of a decoder, format, fence, or
shader fault. `get event` being signalled and output images being registered only
means the session is ready for the client to use.

The trace shows every command at first use under `*:Info`, so this state is
reached without any command being filtered out. Compare it with a run of the same
game that plays the movie: in the working run the gap between `register output`
and `start` is seconds, not minutes, and `submit` follows `start` immediately.
When both runs use identical code, the difference is timing or host state, but
identical code does not place it outside the decoder service by itself: the
service is timing-dependent too (its readiness event is re-signalled every 4 ms
while the input queue has room), and host state (window and scanout setup,
console mode, save data, input devices) interacts with that. Treat "outside the
decoder" as the leading hypothesis, not a conclusion. A pre-boot delay of 5 or 20 s and HLE
reply holds of 0 and 2 ms did not change this state, so a plain shift of the
host window or service reply timing is not enough to reproduce a working run.
The commit whose log shows the movie playing was rebuilt and run again later,
and it stalled the same way, so that working run depended on host state rather
than on the source revision. Booting from the game list instead of by path left
the state unchanged. The extra device that differed between the working and the
failing runs was a ViGEm virtual pad created by an active Moonlight stream.
Hiding it from the emulator (XInput, HIDAPI, GameInput and DirectInput disabled,
plus WGI off) left the stall unchanged, so input is not the cause.

Before calling the client stuck, repeat the run and wait longer. On one build the
gap between `register output` and `start` ranged from 2.7 to over 60 seconds
between runs, and both titles that showed this state also started their movie in
other runs of the same build. During the wait, an IPC trace shows only the frame
loop (`nvsrv`, `hid`, `vi2`) and no applet or decoder call until the single
`start`, so the wait is inside the client. Record several runs and their
`configure`-to-`start` gaps before treating a stalled run as final.

Do not chase decode or lowering failures in this state. The trace shows no
`submit` line, so there is no packet in flight; note that `submit` does not
require a prior `start` (the service queues packets unconditionally and its
decode loop consumes them), so the evidence is the missing `submit`, not the
missing `start`. No capture, dump, or shader change can move the frame while
the client submits nothing. Record the title ID, the build commit, the console
mode, the launch arguments, the seconds from the first present to `configure`, and whether the
first present preceded the decoder session.

Observed on `0400A58024718000` (Resident Evil Requiem) and `0400C76024710000`
(Pragmata): 1920x1080 H.264, outputs registered, `start` delayed by a random
interval and in some runs delayed beyond two minutes. The same decoder code also
played the Pragmata movie on an earlier build with identical kernel, HLE and
renderer sources, which is why a single stalled run is recorded here as a timing
symptom rather than a decoder bug.

Unset all trace/capture variables after testing. `EDEN_NX2_VDEC_TRACE` is enabled
by presence, so setting it to `0` does not disable it. Restart after changing
environment variables because the emulator caches them.
