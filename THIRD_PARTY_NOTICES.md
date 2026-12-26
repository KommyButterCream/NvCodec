# NvCodec third-party notices

NvCodec 자체 코드에는 [MIT 라이선스](LICENSE.txt)가 적용된다. NVIDIA Video Codec SDK와 CUDA Toolkit은 별도로 설치한다.
아래 헤더 고지는 해당 파일에만 적용된다. NVIDIA의 다른 구성 요소에는 각각의 이용 및 재배포 조건이 적용된다.

## 배포 시 확인 사항

- NvCodec 바이너리를 배포할 때는 이 문서와 LICENSE.txt를 함께 제공하고 실제 사용한 SDK 버전의 약관을 확인한다.
- CUDA 런타임은 DLL에 정적으로 연결된다. SDK 원본, 링크용 라이브러리와 드라이버를 배포 패키지에 임의로 포함하지 않는다.
- H.264 특허 허락 범위는 배포 지역과 사용 방식에 따라 별도로 확인한다. [Via LA AVC/H.264 프로그램](https://www.via-la.com/licensing-programs/avc-h-264/)을 참고한다.

## NVIDIA Video Codec SDK

NvCodec uses `nvEncodeAPI.h`, `nvcuvid.h` and `cuviddec.h`. Each header carries the following notice.

```text
/*
 * This copyright notice applies to this header file only:
 *
 * Copyright (c) 2010-2024 NVIDIA Corporation
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use,
 * copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the software, and to permit persons to whom the
 * software is furnished to do so, subject to the following
 * conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */
```

For other SDK materials, consult the [NVIDIA Video Codec SDK License Agreement](https://developer.nvidia.com/nvidia-video-codec-sdk-license-agreement).
Review any H.264 patent licensing requirements for the intended use and distribution separately.

## NVIDIA CUDA Runtime

NvCodec links the CUDA runtime statically through `cudart_static.lib`. Distributing NvCodec.dll therefore includes CUDA runtime code.
The [CUDA 12.8.1 EULA](https://docs.nvidia.com/cuda/archive/12.8.1/pdf/EULA.pdf) lists the Windows static runtime in the CUDA supplement.
Follow the SDK distribution requirements in section 1.1.2, including compatible distribution terms and protection of NVIDIA's rights.
If distributing modified CUDA samples or derivative works of those samples, include the sample notice specified there.
