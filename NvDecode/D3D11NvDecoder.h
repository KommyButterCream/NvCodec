#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "NvDecTypes.h"

#include <Windows.h>
#include <d3d11.h>

#include <cstdint> // for std::uint8_t, std::uint32_t, std::uint64_t
#include <memory> // for std::unique_ptr

#ifndef D3D11_NVIDIA_DECODER_API
#ifdef BUILD_D3D11_NVIDIA_CODEC_DLL
#define D3D11_NVIDIA_DECODER_API __declspec(dllexport)
#else
#define D3D11_NVIDIA_DECODER_API __declspec(dllimport)
#endif
#endif

class ID3D11ImmediateContextGate;
class D3D11NvDecoder_Impl;

class D3D11NvDecoder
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
		std::uint64_t timestamp = 0;

		// 출력 풀의 슬롯 번호. 풀 등록 소비자에는 poolGeneration과 함께 전달한다.
		// Frame 포인터 자체는 ReleaseFrame에 그대로 반환해야 한다.
		std::uint32_t slot = 0;

		// 출력 풀 재생성 시 변경된다. 프레임별 고유 ID는 아니다.
		std::uint64_t poolGeneration = 0;
	};

	// 빌린 legacy 핸들이므로 CloseHandle하면 안 된다.
	// 프레임 콜백 또는 유효한 프레임 참조를 보유한 상태에서 조회한다.
	// 공유 리소스를 여는 동안 참조를 유지하고, 세대 변경 시 등록한 풀을 교체한다.
	struct SharedOutputPool
	{
		std::uint32_t count = 0;
		std::uint64_t generation = 0;
		HANDLE handles[32] = {};
	};

	using ErrorCallback = void (*)(NvDecErrorCode errorCode, void* userData);

	// 디코드 스레드가 프레임 하나를 완성할 때마다 부른다.
	// frame 은 콜백이 반환할 때까지만 유효하다 — 스레드가 곧바로 반납한다.
	// 콜백 밖에서도 프레임을 유지하려면 반환 전에 RetainFrame을 호출하고,
	// 비동기 소비 완료 또는 폐기 시 유지한 참조마다 ReleaseFrame으로 반납한다.
	using FrameCallback = void (*)(const Frame& frame, void* userData);

	// =====================================================================
	// 생성 / 소멸
	// =====================================================================
	// Impl 생성에 필요한 메모리 할당이 실패하면 예외가 전달된다.
	D3D11_NVIDIA_DECODER_API D3D11NvDecoder();
	// 워커를 최종 종료한다. GPU 해제 실패 시 의존 자원 보호를 위해 내부 객체를 보존한다.
	D3D11_NVIDIA_DECODER_API ~D3D11NvDecoder();

	D3D11NvDecoder(const D3D11NvDecoder&) = delete;
	D3D11NvDecoder& operator=(const D3D11NvDecoder&) = delete;
	D3D11NvDecoder(D3D11NvDecoder&&) = delete;
	D3D11NvDecoder& operator=(D3D11NvDecoder&&) = delete;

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
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool Initialize(
	    ID3D11Device* device,
	    const NvDecConfig& config,
	    ID3D11ImmediateContextGate* contextGate);

	// 기본 설정으로 초기화하는 짧은 형태.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool Initialize(
	    ID3D11Device* device,
	    ID3D11ImmediateContextGate* contextGate,
	    bool sharedOutputTextureMode = false);

	// 호스트 입력을 중단하고, 같은 스레드가 보유한 프레임은 먼저 반납한다.
	// 다른 소비자는 Stop/Destroy의 완료를 기다리기 전에 보유 프레임을 반납해야 한다.
	// 디코더 콜백 안에서는 호출하지 않는다.
	// 해제 실패 시 남은 자원은 유지되며 Destroy를 다시 호출할 수 있다.
	// 최초 오류 기록은 종료 후에도 보존되며 이번 종료의 성공 여부만을 나타내지는 않는다.
	// 현재 세션을 해제하며 비동기 워커는 다음 Initialize를 위해 대기한다.
	D3D11_NVIDIA_DECODER_API void Destroy();

	// =====================================================================
	// 디코드 스레드 제어
	// =====================================================================

	// 첫 호출에서 워커를 생성하고 이후 세션은 기존 워커로 처리한다.
	// 결과는 SetFrameCallback 으로 등록한 콜백에 도착한다.
	// 종료 시에는 호스트 입력을 중단하고 보유 프레임을 반납해야 한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool StartDecodeThread();
	// 현재 세션의 패킷 처리와 워커 콜백 종료를 기다린다. 재시작 전 Destroy와 Initialize가 필요하다.
	D3D11_NVIDIA_DECODER_API void StopDecodeThread();

	// 압축 패킷을 FIFO에 복사한다. 성공하면 원본 데이터는 즉시 재사용할 수 있다.
	// 실패 시 기존 패킷을 유지하며 등록 결과로 거부 사유를 구분한다.
	// QueueFull이면 호출자가 순서대로 재시도하거나 다음 IDR부터 재동기화한다.
	// 초기 용량을 초과한 버퍼는 상한 내에서 확장하고 이후 입력에 재사용한다.
	// 크기 0인 입력은 허용하지 않으며 EOS 전달 용도로 사용하지 않는다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API NvDecEnqueueResult TryEnqueuePacket(const NvDecPacket& packet);

	// TryEnqueuePacket의 결과가 Success일 때만 true를 반환한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool EnqueuePacket(const NvDecPacket& packet);

	// =====================================================================
	// 콜백 등록
	// =====================================================================
	// 초기화 후 StartDecodeThread 또는 첫 Parse 전에 등록한다. 세션 중 변경은 무시한다.
	// 콜백에서 예외 전파·Stop·Destroy·파서 재진입을 하지 않는다.
	// userData는 처리 종료까지 유지하며, 수명 제어와 콜백 등록은 호스트가 직렬화한다.
	D3D11_NVIDIA_DECODER_API void SetFrameCallback(FrameCallback callback, void* userData);

	// 처리 실패나 출력 부족·소비 지연을 내부 잠금 해제 후 호출 스레드에서 통지한다.
	// 전달 전까지 반복된 출력 부족 알림은 합칠 수 있으므로 콜백 횟수는 손실 프레임 수가 아니다.
	// 콜백에서는 상세 오류 조회 또는 다른 스레드로 알림 전달만 수행한다.
	// 예외 전파와 Parse/AcquireFrame/GetSharedOutputPool/Stop/Destroy 재진입은 하지 않는다.
	// 콜백 등록과 객체 수명 제어는 호스트가 직렬화한다.
	D3D11_NVIDIA_DECODER_API void SetErrorCallback(ErrorCallback callback, void* userData);

	// =====================================================================
	// 비트스트림 투입
	// =====================================================================

	// timestamp 는 NVDEC 를 그대로 통과해 Frame::timestamp 로 돌아온다.
	// 앱이 디코딩 결과를 원본 프레임과 짝짓는 유일한 수단이다.
	// 직접 Parse와 내장 워커 방식은 혼용하지 않는다.
	// 같은 스레드가 보유한 프레임은 다음 Parse 전에 반납한다.
	// 재설정이 반납을 기다릴 수 있으므로 장기 보유 시 다른 스레드에서 반납해야 한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool Parse(
	    const std::uint8_t* data,
	    std::uint32_t size,
	    std::uint64_t timestamp = 0,
	    bool endOfPicture = true,
	    bool endOfStream = false,
	    bool discontinuity = false);

	// =====================================================================
	// 프레임 수신
	// =====================================================================

	// 준비된 프레임을 하나 꺼낸다. 없으면 nullptr.
	// 반환된 프레임은 반드시 ReleaseFrame 으로 돌려줘야 한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API Frame* AcquireFrame();

	// AcquireFrame 으로 받은 프레임을 반납한다. 슬롯이 다시 쓰인다.
	D3D11_NVIDIA_DECODER_API void ReleaseFrame(Frame* frame);

	// 공유 접근권 반환에 실패한 경우에만 사용한다. 참조를 반납하되 풀 재생성 전까지 슬롯을 격리한다.
	// 호출자는 세션 종료를 요청해야 한다.
	D3D11_NVIDIA_DECODER_API void RetireFrame(const Frame& frame);
	// 이미 보유한 원본 프레임의 참조만 추가한다. 성공한 횟수만큼 반납한다.
	// 마지막 반납 이후의 포인터는 재사용하지 않는다. 풀 세대로 이 오용을 판별할 수는 없다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool RetainFrame(const Frame& frame);

	// 유효한 프레임 참조를 보유한 상태에서 공유 풀을 조회한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool GetSharedOutputPool(SharedOutputPool& pool) const;

	// true 면 이후 디코딩이 진행되지 않는다. 복구하려면 Destroy 후 재초기화.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool IsFaulted() const noexcept;
	// 마지막으로 초기화한 오류 기록 중 최초 실패를 조회한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API NvDecErrorCode GetLastError() const;
	[[nodiscard]] D3D11_NVIDIA_DECODER_API NvDecErrorInfo GetLastErrorInfo() const;

private:
	std::unique_ptr<D3D11NvDecoder_Impl> m_impl;
};
