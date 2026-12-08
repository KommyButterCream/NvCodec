# NvCodec

## 프로젝트 설명

NVIDIA NVENC와 NVDEC를 사용하는 H.264 코덱 DLL이다. Direct3D 11 텍스처를 인코딩하고 H.264 비트스트림을 D3D11에서 사용할 수 있는 프레임으로 디코딩한다.

## 빌드 환경

- Windows 10 또는 11 x64 및 Windows SDK
- Visual Studio 2026의 **C++를 사용한 데스크톱 개발** 워크로드와 MSVC v145
- C++20 (MSVC 및 CUDA)
- CUDA Toolkit 13.4.3 및 Visual Studio 통합 구성 요소 (`CUDA 13.4.props`, `CUDA 13.4.targets`)
- NVIDIA Video Codec SDK 13.0.37 (`Nvidia Video Codec SDK/`에 헤더 및 링크 라이브러리 포함)
- 실행 시 NVENC·NVDEC를 지원하는 NVIDIA GPU 및 드라이버

## 저장소 배치와 빌드

다음 폴더를 같은 상위 폴더에 배치한다.

```text
Module/
├─ Core/
├─ D3D11EngineInterface/
└─ NvCodec/
```

Visual Studio 2026에서 `NvCodec.sln`을 열고 `Debug|x64` 또는 `Release|x64`로 빌드한다. 결과 DLL은 솔루션의 `x64/Debug/` 또는 `x64/Release/`에 생성된다.
