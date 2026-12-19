#pragma once

#include <cstdint> // for std::uint32_t

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "NvEncTypes.h"

#include <Windows.h>

#include <memory> // for std::unique_ptr

#ifdef BUILD_D3D11_NVIDIA_CODEC_DLL
#define D3D11_NVIDIA_ENCODER_API __declspec(dllexport)
#else
#define D3D11_NVIDIA_ENCODER_API __declspec(dllimport)
#endif

struct ID3D11Device;
class ID3D11ImmediateContextGate;
class D3D11NvEncoder_Impl;

// 생산자와 같은 단일 keyed mutex 키를 사용한다. 처리하지 않고 반납하는 입력도 허용한다.
constexpr UINT64 NVENC_SHARED_INPUT_MUTEX_KEY = 0;
constexpr DWORD NVENC_SHARED_INPUT_MUTEX_TIMEOUT_MS = 100;

// 공유 텍스처를 입력받아 H.264 패킷을 비동기로 생성한다.
// 캡처 사용권의 실제 반납과 네트워크 전송은 호스트가 담당한다.
//
// 사용 순서:
// Initialize → 공유 입력 풀·콜백 등록 → StartEncodeThread
// → 입력 제출 중단 → StopEncodeThread → Destroy
//
// 초기화·등록·시작·종료는 호스트에서 직렬화한다.
// StopEncodeThread 전에 모든 입력 제출 호출을 끝내고,
// Destroy 전에 다른 모든 API 호출을 끝낸다.
//
// 입력은 제출 워커가 처리하고 출력은 완료 워커가 회수한다.
// 콜백에서는 블로킹 작업, 예외 전파, 인코더 정지·파괴를 하지 않는다.
// 콜백에서 오류를 받으면 호스트에 종료를 요청하고 즉시 반환한다.
//
// 정상 정지와 오류 정지 모두 다시 시작하려면 재초기화한다.
class D3D11NvEncoder
{
public:
	using EncodedPacketCallback = void (*)(const NvEncPacket& packet, void* userData);
	using ErrorCallback = void (*)(NvEncErrorCode errorCode, void* userData);

	// 생성 / 소멸
	// 객체 메모리 할당 실패 시 std::bad_alloc 예외가 발생한다.
	D3D11_NVIDIA_ENCODER_API D3D11NvEncoder();
	D3D11_NVIDIA_ENCODER_API ~D3D11NvEncoder();

	D3D11NvEncoder(const D3D11NvEncoder&) = delete;
	D3D11NvEncoder& operator=(const D3D11NvEncoder&) = delete;
	D3D11NvEncoder(D3D11NvEncoder&&) = delete;
	D3D11NvEncoder& operator=(D3D11NvEncoder&&) = delete;

	// 호스트가 제공한 인코딩용 device를 COM 참조로 보유한다.
	// contextGate는 빌려 사용하므로 Destroy 완료까지 유지한다.
	// 같은 immediate context에 접근하는 모든 주체는 같은 게이트를 사용한다.
	//
	// 초기화 성공 후 공유 입력 풀과 콜백을 등록한다.
	// 캡처 디바이스의 생성·종료와 네트워크 연결은 이 객체가 담당하지 않는다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API bool Initialize(
	    ID3D11Device* device,
	    const NvEncConfig& config,
	    ID3D11ImmediateContextGate* contextGate);

	// 모든 외부 API 호출을 끝낸 뒤 호출한다. 내부에서 StopEncodeThread를 수행한다.
	// 워커와 콜백이 끝난 후 자원과 콜백 등록을 해제한다. 반복 호출할 수 있다.
	// 반납 콜백의 userData와 캡처 사용권 보관소는 이 호출이 끝날 때까지 유지한다.
	D3D11_NVIDIA_ENCODER_API void Destroy();

	// Initialize 이후 Start 이전에 등록한다. 등록 실패 시 기존 풀은 유지한다.
	// 크기·포맷·샘플 구성이 일치하는 단일 mip·단일 keyed mutex 텍스처만 지원한다.
	// 열린 COM 참조와 캡처 사용권은 별개다. 반납 콜백까지 사용권을 유지하고,
	// 모든 입력을 회수한 뒤 캡처 풀을 교체하거나 종료한다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API bool RegisterSharedInputPool(
	    const HANDLE* sharedHandles,
	    std::uint32_t count);

	// 공유 풀과 콜백 등록 후 제출·완료 워커를 시작한다. true는 워커 시작 성공이다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API bool StartEncodeThread();
	// 새 입력 제출을 차단하고 진행 중인 입력 제출 호출을 모두 끝낸 뒤 호출한다.
	// 대기 입력을 반납하고 제출 워커를 합류한 뒤, 정상 상태이면 제출된 출력을 회수한다.
	// 오류 시 남은 출력은 보장하지 않지만 접수한 입력의 반납은 완료한다.
	// 반환 시 두 워커와 콜백은 종료된다. 자원 해제는 Destroy에서 수행한다.
	// 드라이버 호출과 사용자 콜백을 강제 중단하지 않으므로 전체 종료 시간은 보장하지 않는다.
	// 반복 호출할 수 있으며, 재시작하려면 Destroy 후 Initialize가 필요하다.
	D3D11_NVIDIA_ENCODER_API void StopEncodeThread();

	// 입력 정보를 복사하여 접수한다. 원본 텍스처는 이 호출에서 복사하지 않는다.
	// 대기 입력은 최신 한 개만 유지하며 교체된 입력은 반납 콜백으로 돌려준다.
	//
	// Success: 해당 입력의 반납 통지 책임을 인수하며 반납 콜백을 정확히 한 번 호출한다.
	// 그 외: 해당 입력의 반납 콜백을 호출하지 않으며 호스트가 사용권을 반납한다.
	// 접수 성공은 인코딩이나 출력 콜백 발생을 보장하지 않는다.
	//
	// 반납 콜백은 이 함수가 반환하기 전에도 발생할 수 있다.
	// 호스트는 호출 전에 토큰과 사용권의 연결을 등록해야 한다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API NvEncEnqueueResult TryEnqueueFrame(const NvEncInputFrame& frame);

	// TryEnqueueFrame의 결과가 Success일 때만 true를 반환한다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API bool EnqueueFrame(const NvEncInputFrame& frame);

	// 아래 세 콜백은 Initialize 후 Start 전에 등록한다. 시작 후 Destroy까지 변경 요청은 무시된다.
	// 모든 콜백은 예외·블로킹·수명 주기 API 호출을 금지한다. userData는 종료까지 유지한다.
	// 출력·오류 콜백은 생략할 수 있고, 입력 반납 콜백은 필수다.
	//
	// 완료 워커에서 순차 호출한다. packet과 data는 콜백 동안만 유효하다.
	// 비동기 전송에 사용할 바이트는 콜백 안에서 호스트 소유 저장소로 복사한다.
	// 네트워크 송신 완료를 기다리지 않고 반환한다.
	D3D11_NVIDIA_ENCODER_API void SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData);

	// Faulted로 전환시킨 오류를 한 번 통지한다.
	// 입력·완료 워커 또는 시작·종료 호출 스레드에서 실행된다.
	// 콜백에서 직접 정지하지 않고 호스트에 종료 처리를 요청한다.
	D3D11_NVIDIA_ENCODER_API void SetErrorCallback(ErrorCallback callback, void* userData);

	// Start 전에 반드시 등록한다.
	// 접수한 입력을 사용 완료하거나 폐기할 때 호출한다.
	// 호스트는 inputToken에 대응하는 캡처 사용권을 반납한다.
	//
	// 제출·워커·종료 스레드에서 병렬 호출될 수 있으므로 호스트의 사용권 보관소를 동기화한다.
	// frame 참조를 보관하지 않으며, 이 통지를 인코딩 완료로 해석하지 않는다.
	D3D11_NVIDIA_ENCODER_API void SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData);

	// 다음 제출 프레임을 IDR로 요청한다.
	D3D11_NVIDIA_ENCODER_API void RequestKeyFrame() noexcept;

	// NVENC에 제출된 pending 프레임이 없어질 때까지 기다린다. 입력 큐와 출력 콜백은 제외한다.
	// true는 확인 시점의 pending이 0이라는 뜻이며, 새 입력 접수를 차단하지 않는다.
	// 시간 초과 또는 Faulted이면 false다. 이 함수 자체는 시간 초과로 Faulted를 만들지 않는다.
	// 전체 입력 반납과 콜백 종료를 기다리려면 StopEncodeThread를 사용한다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API bool WaitForPendingFrames(std::uint32_t timeoutMilliseconds = 20'000U) const;

	// 초기화 설정을 조회한다. Initialize / Destroy와 동시에 호출하지 않는다.
	D3D11_NVIDIA_ENCODER_API void GetConfig(NvEncConfig& config) const noexcept;

	// NVENC에 제출 후 아직 회수가 끝나지 않은 개수다. 입력 큐와 출력 콜백은 제외한다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API std::uint32_t GetPendingFrameCount() const;

	// 치명적 오류로 중단되었는지 조회한다. 정상 정지 여부를 뜻하지 않는다.
	// true이면 새 입력을 거부한다. 워커 합류와 자원 해제는 호스트가 수행한다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API bool IsFaulted() const noexcept;

	// 현재 작업에서 보존한 최초 오류 분류다. 오류 기록만으로 Faulted가 되지는 않는다.
	// 새 초기화·공유 풀 등록·시작 시도에서 초기화하며, 실행 중 거절된 호출은 보존한다.
	// Stop/Destroy는 오류를 지우지 않는다. 상세 원인은 GetLastErrorInfo로 조회한다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API NvEncErrorCode GetLastError() const noexcept;

	// 오류 분류·원래 코드·실패한 연산을 하나의 스냅샷으로 반환한다.
	// 잠금을 사용하므로 noexcept로 선언하지 않는다.
	[[nodiscard]] D3D11_NVIDIA_ENCODER_API NvEncErrorInfo GetLastErrorInfo() const;

private:
	std::unique_ptr<D3D11NvEncoder_Impl> m_impl;
};
