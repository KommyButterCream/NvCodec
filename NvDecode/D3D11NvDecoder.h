#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d11_1.h>

#include <cstdint>

#include "NvDecConfig.h"

#ifdef BUILD_D3D11_NVIDIA_CODEC_DLL
#define D3D11_NVIDIA_DECODER_API __declspec(dllexport)
#else
#define D3D11_NVIDIA_DECODER_API __declspec(dllimport)
#endif

class ID3D11ImmediateContextGate;
class D3D11NvDecoder_Impl;

class D3D11_NVIDIA_DECODER_API D3D11NvDecoder
{
public:
	// 디코딩이 끝난 프레임 한 장.
	//
	// AcquireFrame 이 돌려준 뒤부터 ReleaseFrame 을 부를 때까지 texture 는
	// 디코더가 덮어쓰지 않는다. 반납하기 전까지 렌더링에 그대로 써도 된다.
	// 반납을 빼먹으면 그 슬롯이 영구히 묶여 이후 프레임이 버려진다.
	// Frame 주소는 마지막 반납 이후 다음 프레임에 재사용될 수 있다.
	// texture의 COM 참조만 유지해도 슬롯 재사용을 막지는 못한다.
	struct Frame
	{
		ID3D11Texture2D* texture = nullptr;
		HANDLE sharedHandle = nullptr;
		uint64_t timestamp = 0;

		// 출력 풀의 슬롯 번호. 풀 등록 소비자에는 poolGeneration과 함께 전달한다.
		// Frame 포인터 자체는 ReleaseFrame에 그대로 반환해야 한다.
		uint32_t slot = 0;

		// 출력 풀 재생성 시 변경된다. 프레임별 고유 ID는 아니다.
		uint64_t poolGeneration = 0;
	};

	// 빌린 legacy 핸들이므로 CloseHandle하면 안 된다.
	// 프레임 콜백 또는 유효한 프레임 참조를 보유한 상태에서 조회한다.
	// 공유 리소스를 여는 동안 참조를 유지하고, 세대 변경 시 등록한 풀을 교체한다.
	struct SharedOutputPool
	{
		uint32_t count = 0;
		uint64_t generation = 0;
		HANDLE handles[32] = {};
	};
	bool GetSharedOutputPool(SharedOutputPool& pool) const;

	using ErrorCallback = void (*)(NvDecErrorCode errorCode, void* userData);

	// 디코드 스레드가 프레임 하나를 완성할 때마다 부른다.
	// frame 은 콜백이 반환할 때까지만 유효하다 — 스레드가 곧바로 반납한다.
	// 콜백 밖에서도 프레임을 유지하려면 반환 전에 RetainFrame을 호출하고,
	// 비동기 소비 완료 또는 폐기 시 유지한 참조마다 ReleaseFrame으로 반납한다.
	using FrameCallback = void (*)(const Frame& frame, void* userData);

	// =====================================================================
	// 생성 / 소멸
	// =====================================================================
	D3D11NvDecoder();
	~D3D11NvDecoder();

	D3D11NvDecoder(const D3D11NvDecoder&) = delete;
	D3D11NvDecoder& operator=(const D3D11NvDecoder&) = delete;

	// =====================================================================
	// 초기화 / 종료
	// =====================================================================

	// contextGate 는 이 device 의 immediate context 를 쓰는 모든 주체가
	// 공유하는 게이트여야 한다. 디코더는 CUDA-D3D11 interop 으로
	// 매 프레임 D3D11 리소스를 매핑하므로, 렌더 스레드와 같은 컨텍스트를
	// 쓴다면 게이트 없이는 보호되지 않는다.
	// 단일 스레드에서만 컨텍스트를 쓴다면 명시적으로 nullptr 을 넘긴다.
	//
	// 주의: 게이트를 획득한 상태로 이 클래스의 어떤 함수도 호출하지 말 것.
	// 게이트는 재귀 획득이 불가능해 데드락이 발생한다.
	bool Initialize(
		ID3D11Device* device,
		const NvDecConfig& config,
		ID3D11ImmediateContextGate* contextGate);

	// 기본 설정으로 초기화하는 짧은 형태.
	bool Initialize(
		ID3D11Device* device,
		ID3D11ImmediateContextGate* contextGate,
		bool sharedOutputTextureMode = false);

	// 호스트 입력을 중단하고, 같은 스레드가 보유한 프레임은 먼저 반납한다.
	// 다른 소비자는 Stop/Destroy의 완료를 기다리기 전에 보유 프레임을 반납해야 한다.
	void Destroy();

	// =====================================================================
	// 디코드 스레드 제어
	// =====================================================================

	// 큐에서 패킷을 꺼내 이 디코더에 먹이는 워커를 시작한다.
	// 결과는 SetFrameCallback 으로 등록한 콜백에 도착한다.
	// Destroy 가 자동으로 멈추므로 종료 순서를 신경 쓸 필요가 없다.
	bool StartDecodeThread();
	void StopDecodeThread();

	// 압축 패킷을 FIFO에 복사한다. 성공하면 원본 데이터는 즉시 재사용할 수 있다.
	// 포화·종료·잘못된 입력이면 기존 패킷을 유지하고 false를 반환한다.
	// 실패한 패킷은 순서대로 재시도하거나 세션을 중단한다.
	// 크기 0인 입력은 허용하지 않으며 EOS 전달 용도로 사용하지 않는다.
	bool EnqueuePacket(const NvDecPacket& packet);

	// =====================================================================
	// 콜백 등록
	// =====================================================================
	// 초기화 후 StartDecodeThread 또는 첫 Parse 전에 등록한다. 세션 중 변경은 무시한다.
	// 콜백에서 예외 전파·Stop·Destroy·파서 재진입을 하지 않는다.
	// userData는 처리 종료까지 유지하며, 수명 제어와 콜백 등록은 호스트가 직렬화한다.
	void SetFrameCallback(FrameCallback callback, void* userData);

	// 프레임을 유실하거나 파이프라인이 정지했을 때 통지받는다.
	// 위 등록 규약을 따른다. 처리 호출 스레드에서 실행되므로 블로킹 작업을 피한다.
	// 오류 콜백에서는 상세 오류 조회 또는 알림 전달만 수행한다.
	// Parse/AcquireFrame/GetSharedOutputPool/Stop/Destroy로 재진입하지 않는다.
	void SetErrorCallback(ErrorCallback callback, void* userData);

	// =====================================================================
	// 비트스트림 투입
	// =====================================================================

	// timestamp 는 NVDEC 를 그대로 통과해 Frame::timestamp 로 돌아온다.
	// 앱이 디코딩 결과를 원본 프레임과 짝짓는 유일한 수단이다.
	// (예전에는 CUVID_PKT_TIMESTAMP 플래그만 세우고 값을 넣지 않아 항상 0 이었다.)
	// 직접 Parse와 내장 워커 방식은 혼용하지 않는다.
	// 같은 스레드가 보유한 프레임은 다음 Parse 전에 반납한다.
	// 재설정이 반납을 기다릴 수 있으므로 장기 보유 시 다른 스레드에서 반납해야 한다.
	bool Parse(const uint8_t* data, uint32_t size, uint64_t timestamp = 0,
		bool endOfPicture = true, bool endOfStream = false, bool discontinuity = false);

	// =====================================================================
	// 프레임 수신
	// =====================================================================

	// 준비된 프레임을 하나 꺼낸다. 없으면 nullptr.
	// 반환된 프레임은 반드시 ReleaseFrame 으로 돌려줘야 한다.
	Frame* AcquireFrame();

	// AcquireFrame 으로 받은 프레임을 반납한다. 슬롯이 다시 쓰인다.
	void ReleaseFrame(Frame* frame);
	// 이미 보유한 원본 프레임의 참조만 추가한다. 성공한 횟수만큼 반납한다.
	// 마지막 반납 이후의 포인터는 재사용하지 않는다. 풀 세대로 이 오용을 판별할 수는 없다.
	bool RetainFrame(const Frame& frame);

	// true 면 이후 디코딩이 진행되지 않는다. 복구하려면 Destroy 후 재초기화.
	bool IsFaulted() const;
	// 마지막으로 초기화한 오류 기록 중 최초 실패를 조회한다.
	NvDecErrorCode GetLastError() const;
	NvDecErrorInfo GetLastErrorInfo() const;

private:
	D3D11NvDecoder_Impl* m_impl = nullptr;
};
