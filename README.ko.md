# NvCodec

[English](README.md) · **한국어**

![C++20](https://img.shields.io/badge/C%2B%2B20-00599C?style=flat-square&logo=cplusplus&logoColor=white)
![Direct3D 11](https://img.shields.io/badge/Direct3D%2011-107C41?style=flat-square)
![CUDA 12.8](https://img.shields.io/badge/CUDA%2012.8-547B0C?style=flat-square&logo=nvidia&logoColor=white)
![NVENC](https://img.shields.io/badge/NVENC-547B0C?style=flat-square)
![NVDEC](https://img.shields.io/badge/NVDEC-547B0C?style=flat-square)
![H.264](https://img.shields.io/badge/H.264-07689F?style=flat-square)
[![MIT License](https://img.shields.io/badge/License-MIT-238636?style=flat-square)](LICENSE.txt)

NvCodec은 NVIDIA NVENC와 NVDEC를 사용해 Direct3D 11 텍스처를 H.264 패킷으로 인코딩하고 H.264 스트림을 GPU 프레임으로 디코딩합니다. CUDA로 디코딩된 NV12 프레임을 표시용 BGRA로 변환합니다.

## 주요 기능과 API

| API | 역할 |
|---|---|
| [D3D11NvEncoder](NvEncode/D3D11NvEncoder.h) | 입력 텍스처를 등록하고 콜백으로 인코딩된 패킷을 받습니다. |
| [D3D11NvDecoder](NvDecode/D3D11NvDecoder.h) | 압축 패킷을 큐에 넣고 디코딩된 프레임을 얻습니다. |
| [NvEncTypes](NvEncode/NvEncTypes.h) · [NvDecTypes](NvDecode/NvDecTypes.h) | 입력 타입, 큐 등록 결과, 코덱 오류를 확인합니다. |

## 요구 사항

- Windows 10 또는 11 x64 및 Windows SDK
- Visual Studio 2026의 **C++를 사용한 데스크톱 개발** 워크로드, C++20 및 MSVC v145(D3D11Engine), MSVC v143(NvCodec)
- H.264 NVENC(인코딩) 또는 NVDEC(디코딩)를 지원하는 NVIDIA GPU와 드라이버

### NVIDIA SDK 설정

1. [CUDA Toolkit 12.8 Update 1](https://developer.nvidia.com/cuda-12-8-1-download-archive)을 Visual Studio 통합 구성 요소와 함께 설치합니다. 프로젝트는 `CUDA_PATH_V12_8` 또는 기본 경로 `%ProgramW6432%\NVIDIA GPU Computing Toolkit\CUDA\v12.8`을 사용합니다. 그 아래 `extras\visual_studio_integration\MSBuildExtensions`에 `CUDA 12.8.props`와 `CUDA 12.8.targets`가 있는지 확인하세요.
2. [Video Codec SDK 13.0](https://developer.nvidia.com/video-codec-sdk-archive)을 받아 저장소 밖에 압축을 풉니다. 아래 다섯 파일이 들어 있는 폴더를 찾으세요.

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

3. PowerShell에서 예시 경로를 실제 SDK 루트로 바꿔 실행합니다. 첫 줄은 현재 세션에 적용하고 두 번째 줄은 사용자 환경변수로 저장합니다.

```powershell
$env:NV_CODEC_SDK_PATH = 'C:\Workspace\Libraries\Video_Codec_SDK_13.0'
[Environment]::SetEnvironmentVariable('NV_CODEC_SDK_PATH', $env:NV_CODEC_SDK_PATH, 'User')
```

4. Visual Studio를 다시 시작합니다. 헤더나 라이브러리를 찾지 못하면 `NV_CODEC_SDK_PATH`가 `Interface`와 `Lib`의 공통 상위 폴더를 가리키는지 확인하세요.

## 빌드

이름이 `Module`인 폴더 아래에 `NvCodec`과 다음 의존 저장소를 나란히 배치하세요. [D3D11Engine](https://github.com/KommyButterCream/D3D11Engine)

```text
Module/
├─ D3D11Engine/
└─ NvCodec/
```

저장소 루트에서 **VS 2026용 개발자 PowerShell**을 열어 [NvCodec.sln](NvCodec.sln)을 빌드합니다.

```powershell
msbuild NvCodec.sln /p:Configuration=Release /p:Platform=x64 /p:PreferredToolArchitecture=x64
```

**빌드 결과** · `x64/Release/NvCodec.dll`

디버그 빌드는 명령과 출력 경로에서 `Release`를 `Debug`로 바꾸세요.

## 사용 방법

출력 폴더의 `NvCodec.lib`를 링크하고 `NvCodec.dll`을 앱 실행 파일 옆에 배치합니다.

- **인코딩** — `D3D11NvEncoder`를 초기화하고 입력 풀을 등록한 뒤 `SetEncodedPacketCallback`으로 콜백을 지정합니다. `StartEncodeThread`로 스레드를 시작하고 `TryEnqueueFrame` 호출마다 결과를 확인하세요.
- **디코딩** — `D3D11NvDecoder`를 초기화하고 디코딩 스레드를 시작한 뒤 `TryEnqueuePacket`으로 패킷을 전달합니다. `AcquireFrame`으로 얻은 프레임은 사용 후 `ReleaseFrame`으로 반납합니다.
- **종료** — 새 입력을 중단하고 프레임을 반납한 뒤 해당 작업 스레드를 정지하고 `Destroy`를 호출합니다.

## 관련 프로젝트

[HoloLink](https://github.com/KommyButterCream/HoloLink) · [ServerSession.cpp](https://github.com/KommyButterCream/HoloLink/blob/main/src/HoloLink.Runtime/ServerSession.cpp)

HoloLink가 캡처와 인코딩에 같은 D3D11 컨텍스트 게이트를 사용하고 입력 프레임을 큐에 넣는 예입니다.

## 라이선스

[MIT](LICENSE.txt) · Copyright (c) 2026 RYLYNN

NvCodec은 CUDA 런타임을 정적으로 링크합니다. 바이너리 배포 전 [외부 구성 요소 고지](THIRD_PARTY_NOTICES.md)에서 NVIDIA 재배포 조건과 H.264 특허 관련 안내를 확인하세요.
