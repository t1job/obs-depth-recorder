# OBS Depth Capture

An OBS Studio plugin that records a game's **depth buffer**, **normals** and
**wireframe** as extra videos, in sync with your normal recording or Replay
Buffer. Use them with your gameplay in After Effects (or any editor) to drive
effects like depth-of-field, fog, relighting and wireframe reveals.

It renders them on the GPU and hands them to OBS as shared textures (the same
way Game Capture works), so it keeps up even at high frame rates.

## Features

- Three sources, each with its own settings and its own video file:
  - **Depth Capture**: how far away everything is.
  - **Normal Capture**: which way every surface faces.
  - **Wire Capture**: the triangles everything is made of, with your choice of
    line color, thickness, hidden lines and background.
- A matching **Replay Buffer** and **Recording** for each, running alongside OBS's
  own and saving `<your recording>_depth`, `_normal` and `_wire` next to each clip.
- Three depth formats: Gray8, ColorPhase and lossless RGB24. Normals and wireframe
  can be lossless too.
- A **"Save Replay (with depth, normals and wireframe, in sync)"** hotkey that cuts
  all buffers on the same frame.
- Game audio is muxed into every file so clips are easy to line up.
- Controls for Z-Near / Z-Far, Reversed-Z, linearization, and cycling between
  depth buffers.

## Requirements

- Windows 10/11, 64-bit
- OBS Studio 31 or newer
- A **DirectX 11** game (this includes Roblox Studio). DX12/Vulkan/OpenGL are not
  supported yet.

## Install

1. Download the latest `obs-depth-capture-<version>-windows-x64.zip` from
   [Releases](../../releases).
2. Extract it into `C:\ProgramData\obs-studio\plugins\` so you end up with
   `C:\ProgramData\obs-studio\plugins\obs-depth-capture\bin\64bit\obs-depth-capture.dll`.
   When updating, close OBS **and the game** first.
3. Restart OBS and add a **Depth Capture**, **Normal Capture** or **Wire Capture**
   source to a scene.

## Usage

1. Add the sources you want and pick your game from the list. All of them capture
   the same game, so you only have to pick it once.
2. Open the properties and check the status line says it's hooked and found
   depth buffers. If the preview looks wrong, press **Next depth buffer**. For
   depth, adjust **Z-Far** / **Reversed-Z**.
3. Record or run the Replay Buffer as normal. You'll get one extra file per source
   next to each clip, same resolution and frame rate.
   The order of the sources doesn't matter for these files, and hidden sources are
   saved too. Your normal recording shows what the preview shows, so keep Game
   Capture on top or hide the others.
4. In your editor, line the files up with the color clip:
   - **Recordings** start and end on the same frame, so just line up their
     **starts**.
   - **Replay Buffer clips**, and recordings started while the Replay Buffer or a
     stream is already running, normally start on the same frame too, but can be up
     to a few seconds apart, mostly with the x264 encoder. Check those against the
     shared audio.

### Depth formats

| Format | File | Steps of depth | Good to know |
| --- | --- | --- | --- |
| Gray8 | H.264, same type as your recording | 256 | Ready to use as a matte |
| ColorPhase | H.264, same type as your recording | about 7x finer than Gray8 | Needs decoding; wrong right at the edges of objects |
| RGB24 Lossless | Ut Video, always `.mkv` | 16.7 million, exact | Needs decoding; very large files |

- **ColorPhase** (colors from 0 to 1): `phase = atan2(B - 0.5, G - 0.5) / 2π`, then
  `depth = (round(R * 8 - phase) + phase) / 8`.
- **RGB24** (colors from 0 to 255): `depth = (R * 65536 + G * 256 + B) / 16777215`. This
  is the game's own depth value, so Z-Near, Z-Far, Reversed-Z and Linearize don't
  change it. Set OBS's output size to the game's size, or pixels are skipped or
  doubled.
- **Lossless files are huge.** Depth at 1080p can take about 4 to 5 MB per frame, which
  is some 16 GB per minute at 60 fps. Lossless replays stay in memory, and get
  shorter than your Replay Buffer once they reach the limit in the source's
  settings.

### Normals

- Red is right, green is up and blue is toward the camera (OpenGL style). Turn on
  **Flip green** for DirectX style.
- **Roblox**: smooth surfaces are smooth, and normals can be relative to the world
  instead of the camera. They come from the meshes, so bumps that are only in a
  texture don't show.
- **Other games**: one normal per triangle, so round objects look faceted. Set the
  field of view to the game's.

## ⚠️ Anti-cheat warning

This plugin works by injecting a DLL into the target game to read its depth
buffer and geometry. **Do not use it on online games protected by anti-cheat** (Valorant,
Fortnite, Apex, CS2 on official servers, Roblox's game client, etc.) — anti-cheat
systems detect injection and can ban your account.

It is safe on: single-player/offline games, **Roblox Studio**, and games with no
anti-cheat. For anti-cheat games, record normally and estimate depth from the
footage instead (DaVinci Resolve Depth Map, Depth Anything, etc.).

## Building from source

Requires Visual Studio 2022 (Desktop C++), CMake, and the Windows SDK. See
`build_and_install.bat`, or:

```
cmake -S . -B build_x64 -G "Visual Studio 17 2022" -A x64
cmake --build build_x64 --config RelWithDebInfo
```

The plugin needs `depth_hook.dll` (built from depth_recorder) placed in `data/`
before packaging.

## Credits & License

Built on top of [**xa1on/depth_recorder**](https://github.com/xa1on/depth_recorder)
by xa1on. The depth hook (`depth_hook.dll`) and several source files
(`config.h`, `injector.cpp`, `dx11_hook.cpp`) come from that project.

This plugin is licensed under the **GNU General Public License v2.0**, the same
license as depth_recorder and OBS Studio. See [LICENSE](LICENSE).
