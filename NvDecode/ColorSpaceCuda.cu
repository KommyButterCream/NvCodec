#include "ColorSpaceCuda.cuh"
#include <device_launch_parameters.h>

#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t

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
    cudaStream_t stream)
{
    // NV12 샘플 단위와 행 간격을 검사한다.
    if (!srcY ||
        !srcUV || 
        !destination ||
        width == 0 ||
        height == 0 ||
        (width % 2U) != 0 ||
        (height % 2U) != 0 ||
        srcPitch < width ||
        destinationPitch / sizeof(uchar4) < width)
    {
        return cudaErrorInvalidValue;
    }

    const cudaError_t previousError = cudaGetLastError();
    if (previousError != cudaSuccess)
    {
        return previousError;
    }

    constexpr unsigned int blockSide = 16;
    const unsigned int gridWidth = (static_cast<unsigned int>(width) - 1) / blockSide + 1;
    const unsigned int gridHeight = (static_cast<unsigned int>(height) - 1) / blockSide + 1;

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
