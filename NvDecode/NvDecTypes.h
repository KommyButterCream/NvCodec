#pragma once

#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t, std::uint64_t

// H.264 / 8비트 / YUV 4:2:0 / 프로그레시브 입력을 지원한다.
// 색상 변환은 현재 인코더에 맞춘 BT.709 전체 범위 NV12를 전제로 한다.

// 출력 부족·지연은 프레임을 건너뛰고 계속 처리한다.
// 파싱·디코딩·출력 처리·재설정 실패는 세션을 오류 상태로 전환한다.
enum class NvDecErrorCode : std::uint32_t
{
	None = 0,
	OutputUnavailable, // 출력 슬롯 또는 공유 텍스처 접근권을 확보하지 못함
	OutputNotConsumed,  // 소비자가 가져가지 않은 오래된 출력을 건너뜀
	ParseFailed,        // 비트스트림 파싱 실패
	DecodeFailed,       // 지원하지 않는 입력 또는 디코더 생성·디코딩 실패
	DisplayFailed,      // 디코딩 결과의 변환·복사·출력 처리 실패
	ReconfigureFailed,  // 스트림 변경에 따른 재설정 실패
	DecoderFaulted,     // 기타 복구 불가능한 내부 오류
};

// 최초 실패의 분류와 원본 오류를 보존
// HRESULT, CUDA Driver, CUDA Runtime 중 해당 오류 값만 설정
struct NvDecErrorInfo
{
	NvDecErrorCode code = NvDecErrorCode::None;

	std::int32_t nativeHResult = 0;
	std::int32_t cudaResult = 0;
	std::int32_t cudaRuntimeResult = 0;

	const char* operation = nullptr;
	const char* sourceFile = nullptr;
	std::uint32_t sourceLine = 0;
};

// 입력 큐에 복사한 결과이며 비동기 디코딩의 성공 여부와는 별개다.
enum class NvDecEnqueueResult : std::uint32_t
{
    Success = 0,       // 입력 큐에 복사 완료
    QueueFull,         // 소비 중인 항목을 포함해 빈 자리가 없음
    NotRunning,        // 입력 큐 미생성 또는 종료
    InvalidPacket,     // 데이터가 없거나 크기가 0
    PacketTooLarge,    // 설정 상한 또는 버퍼 표현 범위 초과
    OutOfMemory,       // 버퍼 확장 실패
    DecoderFaulted     // 디코더 오류 상태
};

// 압축 비트스트림 한 덩어리. 큐가 복사하므로 data는 등록 함수가 반환할 때까지만 유효하면 된다.
struct NvDecPacket
{
	const std::uint8_t* data = nullptr;
	std::size_t size = 0;

	// NVDEC 를 그대로 통과해 Frame::timestamp 로 돌아온다.
	// 앱이 디코딩 결과를 원본 프레임과 짝짓는 유일한 수단이다.
	std::uint64_t timestamp = 0;
};

// 디코더 설정.
//
// 디코더는 해상도를 스트림에서 읽어오므로 엔코더처럼 런타임 재설정할 항목이 없다.
// 전부 Initialize 에서만 정한다.
struct NvDecConfig
{
	// 처리 중인 패킷을 포함한 최대 보관 개수다. 1 이상이며 2의 거듭제곱일 필요는 없다.
	std::uint32_t inputQueueDepth = 8;

	// 항목마다 처음 확보할 바이트 수다. 1 이상이며 maxPacketSize 이하여야 한다.
	// 더 큰 입력은 필요할 때 확장하며, 반납 후에도 확보한 공간을 유지한다.
	std::size_t initialPacketCapacity = 512 * 1024;

	// 패킷 하나의 안전 상한이다. 초과 입력은 거부하며 std::uint32_t 범위 이내여야 한다.
	// 기본값은 모든 스트림의 IDR 크기를 보장하지 않는다. 송신 설정에 맞춰 조정한다.
	// 버퍼 크기의 합계 상한은 inputQueueDepth * maxPacketSize다.
	// 확장 중의 임시 버퍼와 컨테이너·할당자 오버헤드는 별도다.
	std::size_t maxPacketSize = 16 * 1024 * 1024;

	// 출력 슬롯 수. 2 의 n 승이며 최소 2.
	//
	// 앱이 ReleaseFrame 하지 않고 동시에 들고 있을 수 있는 프레임 수를 결정한다.
	// 슬롯은 FIFO 로 재사용되므로, 앱이 프레임 하나를 오래 붙잡으면
	// 그 슬롯 차례가 돌아왔을 때 새 프레임이 버려진다.
	// 일반적인 렌더러는 한 번에 한 장만 들고 있으므로 8 이면 충분하다.
	std::uint32_t outputSlotCount = 8;

	// 출력 텍스처를 공유 텍스처로 만든다. 다른 D3D11 디바이스에서 열어 쓸 때.
	bool sharedOutputTextureMode = false;

	// sharedOutputTextureMode가 필요하다.
	// 현재 CUDA 등록 경로에 맞춰 legacy 공유 핸들과 keyed mutex를 사용한다.
	bool sharedOutputKeyedMutex = false;

	// 앱이 프레임을 못 따라갈 때 몇 장까지 밀리도록 둘지.
	// 이보다 밀리면 최신 프레임으로 건너뛴다(라이브 영상은 최신이 중요하다).
	// 0이면 이 지연 기준에 따른 건너뛰기를 사용하지 않는다.
	std::uint32_t maxOutputLagFrames = 3;

	// NVDEC 파서가 관리할 디코드 서페이스 상한.
	std::uint32_t maxDecodeSurfaces = 20;
};
