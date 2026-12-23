# OBS Depth Capture

An OBS Studio plugin that records a game's **depth buffer** as a second video,
in sync with your normal recording or Replay Buffer. Drop the depth pass under
your gameplay in After Effects (or any editor) to drive effects like
depth-of-field, fog, and atmosphere.

It renders depth on the GPU and hands it to OBS as a shared texture (the same
way Game Capture works), so it keeps up even at high frame rates and writes no
extra file through the CPU.

## Features

- A **Depth Capture** source: pick a game window and it shows the live depth buffer.
- A matching **depth Replay Buffer** and **depth Recording** that run alongside
  OBS's own, saving `<your recording>_depth.mkv` next to each clip.
- A **"Save Replay (with depth, in sync)"** hotkey that cuts both buffers on the
  same frame.
- Game audio is muxed into the depth file so clips are easy to line up.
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
3. Restart OBS and add a **Depth Capture** source to a scene.

## Usage

1. Add a **Depth Capture** source and pick your game from the list.
2. Open its properties and check the status line says it's hooked and found
   depth buffers. If the preview looks wrong, press **Next depth buffer**, and
   adjust **Z-Far** / **Reversed-Z**.
3. Record or run the Replay Buffer as normal. You'll get a `_depth` file next to
   each clip, same resolution and frame rate.
4. In your editor, line the depth file up with the color clip and use it as a
   depth matte:
   - **Recordings** start on the same frame, so line up their **starts**. The
     depth file runs slightly longer at the end.
   - **Replay Buffer clips**, and recordings started while the Replay Buffer or a
     stream is already running, can start at different points. Line those up by
     the shared audio.

## ⚠️ Anti-cheat warning

This plugin works by injecting a DLL into the target game to read its depth
buffer. **Do not use it on online games protected by anti-cheat** (Valorant,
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
