#pragma once

#include <cuda_runtime.h>
#include <cstddef> // for std::size_t
#include <cstdint> // for std::uint8_t, std::uint32_t

// 명시적 스트림을 사용한다. 입력·출력 할당 크기와 비중첩 영역은 호출자가 보장한다.
// 입력은 짝수 크기 NV12이며 출력 주소·행 간격은 uchar4 정렬을 만족해야 한다.
// 실행 요청 결과를 반환한다. 호출 전 오류 확인과 GPU 완료 대기는 호출자가 담당한다.
[[nodiscard]] cudaError_t LaunchConvertNV12ToBGRA(
    const std::uint8_t* srcY,
    const std::uint8_t* srcUV,
    std::uint32_t width,
    std::uint32_t height,
    std::size_t srcPitch,
    uchar4* destination,
    std::size_t destinationPitch,
    cudaStream_t stream) noexcept;
