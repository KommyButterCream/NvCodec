#include "ColorSpaceCuda.cuh"
#include <device_launch_parameters.h>

#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t, std::uintptr_t
#include <limits> // for std::numeric_limits

namespace
{
    __device__ __forceinline__ std::uint8_t ClampToByte(std::int32_t value)
    {
        if (value < 0)
        {
            return 0;
        }

        if (value > 255)
        {
            return 255;
        }

        return static_cast<std::uint8_t>(value);
    }

    __global__ void NV12ToBGRAKernel(
        const std::uint8_t* __restrict__ yPlane,
        const std::uint8_t* __restrict__ uvPlane,
        std::uint32_t width,
        std::uint32_t height,
        std::size_t sourcePitch,
        uchar4* __restrict__ destination,
        std::size_t destinationPitch)
    {
        const std::uint32_t x = blockIdx.x * blockDim.x + threadIdx.x;
        const std::uint32_t y = blockIdx.y * blockDim.y + threadIdx.y;

        if (x >= width || y >= height)
        {
            return;
        }

        const std::size_t yOffset = static_cast<std::size_t>(y) * sourcePitch + x;
        const std::size_t uvOffset = static_cast<std::size_t>(y / 2U) * sourcePitch + (x & ~1U);
        const std::int32_t luma = yPlane[yOffset];
        const std::int32_t u = static_cast<std::int32_t>(uvPlane[uvOffset]) - 128;
        const std::int32_t v = static_cast<std::int32_t>(uvPlane[uvOffset + 1]) - 128;

        // 기존 인코더와 맞춘 BT.709 전체 범위 변환식을 유지한다.
        const std::int32_t red = luma + ((403 * v + 128) >> 8);
        const std::int32_t green = luma - ((48 * u + 120 * v + 128) >> 8);
        const std::int32_t blue = luma + ((475 * u + 128) >> 8);

        uchar4 pixel = {};
        pixel.x = ClampToByte(blue);
        pixel.y = ClampToByte(green);
        pixel.z = ClampToByte(red);
        pixel.w = 255;

        auto* row = reinterpret_cast<uchar4*>(
            reinterpret_cast<std::uint8_t*>(destination) + static_cast<std::size_t>(y) * destinationPitch);
        
        row[x] = pixel;
    }
}

cudaError_t LaunchConvertNV12ToBGRA(
    const std::uint8_t* srcY,
    const std::uint8_t* srcUV,
    std::uint32_t width,
    std::uint32_t height,
    std::size_t srcPitch,
    uchar4* destination,
    std::size_t destinationPitch,
    cudaStream_t stream) noexcept
{
    // 명시적 스트림, NV12 샘플 단위와 출력 행 정렬을 검사한다.
    if (!srcY ||
        !srcUV || 
        !destination ||
        !stream ||
        width == 0 ||
        height == 0 ||
        (width % 2U) != 0 ||
        (height % 2U) != 0 ||
        srcPitch < width ||
        destinationPitch / sizeof(uchar4) < width ||
        (reinterpret_cast<std::uintptr_t>(destination) % alignof(uchar4)) != 0 ||
        (destinationPitch % alignof(uchar4)) != 0)
    {
        return cudaErrorInvalidValue;
    }

    // 실제 할당 크기는 호출자가 보장하고 여기서는 주소 계산의 오버플로를 차단한다.
    constexpr std::size_t maxSize = (std::numeric_limits<std::size_t>::max)();
    if (srcPitch > maxSize / height || destinationPitch > maxSize / height)
    {
        return cudaErrorInvalidValue;
    }

    constexpr std::uint32_t blockSide = 16;
    const std::uint32_t gridWidth = (width - 1U) / blockSide + 1U;
    const std::uint32_t gridHeight = (height - 1U) / blockSide + 1U;

    // 현재 지원하는 CUDA 장치의 2차원 grid 범위 안에서 실행한다.
    if (gridWidth > 2147483647U || gridHeight > 65535U)
    {
        return cudaErrorInvalidConfiguration;
    }

    const dim3 block(blockSide, blockSide);
    const dim3 grid(gridWidth, gridHeight);
    
    NV12ToBGRAKernel<<<grid, block, 0, stream>>>(
        srcY, 
        srcUV,
        width,
        height,
        srcPitch, 
        destination,
        destinationPitch);

    return cudaGetLastError();
}
