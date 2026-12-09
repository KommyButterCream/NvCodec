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
// None 이외의 오류는 Faulted로 전환한다. 복구는 종료 후 재초기화한다.
enum class NvEncErrorCode : std::uint32_t
{
	None = 0,
	OutputReadFailed,   // 비트스트림 회수 실패
	OutputTimeout,      // completion event 미신호. NVENC 가 슬롯을 잡고 있어 복구 불가
	OutputUnmapFailed,  // Input Resource Unmap 실패. 매핑이 누적되므로 복구 불가
	SlotRingCorrupted,  // pending 프레임 링 상태 불일치
	EncoderFaulted,     // 제출·대기·종료 등 파이프라인 오류
	SharedInputFailed,  // 공유 입력 접근 또는 동기화 실패
};
