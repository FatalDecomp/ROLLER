# GPU frame capture

A small tool to check that a change to the hardware (GPU) renderer did, or did
not, change the picture. It renders the retail tracks from fixed cameras with
several renderer settings, writes one PNG per frame, and records a hash of every
frame in a manifest. A second script compares two such runs.

Typical use: capture before a change, capture after it, compare. A pure refactor
should give identical frames. A visible change shows up as a list of differing
frames plus diff images.

## What it can and cannot see

It renders through the editor's windowless GPU path (track geometry, as
`draw_road` draws it) and, in one profile, the editor's test car.

It sees:

- the track, walls, buildings, signs, trees, clouds and sky, with stunts in
  their load pose
- the editor test car (profile `test_car` only)
- the renderer settings in the profile table below (MSAA, filtering, wireframe,
  culling, ...)

It does NOT see: smoke, fire, name tags, the HUD, mirrors, split screen, 2P,
cinema mode, fades, menus, the present and CRT step, or other cars. It does not
capture the software renderer. The editor's projection setup is not the race's,
so framing differs from the game.

## Build

```
zig build capture-gpu-frames -Doptimize=ReleaseFast
```

This installs `zig-out/bin/gpu_frame_capture` (`.exe` on Windows). It is not
part of `zig build test`: it needs a GPU and the retail data (`fatdata`).
Arguments after `--` also run the tool once, with `--assets` filled from
`-Dassets-path` (default `fatdata`).

## Run

```
./zig-out/bin/gpu_frame_capture.exe --assets <fatdata folder> --out <new folder>
```

The tool refuses an `--out` folder that already contains a `manifest.txt` (exit
2), so use a new folder for each run. Output is
`<out>/<track>/<camera>-<profile>.png` plus `<out>/manifest.txt`.

Options:

- `--tracks 1,5,20` or `TRACK5`: tracks to capture (default all 24)
- `--profiles default,msaa4x`: profiles to capture (default all ten)
- `--views FILE`: extra hand-picked cameras; one per line, `#` starts a comment:
  `TRACKn chunk along side up yaw pitch [label]`. along, side and up are world
  units from the chunk anchor, yaw is relative to the chunk heading, pitch is
  absolute (negative looks down)
- `--no-auto`: skip the automatic cameras and use only the views file
- `--self-check`: render every frame twice in one run and report frames that
  differ

The GPU backend is chosen by SDL. The manifest records which one was used
(`driver`).

Default set: 24 tracks x 10 profiles x 32 automatic views = 7680 frames. Per
track the automatic views are 8 chunks (evenly spaced), looking forward and
backward, at pitch 0 and -15 degrees.

Profiles: `default`, `msaa4x`, `bilinear`, `aniso16x`, `signs_on_top`,
`borders_off`, `wireframe`, `cull_back`, `test_car`, and `hires` (1280x800; all
others are 640x400). Every frame sets every setting, so a profile does not
inherit anything from the previous frame.

If the renderer falls back to software, the tool stops the run with an error
instead of writing frames.

Measured on one development machine (not a guarantee for others): the full 7680
frame run takes about 6 minutes, and two runs of the same build gave identical
frames.

## Compare

```
python tools/compare_gpu_frames.py <reference> <new> --no-diff-png
```

Needs only Python 3. It reads both manifests, lists frames present on one side
only, and for every frame whose hash differs prints
`DIFF <track> <camera> <profile>: N pixels differ, box ...`. Without
`--no-diff-png` it also writes a diff image per differing frame (differing
pixels red over a dimmed copy of the first image) to `<new>/diff/`, or to
`--diff-dir DIR`.

Exit code:

- 0: both runs list the same frames with the same hashes
- 1: any frame differs or is missing on one side
- 2: usage or input error (for example an unreadable manifest)

A difference in the manifest header lines (driver, tracks, profiles, views,
self_check) is printed as a warning and does not change the exit code. Compare
only runs made with the same arguments.

Optional tolerance, off by default: `--max-delta D` treats pixels whose channels
all differ by at most D as equal, and `--max-pixels N` accepts a frame with at
most N pixels above D (printed as `TOLERATED`). A tolerance can also hide a real
change of the same size, so use it only for known noise.

## The manifest

`manifest.txt` is plain text. Lines starting with `#` are header data: tool
version, `self_check`, `tracks`, `profiles`, `auto_views`, `views`, and `driver`
(the SDL GPU driver name, written after the first track's frames). Every other
line is `track camera profile hash`, where the hash is a 64-bit FNV-1a over the
frame size and the RGBA bytes. Equal hashes mean identical pixels.

## Limits

- Results are per machine. The same machine, driver and build give the same
  frames; a different GPU or driver may give different frames, so do not compare
  captures across machines.
- It is not run by CI (retail assets and a GPU are required).
- Only the listed profiles and cameras are covered. A passing compare says
  nothing about what the tool cannot see.
- Texture and pipeline state carry over from one frame to the next within a run
  (UNVERIFIED whether this can change pixels), which is another reason to
  compare runs made with identical arguments.

## Where the code is

- `tests/gpu_frame_capture.c`: the capture tool
- `tools/compare_gpu_frames.py`: the comparison script (Python standard library
  only)
- `build.zig`: the `capture-gpu-frames` step
