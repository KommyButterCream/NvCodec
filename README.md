# NvCodec

**English** · [한국어](README.ko.md)

![C++20](https://img.shields.io/badge/C%2B%2B20-00599C?style=flat-square&logo=cplusplus&logoColor=white)
![Direct3D 11](https://img.shields.io/badge/Direct3D%2011-107C41?style=flat-square)
![CUDA 12.8](https://img.shields.io/badge/CUDA%2012.8-547B0C?style=flat-square&logo=nvidia&logoColor=white)
![NVENC](https://img.shields.io/badge/NVENC-547B0C?style=flat-square)
![NVDEC](https://img.shields.io/badge/NVDEC-547B0C?style=flat-square)
![H.264](https://img.shields.io/badge/H.264-07689F?style=flat-square)
[![MIT License](https://img.shields.io/badge/License-MIT-238636?style=flat-square)](LICENSE.txt)

NvCodec uses NVIDIA NVENC and NVDEC to encode Direct3D 11 textures into H.264 packets and decode H.264 streams back into GPU frames. CUDA converts decoded NV12 frames to BGRA for display.

## Features and API

| API | Purpose |
|---|---|
| [D3D11NvEncoder](NvEncode/D3D11NvEncoder.h) | Register input textures and receive encoded packets through a callback. |
| [D3D11NvDecoder](NvDecode/D3D11NvDecoder.h) | Queue compressed packets and acquire decoded frames. |
| [NvEncTypes](NvEncode/NvEncTypes.h) · [NvDecTypes](NvDecode/NvDecTypes.h) | Check input types, queue results and codec errors. |

## Requirements

- Windows 10 or 11 x64 and the Windows SDK
- Visual Studio 2026 with **Desktop development with C++**, C++20 and MSVC v145 for D3D11Engine, plus MSVC v143 for NvCodec
- An NVIDIA GPU and driver supporting H.264 NVENC for encoding or NVDEC for decoding

### NVIDIA SDK setup

1. Install [CUDA Toolkit 12.8 Update 1](https://developer.nvidia.com/cuda-12-8-1-download-archive) with Visual Studio integration. The project uses `CUDA_PATH_V12_8` or the default `%ProgramW6432%\NVIDIA GPU Computing Toolkit\CUDA\v12.8` directory. Check that `extras\visual_studio_integration\MSBuildExtensions` contains `CUDA 12.8.props` and `CUDA 12.8.targets`.
2. Download [Video Codec SDK 13.0](https://developer.nvidia.com/video-codec-sdk-archive) and extract it outside the repository. Locate the directory with these five files.

```text
Video_Codec_SDK_13.0/
├─ Interface/
│  ├─ nvEncodeAPI.h
│  ├─ nvcuvid.h
│  └─ cuviddec.h
└─ Lib/win/x64/
   ├─ nvencodeapi.lib
   └─ nvcuvid.lib
```

3. In PowerShell, replace the example path with that directory. The first line sets the current session. The second saves the user variable.

```powershell
$env:NV_CODEC_SDK_PATH = 'C:\Workspace\Libraries\Video_Codec_SDK_13.0'
[Environment]::SetEnvironmentVariable('NV_CODEC_SDK_PATH', $env:NV_CODEC_SDK_PATH, 'User')
```

4. Restart Visual Studio. If a header or library is missing, check that `NV_CODEC_SDK_PATH` points to the parent of both `Interface` and `Lib`.

## Build

Clone the following dependencies alongside `NvCodec` under a directory named `Module`. [D3D11Engine](https://github.com/KommyButterCream/D3D11Engine)

```text
Module/
├─ D3D11Engine/
└─ NvCodec/
```

From the repository root, build [NvCodec.sln](NvCodec.sln) in **Developer PowerShell for VS 2026**.

```powershell
msbuild NvCodec.sln /p:Configuration=Release /p:Platform=x64 /p:PreferredToolArchitecture=x64
```

**Output** · `x64/Release/NvCodec.dll`

For a debug build, replace `Release` with `Debug` in the command and output path.

## Integration

Link `NvCodec.lib` from the output directory and place `NvCodec.dll` next to the application executable.

- **Encode** — Initialize `D3D11NvEncoder`, register the input pool and set `SetEncodedPacketCallback`. Call `StartEncodeThread` before `TryEnqueueFrame` and inspect each enqueue result.
- **Decode** — Initialize `D3D11NvDecoder`, start the decode thread and submit packets with `TryEnqueuePacket`. Pair each successful `AcquireFrame` with `ReleaseFrame` once the consumer finishes.
- **Shutdown** — Stop submitting work, return frames and stop the corresponding worker thread before `Destroy`.

## Related project

[HoloLink](https://github.com/KommyButterCream/HoloLink) · [ServerSession.cpp](https://github.com/KommyButterCream/HoloLink/blob/main/src/HoloLink.Runtime/ServerSession.cpp)

See how HoloLink shares the D3D11 context gate between capture and encoding and queues input frames.

## License

[MIT](LICENSE.txt) · Copyright (c) 2026 RYLYNN

NvCodec links the CUDA runtime statically. Review [third-party notices](THIRD_PARTY_NOTICES.md) for NVIDIA redistribution terms and H.264 patent considerations before distributing binaries.
