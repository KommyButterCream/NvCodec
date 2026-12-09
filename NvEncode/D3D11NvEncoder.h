#pragma once

#include <cstdint> // for std::uint32_t

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <memory> // for std::unique_ptr

#include "NvEncConfig.h"
#include "NvEncPacket.h"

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
constexpr DWORD  NVENC_SHARED_INPUT_MUTEX_TIMEOUT_MS = 100;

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

	// 초기화 / 종료

	// 호스트에서 초기화·등록·시작·종료 호출을 직렬화한다.
	// device는 COM 참조로 보유하며, 빌린 contextGate는 Destroy 완료까지 유효해야 한다.
	D3D11_NVIDIA_ENCODER_API bool Initialize(
		ID3D11Device* device,
		const NvEncConfig& config,
		ID3D11ImmediateContextGate* contextGate);

	// 모든 외부 API 호출을 끝낸 뒤 호출한다. 워커와 콜백이 끝난 후 자원을 해제한다.
	D3D11_NVIDIA_ENCODER_API void Destroy();

	// 공유 입력 풀 (생산자 디바이스 연결)

	// Initialize 이후 Start 이전에 등록한다. 등록 실패 시 기존 풀은 유지한다.
	// 크기·포맷·샘플 구성이 일치하는 단일 mip·단일 keyed mutex 텍스처만 지원한다.
	// 열린 COM 참조와 캡처 사용권은 별개다. 반납 콜백까지 사용권을 유지하고,
	// 모든 입력을 회수한 뒤 캡처 풀을 교체하거나 종료한다.
	D3D11_NVIDIA_ENCODER_API bool RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count);

	// 인코드 스레드 제어

	// 공유 풀과 콜백 등록 후 입력 워커를 시작한다. 출력 회수는 완료 워커가 담당한다.
	D3D11_NVIDIA_ENCODER_API bool StartEncodeThread();
	// 모든 EnqueueFrame 호출을 끝낸 뒤 호출한다. 대기 입력은 반납하고 제출된 출력은 회수한다.
	// 오류 시 출력 회수를 중단한다. 정상·오류 종료 모두 다시 시작하려면 재초기화한다.
	D3D11_NVIDIA_ENCODER_API void StopEncodeThread();

	// 대기 입력은 최신 한 개만 유지하며 교체된 입력은 반납 콜백으로 돌려준다.
	// 성공하면 반납 책임을 인수한다. 콜백은 이 함수가 반환하기 전에도 발생할 수 있다.
	// 실패하면 반납 콜백 없이 호출자가 원본 사용권을 계속 소유한다.
	D3D11_NVIDIA_ENCODER_API bool EnqueueFrame(const NvEncInputFrame& frame);

	// 콜백 등록
	// Initialize 후 Start 전에 등록한다. 시작 후 Destroy까지 변경 요청은 무시된다.
	// 모든 콜백은 예외·블로킹·수명 주기 API 호출을 금지한다. userData는 종료까지 유지한다.
	// 완료 워커에서 호출한다. packet과 packet.data는 콜백 동안만 유효하다.
	D3D11_NVIDIA_ENCODER_API void SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData);

	// 첫 오류를 한 번 통지한다. 입력·완료 워커 또는 시작·종료 호출 스레드에서 실행된다.
	D3D11_NVIDIA_ENCODER_API void SetErrorCallback(ErrorCallback callback, void* userData);

	// EnqueueFrame 으로 넘긴 프레임을 인코더가 다 썼거나 버렸을 때 부른다.
	// 앱이 그 시점에 원본 자원(캡처 슬롯 등)을 반납한다.
	// 제출·워커·종료 스레드에서 병렬 호출될 수 있다. frame 참조를 보관하지 않는다.
	D3D11_NVIDIA_ENCODER_API void SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData);

	// 프레임 투입

	// 다음 제출 프레임을 IDR로 요청한다.
	D3D11_NVIDIA_ENCODER_API void RequestKeyFrame() noexcept;
	// NVENC에 제출된 프레임만 기다린다. 입력 큐와 실행 중인 출력 콜백은 포함하지 않는다.
	// 시간 초과 또는 오류 상태이면 false를 반환한다. 완전한 종료는 StopEncodeThread를 사용한다.
	D3D11_NVIDIA_ENCODER_API bool WaitForPendingFrames(std::uint32_t timeoutMilliseconds = 20'000U) const;

	// 상태 / 설정 조회

	// 초기화 설정을 조회한다. Initialize / Destroy와 동시에 호출하지 않는다.
	D3D11_NVIDIA_ENCODER_API void GetConfig(NvEncConfig& config) const noexcept;

	D3D11_NVIDIA_ENCODER_API std::uint32_t GetPendingFrameCount() const;

	// 파이프라인이 정지했는지 확인한다. true면 새 입력 처리를 중단하며
	// 복구하려면 Destroy 후 다시 Initialize 해야 한다.
	D3D11_NVIDIA_ENCODER_API bool IsFaulted() const noexcept;
	// 최초 오류를 보존한다. 정상 상태는 None이며 다음 초기화에서 초기화한다.
	D3D11_NVIDIA_ENCODER_API NvEncErrorCode GetLastError() const noexcept;

private:
	std::unique_ptr<D3D11NvEncoder_Impl> m_impl;
};
