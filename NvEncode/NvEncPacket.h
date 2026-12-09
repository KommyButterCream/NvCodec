#pragma once

#include <cstdint> // for std::int64_t, std::uint16_t, std::uint32_t, std::uint64_t, std::uint8_t


// 등록된 공유 입력 풀의 슬롯을 가리킨다.
// 큐 등록 성공 후에는 반납 콜백이 올 때까지 원본 사용권을 유지한다.
struct NvEncInputFrame
{
	std::int64_t sourceSlotId = -1;	// 등록된 공유 텍스처의 위치
	std::uint64_t frameId = 0ULL;	// 어느 캡처 프레임인지
	std::uint64_t inputToken = 0;	// 사용권 토큰. 0은 무효이며, 반납 전에는 재사용하지 않는다.
};

// 여러 호출 스레드에서 동시에 호출될 수 있다. 예외·블로킹·엔코더 종료는 금지한다.
using NvEncFrameReleaseCallback = void (*)(const NvEncInputFrame& frame, void* userData);

struct NvEncPacket
{
	const std::uint8_t* data = nullptr;
	std::uint32_t size = 0;
	std::uint64_t frameId = 0;
	std::uint64_t timestamp = 0;
	std::uint16_t frameType = 0;
	bool isKeyFrame = false;
};

// 엔코더가 앱에 통지하는 오류 종류.
// OutputReadFailed 는 프레임 1장 유실로 파이프라인은 계속 살아있고,
// 나머지는 파이프라인이 정지(faulted)했음을 의미한다.
enum class NvEncErrorCode : std::uint32_t
{
	None = 0,
	OutputReadFailed,   // 인코딩은 끝났지만 비트스트림 회수 실패 (프레임 유실, 복구됨)
	OutputTimeout,      // completion event 미신호. NVENC 가 슬롯을 잡고 있어 복구 불가
	OutputUnmapFailed,  // Input Resource Unmap 실패. 매핑이 누적되므로 복구 불가
	SlotRingCorrupted,  // pending 프레임 링 상태 불일치
	EncoderFaulted,     // 유실이 연속 누적되어 세션을 포기
	SharedInputFailed,  // 공유 입력 접근 또는 동기화 실패
};
