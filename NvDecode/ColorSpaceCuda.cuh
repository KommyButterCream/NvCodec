#pragma once

#include <cuda_runtime.h>

#include <cstddef> // for std::size_t
#include <cstdint> // for std::uint8_t, std::uint32_t

// 입력은 짝수 크기 NV12이며, 출력은 같은 크기의 BGRA surface다.
// 호출자는 입력과 매핑된 출력 배열·surface를 GPU 작업 완료까지 유지한다.
// 실행 요청 결과만 반환하며, 오류 확인과 완료 대기는 호출자가 담당한다.
[[nodiscard]] cudaError_t LaunchConvertNV12ToBGRA(
    const std::uint8_t* srcY,
    const std::uint8_t* srcUV,
    std::uint32_t width,
    std::uint32_t height,
    std::size_t srcPitch,
    cudaSurfaceObject_t destinationSurface,
    cudaStream_t stream) noexcept;

// 스레드 하나가 2×2 픽셀을 처리하며, 입력·출력 수명 규약은 naive 경로와 같다.
[[nodiscard]] cudaError_t LaunchConvertNV12ToBGRA2x2(
    const std::uint8_t* srcY,
    const std::uint8_t* srcUV,
    std::uint32_t width,
    std::uint32_t height,
    std::size_t srcPitch,
    cudaSurfaceObject_t destinationSurface,
    cudaStream_t stream) noexcept;
