# NvCodec

## 프로젝트 설명

NVIDIA NVENC와 NVDEC를 사용하는 H.264 코덱 DLL이다. Direct3D 11 텍스처를 인코딩하고 H.264 비트스트림을 D3D11에서 사용할 수 있는 프레임으로 디코딩한다.

## 빌드 환경

- Windows 10 또는 11 x64 및 Windows SDK
- Visual Studio 2026의 **C++를 사용한 데스크톱 개발** 워크로드, MSVC v143(NvCodec) 및 v145(D3D11Engine)
- C++20 (MSVC 및 CUDA)
- CUDA Toolkit 12.8 및 Visual Studio 통합 구성 요소 (`CUDA 12.8.props`, `CUDA 12.8.targets`)
- NVIDIA Video Codec SDK 13.0 (별도 설치)
- 실행 시 NVENC·NVDEC를 지원하는 NVIDIA GPU 및 드라이버

## NVIDIA Video Codec SDK 설치

1. [NVIDIA Video Codec SDK](https://developer.nvidia.com/video-codec-sdk) 또는 [이전 버전 목록](https://developer.nvidia.com/video-codec-sdk-archive)에서 13.0 버전을 받아 저장소 밖에 압축을 푼다.
2. 아래 파일이 있는지 확인한다. `Interface`와 `Lib`를 직접 포함하는 폴더가 SDK 루트다.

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

3. PowerShell에서 실제 경로에 맞게 사용자 환경변수를 설정한다. 첫 줄은 현재 터미널에도 즉시 적용된다.

```powershell
$env:NV_CODEC_SDK_PATH = 'C:\RYLYNN\Workspace\Libraries\Video_Codec_SDK_13.0'
[Environment]::SetEnvironmentVariable('NV_CODEC_SDK_PATH', $env:NV_CODEC_SDK_PATH, 'User')
```

4. 실행 중인 Visual Studio를 종료한 뒤 다시 연다. SDK 파일을 찾지 못하면 경로 끝에 `Interface`를 붙였거나 압축 해제 폴더가 한 단계 더 있는지 확인한다. CUDA Toolkit 경로는 별도의 `CUDA_PATH_V12_8`을 사용한다.

## 저장소 배치와 빌드

다음 폴더를 같은 상위 폴더에 배치한다.

```text
Module/
├─ Core/
├─ D3D11Engine/
└─ NvCodec/
```

Visual Studio 2026에서 `NvCodec.sln`을 열고 `Debug|x64` 또는 `Release|x64`로 빌드한다. 결과 DLL은 솔루션의 `x64/Debug/` 또는 `x64/Release/`에 생성된다.

## 라이선스

NvCodec 자체 코드는 [MIT 라이선스](LICENSE.txt)에 따라 배포된다. NVIDIA SDK는 별도로 설치하며 저장소에 추가하지 않는다.
DLL에는 CUDA 런타임이 정적으로 연결된다. 배포 전 [외부 구성 요소 고지](THIRD_PARTY_NOTICES.md)에서 NVIDIA 재배포 조건과 H.264 특허 관련 안내를 확인한다.
