#pragma once

#include <cuda_runtime.h>
#include <cstddef> // for std::size_t
#include <cstdint> // for std::uint8_t, std::uint32_t

// 실행 요청 결과를 반환한다. GPU 완료는 호출자가 stream으로 확인한다.
cudaError_t LaunchConvertNV12ToBGRA(
    const std::uint8_t* srcY,
    const std::uint8_t* srcUV,
    std::uint32_t width,
    std::uint32_t height,
    std::size_t srcPitch,
    uchar4* destination,
    std::size_t destinationPitch,
    cudaStream_t stream);
