#pragma once

#include <stdint.h> // for uint32_t

// 저지연 H.264 High / CBR 설정이다. 변경하려면 종료 후 재초기화한다.
struct NvEncConfig
{
    uint32_t width = 0;
    uint32_t height = 0;
    // 최소 2이며 2의 거듭제곱이어야 한다.
    uint32_t encodeSlotCount = 4;
    uint32_t frameRateNumerator = 60;
    uint32_t frameRateDenominator = 1;
    uint32_t averageBitrateBps = 5'000'000;
    // 주기적 IDR 간격이다. 즉시 요청은 RequestKeyFrame을 사용한다.
    uint32_t gopLengthFrames = 60;
};
