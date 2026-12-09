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


// 공유 입력 풀의 keyed mutex 규약.
//
// 생산자와 반드시 같은 값이어야 한다.
// (D3D11DuplicateEngine 의 FRAME_POOL_MUTEX_KEY 와 짝이다)
//
// 키를 하나만 쓰는 이유는 생산자 쪽 주석에 있다 — 요약하면 풀이
// latest-only 로 소비되어 "소비자가 손도 대지 않은 프레임" 이 정상
// 경로이고, 핑퐁 키는 그 경우에 슬롯을 영구히 죽인다.
constexpr UINT64 NVENC_SHARED_INPUT_MUTEX_KEY = 0;
constexpr DWORD  NVENC_SHARED_INPUT_MUTEX_TIMEOUT_MS = 100;

class D3D11NvEncoder
{
public:
	using EncodedPacketCallback = void (*)(const NvEncPacket& packet, void* userData);
	using ErrorCallback = void (*)(NvEncErrorCode errorCode, void* userData);


	// =====================================================================
	// 생성 / 소멸
	// =====================================================================
	// 객체 메모리 할당 실패 시 std::bad_alloc 예외가 발생한다.
	D3D11_NVIDIA_ENCODER_API D3D11NvEncoder();
	D3D11_NVIDIA_ENCODER_API ~D3D11NvEncoder();

	D3D11NvEncoder(const D3D11NvEncoder&) = delete;
	D3D11NvEncoder& operator=(const D3D11NvEncoder&) = delete;

	// =====================================================================
	// 초기화 / 종료
	// =====================================================================

	// 호스트에서 초기화·종료를 직렬화한다. device와 gate는 종료까지 유효해야 한다.
	D3D11_NVIDIA_ENCODER_API bool Initialize(
		ID3D11Device* device,
		const NvEncConfig& config,
		ID3D11ImmediateContextGate* contextGate);

	D3D11_NVIDIA_ENCODER_API void Destroy();

	// =====================================================================
	// 공유 입력 풀 (생산자 디바이스 연결)
	// =====================================================================

	// Initialize 이후 Start 이전에 등록한다. 등록 실패 시 기존 풀은 유지한다.
	// 크기·포맷·샘플 구성이 일치하는 단일 mip·단일 keyed mutex 텍스처만 지원한다.
	// 열린 COM 참조와 캡처 사용권은 별개다. 반납 콜백까지 사용권을 유지하고,
	// 모든 입력을 회수한 뒤 캡처 풀을 교체하거나 종료한다.
	D3D11_NVIDIA_ENCODER_API bool RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count);

	// =====================================================================
	// 인코드 스레드 제어
	// =====================================================================

	// 공유 풀과 콜백 등록 후 입력 워커를 시작한다. 출력 회수는 완료 워커가 담당한다.
	D3D11_NVIDIA_ENCODER_API bool StartEncodeThread();
	// 정지 후 다시 시작하려면 Destroy 후 재초기화한다.
	D3D11_NVIDIA_ENCODER_API void StopEncodeThread();

	// 인코드 스레드가 꺼내 갈 프레임을 넣는다.
	//
	// 유입 큐는 latest-only 다. 아직 처리되지 않은 프레임이 있으면 그것을
	// 버리고 이 프레임으로 교체한다 — 인코더가 밀렸을 때 오래된 화면을
	// 내보내는 것보다 최신 화면을 내보내는 편이 낫기 때문이다.
	// 버려진 프레임은 SetFrameReleaseCallback 콜백으로 돌아간다.
	//
	// 성공 시 반납 콜백까지 원본 사용권을 유지한다. 실패 시 호출자가 계속 소유한다.
	// 성공 시 반납 책임을 인수한다. 반납은 이 함수 반환 전에도 발생할 수 있다.
	// 실패 시 콜백 없이 호출자가 계속 소유한다. Stop/Destroy 전 모든 제출 호출을 끝낸다.
	D3D11_NVIDIA_ENCODER_API bool EnqueueFrame(const NvEncInputFrame& frame);

	// =====================================================================
	// 콜백 등록
	// =====================================================================
	// packet.data는 콜백 동안만 유효하다. 콜백에서 종료·삭제하거나 예외를 던지지 않는다.
	D3D11_NVIDIA_ENCODER_API void SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData);

	// 파이프라인이 프레임을 유실하거나 정지했을 때 통지받는다.
	// 콜백은 입력 또는 완료 스레드에서 호출되므로 블로킹 작업을 하면 안 된다.
	D3D11_NVIDIA_ENCODER_API void SetErrorCallback(ErrorCallback callback, void* userData);

	// EnqueueFrame 으로 넘긴 프레임을 인코더가 다 썼거나 버렸을 때 부른다.
	// 앱이 그 시점에 원본 자원(캡처 슬롯 등)을 반납한다.
	// Initialize 후 Start 전에 등록한다. 시작 후 Destroy까지 변경할 수 없다.
	// 콜백은 입력·워커·종료 스레드에서 병렬 호출될 수 있으며 참조를 보관하면 안 된다.
	D3D11_NVIDIA_ENCODER_API void SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData);

	// =====================================================================
	// 프레임 투입
	// =====================================================================

	// 다음 제출 프레임을 IDR로 요청한다.
	D3D11_NVIDIA_ENCODER_API void RequestKeyFrame();
	D3D11_NVIDIA_ENCODER_API bool WaitForPendingFrames(std::uint32_t timeoutMilliseconds = 20'000U) const;

	// =====================================================================
	// 상태 / 설정 조회
	// =====================================================================

	// 초기화 설정을 조회한다. Initialize / Destroy와 동시에 호출하지 않는다.
	D3D11_NVIDIA_ENCODER_API void GetConfig(NvEncConfig& config) const;

	D3D11_NVIDIA_ENCODER_API std::uint32_t GetPendingFrameCount() const;

	// 파이프라인이 정지했는지 확인한다. true면 새 입력 처리를 중단하며
	// 복구하려면 Destroy 후 다시 Initialize 해야 한다.
	D3D11_NVIDIA_ENCODER_API bool IsFaulted() const;

private:
	std::unique_ptr<D3D11NvEncoder_Impl> m_impl;
};
