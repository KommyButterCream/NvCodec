#pragma once

#include <cstdint> // for std::int32_t, std::int64_t, std::uint16_t, std::uint32_t, std::uint64_t, std::uint8_t

// 저지연 H.264 High / CBR 설정이다. 변경하려면 종료 후 재초기화한다.
struct NvEncConfig
{
	// 주기적인 IDR을 생략한다. 접속 및 복구 시 RequestKeyFrame으로 요청한다.
	static constexpr std::uint32_t InfiniteGop = 0xFFFFFFFFU;

	std::uint32_t width = 0;
	std::uint32_t height = 0;

	std::uint32_t encodeSlotCount = 4;     // 최소 2이며 2의 거듭제곱이어야 한다.
	std::uint32_t frameRateNumerator = 60;
	std::uint32_t frameRateDenominator = 1;
	std::uint32_t averageBitrateBps = 5'000'000;

	std::uint32_t gopLengthFrames = 60;   // IDR 간격 또는 InfiniteGop
	std::uint32_t vbvBufferFrames = 1;    // 평균 프레임 단위의 VBV 비트 예산. 입력 슬롯 수와 무관하다.
};

// 공유 입력을 식별하는 정보다. 이 구조체 자체는 텍스처나 사용권을 소유하지 않는다.
// 호스트는 제출 전에 inputToken에 대응하는 캡처 사용권을 보관한다.
// 접수 성공 시 반납 콜백에서, 접수 실패 시 호스트가 직접 사용권을 반납한다.
struct NvEncInputFrame
{
	std::int64_t sourceSlotId = -1; // 등록된 공유 입력 풀의 슬롯 번호
	std::uint64_t frameId = 0ULL;   // 출력 패킷에 전달할 원본 프레임 식별자
	std::uint64_t inputToken = 0;   // 호스트의 사용권 식별자. 0은 무효다.
};

// 접수한 입력을 더 이상 사용하지 않을 때 호출한다. 인코딩 완료 통지는 아니다.
// 호스트는 inputToken으로 보관한 사용권을 찾아 반납한다.
// 미반납 입력 사이에서 토큰은 고유해야 하며, 반납 처리가 끝나기 전에 재사용하지 않는다.
// 여러 스레드에서 동시에 호출될 수 있다. frame 참조는 콜백 동안만 유효하다.
// 예외 전파·블로킹·인코더 정지·파괴를 하지 않는다.
using NvEncFrameReleaseCallback = void (*)(const NvEncInputFrame& frame, void* userData);

// 인코딩 결과를 빌려 보는 구조체다. data의 저장소를 소유하지 않는다.
// packet 참조와 data는 출력 콜백이 실행되는 동안만 유효하다.
// 구조체를 복사해도 바이트 저장소의 수명이 연장되지 않는다.
// 콜백 이후 사용할 데이터는 콜백 안에서 호스트 소유 저장소로 복사한다.
struct NvEncPacket
{
	const std::uint8_t* data = nullptr;
	std::uint32_t size = 0;
	std::uint64_t frameId = 0;
	std::uint64_t timestamp = 0;
	std::uint16_t frameType = 0;
	bool isKeyFrame = false;
};

// 입력 접수 결과이며 인코딩 완료 여부와는 별개다.
enum class NvEncEnqueueResult : std::uint32_t
{
	Success = 0, // 인코더가 반납 책임을 인수함
	NotRunning, // 세션 미시작 또는 입력 접수 중단
	InvalidFrame, // 잘못된 입력 토큰 또는 공유 슬롯
	EncoderFaulted // 인코더 오류 상태
};

// 오류가 발생한 처리 영역이다.
// 오류 기록과 실행 중 Faulted 전환은 별도로 처리한다.
enum class NvEncErrorCode : std::uint32_t
{
	None = 0,
	OutputReadFailed,   // 비트스트림 회수 실패
	OutputTimeout,      // 출력 회수 또는 완료 이벤트 대기 시간 초과
	OutputUnmapFailed,  // Input Resource Unmap 실패. 매핑이 누적되므로 복구 불가
	SlotRingCorrupted,  // pending 프레임 링 상태 불일치
	EncoderFaulted,     // 제출·대기·종료 등 파이프라인 오류
	SharedInputFailed,  // 공유 입력 접근 또는 동기화 실패
};

// 최초 실패의 분류와 원래 오류를 보존한다.
// nativeHResult와 nvencStatus 중 해당 오류에 사용하는 필드만 설정한다.
struct NvEncErrorInfo
{
	NvEncErrorCode code = NvEncErrorCode::None;
	std::int32_t nativeHResult = 0;
	std::uint32_t nvencStatus = 0;

	// DLL 내부 문자열 리터럴. 수정·해제하지 않으며 DLL 언로드 후 사용하지 않는다.
	const char* operation = nullptr;
};
