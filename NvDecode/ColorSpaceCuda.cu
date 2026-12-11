#include "ColorSpaceCuda.cuh"

#include <device_launch_parameters.h>

#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t
#include <limits> // for std::numeric_limits

namespace NvDecodeCuda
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
        cudaSurfaceObject_t destinationSurface)
    {
        // 스레드 하나가 NV12 픽셀 하나를 변환해 출력 surface에 직접 기록한다.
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

        // Surface의 x 좌표는 픽셀 번호가 아니라 바이트 단위(BGRA 이므로 uchar4 를 곱한다)
        const std::int32_t destinationX = static_cast<std::int32_t>(static_cast<std::size_t>(x) * sizeof(uchar4));

        // BGRA Texture Surface에 직접 저장
        surf2Dwrite(
            pixel,
            destinationSurface,
            destinationX,
            static_cast<std::int32_t>(y));
    }

    __global__ void NV12ToBGRA2x2Kernel(
        const std::uint8_t* __restrict__ yPlane,
        const std::uint8_t* __restrict__ uvPlane,
        std::uint32_t width,
        std::uint32_t height,
        std::size_t sourcePitch,
        cudaSurfaceObject_t destinationSurface)
    {
        // 스레드 하나가 UV 를 공유하는 2x2 픽셀을 변환해 surface 에 기록한다.
        const std::uint32_t x = (blockIdx.x * blockDim.x + threadIdx.x) * 2U;
        const std::uint32_t y = (blockIdx.y * blockDim.y + threadIdx.y) * 2U;

        if (x >= width || y >= height)
        {
            return;
        }

        const std::size_t uvOffset = static_cast<std::size_t>(y / 2U) * sourcePitch + x;
        const std::int32_t u = static_cast<std::int32_t>(uvPlane[uvOffset]) - 128;
        const std::int32_t v = static_cast<std::int32_t>(uvPlane[uvOffset + 1U]) - 128;

        // 네 픽셀이 공유하는 색차 계산을 한 번 수행한다.
        const std::int32_t redOffset = (403 * v + 128) >> 8;
        const std::int32_t greenOffset = (48 * u + 120 * v + 128) >> 8;
        const std::int32_t blueOffset = (475 * u + 128) >> 8;

        // 실행 함수가 짝수 크기를 보장하므로 x+1, y+1 도 유효
#pragma unroll
        for (std::uint32_t dy = 0; dy < 2U; ++dy)
        {
            const std::uint32_t pixelY = y + dy;
            const std::size_t rowOffset = static_cast<std::size_t>(pixelY) * sourcePitch;
#pragma unroll
            for (std::uint32_t dx = 0; dx < 2U; ++dx)
            {
                const std::uint32_t pixelX = x + dx;
                const std::int32_t luma = yPlane[rowOffset + pixelX];

                uchar4 pixel = {};
                pixel.x = ClampToByte(luma + blueOffset);
                pixel.y = ClampToByte(luma - greenOffset);
                pixel.z = ClampToByte(luma + redOffset);
                pixel.w = 255;

                // surface의 가로 좌표는 바이트 단위로 전달한다.
                const std::int32_t destinationX =
                    static_cast<std::int32_t>(
                        static_cast<std::size_t>(pixelX) * sizeof(uchar4));

                surf2Dwrite(
                    pixel,
                    destinationSurface,
                    destinationX,
                    static_cast<std::int32_t>(pixelY));
            }
        }
    }
}

cudaError_t LaunchConvertNV12ToBGRA(
    const std::uint8_t* srcY,
    const std::uint8_t* srcUV,
    std::uint32_t width,
    std::uint32_t height,
    std::size_t srcPitch,
    cudaSurfaceObject_t destinationSurface,
    cudaStream_t stream) noexcept
{
    // NV12 입력과 surface 핸들, 주소 계산 및 실행 범위를 검사한다.
    if (!srcY ||
        !srcUV ||
        destinationSurface == 0 ||
        !stream ||
        width == 0 ||
        height == 0 ||
        (width % 2U) != 0 ||
        (height % 2U) != 0 ||
        srcPitch < width)
    {
        return cudaErrorInvalidValue;
    }

    // 실제 할당 크기는 호출자가 보장하고 행 주소 계산의 오버플로를 차단한다.
    constexpr std::size_t maxSize = (std::numeric_limits<std::size_t>::max)();

    if (srcPitch > maxSize / height)
    {
        return cudaErrorInvalidValue;
    }

    // surface 쓰기에 사용하는 바이트 x 좌표와 행 좌표의 정수 범위를 제한한다.
    constexpr std::uint32_t maxCoordinate = static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)());

    if (width > maxCoordinate / sizeof(uchar4) || height > maxCoordinate)
    {
        return cudaErrorInvalidValue;
    }

    constexpr std::uint32_t blockSide = 16;
    const std::uint32_t gridWidth = (width - 1U) / blockSide + 1U;
    const std::uint32_t gridHeight = (height - 1U) / blockSide + 1U;

    if (gridWidth > 2147483647U || gridHeight > 65535U)
    {
        return cudaErrorInvalidConfiguration;
    }

    const dim3 block(blockSide, blockSide);
    const dim3 grid(gridWidth, gridHeight);

    NvDecodeCuda::NV12ToBGRAKernel<<<grid, block, 0, stream>>> (
        srcY,
        srcUV,
        width,
        height,
        srcPitch,
        destinationSurface);

    return cudaGetLastError();
}

cudaError_t LaunchConvertNV12ToBGRA2x2(
    const std::uint8_t* srcY,
    const std::uint8_t* srcUV,
    std::uint32_t width,
    std::uint32_t height,
    std::size_t srcPitch,
    cudaSurfaceObject_t destinationSurface,
    cudaStream_t stream) noexcept
{
    // 입력과 좌표 범위를 검사하고 2×2 픽셀 단위로 변환 커널을 제출한다.
    if (!srcY ||
        !srcUV ||
        destinationSurface == 0 ||
        !stream ||
        width == 0 ||
        height == 0 ||
        (width % 2U) != 0 ||
        (height % 2U) != 0 ||
        srcPitch < width)
    {
        return cudaErrorInvalidValue;
    }

    // 실제 할당 크기는 호출자가 보장하고 행 주소 계산의 오버플로를 차단한다.
    constexpr std::size_t maxSize = (std::numeric_limits<std::size_t>::max)();

    if (srcPitch > maxSize / height)
    {
        return cudaErrorInvalidValue;
    }

    constexpr std::uint32_t maxCoordinate = static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)());

    if (width > maxCoordinate / sizeof(uchar4) || height > maxCoordinate)
    {
        return cudaErrorInvalidValue;
    }

    // 스레드 하나가 가로·세로 두 픽셀씩 처리한다.
    const std::uint32_t quadWidth = width / 2U;
    const std::uint32_t quadHeight = height / 2U;

    constexpr std::uint32_t blockWidth = 16;
    constexpr std::uint32_t blockHeight = 16;

    const std::uint32_t gridWidth = (quadWidth - 1U) / blockWidth + 1U;
    const std::uint32_t gridHeight = (quadHeight - 1U) / blockHeight + 1U;

    if (gridWidth > 2147483647U || gridHeight > 65535U)
    {
        return cudaErrorInvalidConfiguration;
    }

    const dim3 block(blockWidth, blockHeight);
    const dim3 grid(gridWidth, gridHeight);

    NvDecodeCuda::NV12ToBGRA2x2Kernel<<<grid, block, 0, stream>>>(
        srcY,
        srcUV,
        width,
        height,
        srcPitch,
        destinationSurface);

    return cudaGetLastError();
}
