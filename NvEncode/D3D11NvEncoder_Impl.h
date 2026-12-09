#pragma once

#include <cstdint> // for std::int32_t, std::uint32_t, std::uint64_t, std::uint8_t

#include <d3d11.h>
#include <wrl/client.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <dxgiformat.h>

#include "../Nvidia Video Codec SDK/Interface/nvEncodeAPI.h"
#include "NvEncConfig.h"
#include "NvEncPacket.h"

#include <memory> // for std::unique_ptr

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct IDXGIKeyedMutex;
class ID3D11ImmediateContextGate;
class D3D11VideoProcessorNV12;
class EncodeCompletionThread;
class EncodeFrameQueue;
class EncodeThread;

enum class NvEncSlotStatus : std::uint8_t
{
	Error = 0,
	NotReady,
	Ready,
};

// ProcessEncodeCompletion 의 결과.
// Completed : 비트스트림까지 회수하고 슬롯을 반납했다.
// NotReady  : 아직 완료되지 않음. 슬롯을 그대로 유지한다.
// FrameLost : 프레임 1장을 버렸지만 슬롯은 회수했다. 파이프라인은 계속 돈다.
// Fatal     : 슬롯을 안전하게 회수할 수 없다. 이미 faulted 상태로 진입해 있다.
enum class NvEncCompletionResult : std::uint8_t
{
	Completed = 0,
	NotReady,
	FrameLost,
	Fatal,
};

struct NvEncPacketBuffer
{
	std::unique_ptr<std::uint8_t[]> streamData;
	std::uint32_t streamDataSize = 0;
	std::uint32_t streamDataCapacity = 0;
	NV_ENC_PIC_TYPE pictureType = NV_ENC_PIC_TYPE::NV_ENC_PIC_TYPE_UNKNOWN;
	std::uint64_t timestamp = 0;
	bool isKeyFrame = false;
};

struct NvEncPendingFrame
{
	std::uint64_t frameId = 0;
	alignas(4) volatile LONG submitted = FALSE;
};

class D3D11NvEncoder_Impl
{
friend class EncodeCompletionThread;

public:
	using EncodedPacketCallback = void (*)(const NvEncPacket& packet, void* userData);
	using ErrorCallback = void (*)(NvEncErrorCode errorCode, void* userData);

	// =====================================================================
	// 생성 / 소멸
	// =====================================================================
	D3D11NvEncoder_Impl();
	~D3D11NvEncoder_Impl();

	D3D11NvEncoder_Impl(const D3D11NvEncoder_Impl&) = delete;
	D3D11NvEncoder_Impl& operator=(const D3D11NvEncoder_Impl&) = delete;

	// =====================================================================
	// 초기화 / 종료
	// =====================================================================
	bool Initialize(
		ID3D11Device* device,
		const NvEncConfig& config,
		ID3D11ImmediateContextGate* contextGate);
	void Destroy();

	// =====================================================================
	// 공유 입력 풀 (생산자 디바이스 연결)
	// =====================================================================
	bool RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count);
	void UnregisterSharedInputPool();

	// =====================================================================
	// 인코드 스레드 제어
	// =====================================================================

	// 큐에서 프레임을 꺼내 이 엔코더에 밀어 넣는 워커를 시작한다.
	// 결과는 SetEncodedPacketCallback 으로 이미 등록된 콜백으로 간다.
	// Destroy 가 자동으로 멈추므로 호출자가 순서를 지킬 필요가 없다.
	bool StartEncodeThread();
	void StopEncodeThread();

	// 유입. 인코드 스레드가 꺼내 간다.
	bool EnqueueFrame(const NvEncInputFrame& frame);

	// =====================================================================
	// 콜백 등록
	// =====================================================================
	void SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData);
	void SetErrorCallback(ErrorCallback callback, void* userData);
	void SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData);

	// =====================================================================
	// 프레임 투입
	// =====================================================================
	HRESULT StageFrameFromSharedSlot(std::uint32_t slot);
	void HandleSharedInputFailure(HRESULT hr);
	void RequestKeyFrame();
	bool SubmitFrame(std::uint64_t frameId);
	bool WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const;

	// =====================================================================
	// 상태 / 설정 조회
	// =====================================================================
	void GetConfig(NvEncConfig& config) const;
	bool CanSubmitFrame() const;
	std::uint32_t GetPendingFrameCount() const;
	bool IsFaulted() const;

private:
	// --- 초기화 / 리소스 생성 ---
	bool LoadNvEncApi();
	bool OpenEncodeSession();

	// 게이트를 획득한 상태에서 호출된다. 내부에서 게이트를 다시 잡아서는 안 된다.
	bool CreateEncoderResources();

	// 초기화 설정을 NVENC 구조체에 적용한다.
	void ApplyInitOnlyConfig(const NvEncConfig& config);
	void ApplyRateControlConfig(const NvEncConfig& config);

	bool InitializeEncoder();
	void DestroyEncoder();

	// 파이프라인 자체의 이벤트 두 개 — all-slots-free 와 frame-submitted.
	// NVENC 가 신호하는 완료 이벤트(CreateCompletionEvents)와는 별개다.
	// 완료 스레드와 수명을 분리해야 한다. 완료 스레드와 함께 만들고 지우면
	// SubmitFrame(엔코드 스레드)과 WaitForPendingFrames(임의 스레드)가
	// 이미 닫힌 핸들을 읽는 창이 생긴다.
	bool CreatePipelineEvents();
	void DestroyPipelineEvents();

	bool CreateCompletionEvents();
	void DestroyCompletionEvents();

	bool CreateMappedInputBuffers();
	void DestroyMappedInputBuffers();

	bool CreateBitstreamBuffers();
	void DestroyBitstreamBuffers();

	bool CreateRegisteredResources();
	void DestroyRegisteredResources();

	bool CreateInputTextures();
	void DestroyInputTextures();

	bool CreateBGRAToNV12Converter();
	void DestroyBGRAToNV12Converter();

	bool CreatePacketBuffers();
	void DestroyPacketBuffers();

	bool CreatePendingFrames();
	void DestroyPendingFrames();

	bool CreateEncodeCompletionThread();
	void DestroyEncodeCompletionThread();

	bool CreateInputQueue();
	void DestroyInputQueue();
	static void QueueFrameReleaseCallback(const NvEncInputFrame& frame, void* userData);

	// --- 인코드 파이프라인 ---
	bool MapInputResource(std::uint32_t slot);
	bool UnmapInputResource(std::uint32_t slot);

	bool EncodePicture(std::uint32_t slot);
	NvEncSlotStatus WaitForEncodeCompletion(std::uint32_t slot, bool block);
	bool ReadEncodedBitstream(std::uint32_t slot, NvEncPacket& packet);
	bool Flush();

	// 가장 오래된 제출 프레임 하나를 끝낸다 — 완료 대기, 비트스트림 회수,
	// 입력 리소스 unmap, 슬롯 반납까지. 완료 스레드가 호출한다.
	NvEncCompletionResult ProcessEncodeCompletion(bool block);
	void ClearPendingFrame(std::uint32_t slot);
	void AbortPendingFrames();
	void SignalAllSlotsFree();

	// --- 입력 리소스 등록 ---
	bool RegisterResource(void* buffer, NV_ENC_INPUT_RESOURCE_TYPE resourceType,
		std::uint32_t width, std::uint32_t height, std::uint32_t pitch, NV_ENC_BUFFER_FORMAT bufferFormat, NV_ENC_BUFFER_USAGE bufferUsage,
		NV_ENC_REGISTERED_PTR& registeredResource);

	bool RegisterInputResources(void** inputFrames, std::uint32_t inputFrameCount, NV_ENC_INPUT_RESOURCE_TYPE resourceType,
		std::uint32_t width, std::uint32_t height, std::uint32_t pitch, NV_ENC_BUFFER_FORMAT bufferFormat);

	bool SetConverterOutputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount);
	bool SetConverterInputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount);

	// --- 오류 / 콜백 통지 ---
	void EnterFaultedState(NvEncErrorCode errorCode);
	void InvokeEncodedPacketCallback(const NvEncPacket& packet);
	void InvokeErrorCallback(NvEncErrorCode errorCode);

	// --- 조회 ---
	std::uint32_t GetInputSlotIndex() const;
	std::uint32_t GetOutputSlotIndex() const;
	HANDLE GetCompletionEvent(std::uint32_t slot);

	std::int32_t GetCapabilityValue(GUID guidCodec, NV_ENC_CAPS capsToQuery);
	std::uint32_t GetEncodeWidth() const;
	std::uint32_t GetEncodeHeight() const;
	std::uint32_t GetMaxEncodeWidth() const;
	std::uint32_t GetMaxEncodeHeight() const;
	NV_ENC_BUFFER_FORMAT GetPixelFormat() const;
	DXGI_FORMAT GetD3D11Format(NV_ENC_BUFFER_FORMAT bufferFormat) const;

private:
	// =====================================================================
	// 초기화 시점에 정해지고 이후 바뀌지 않는 것들
	// =====================================================================
	Microsoft::WRL::ComPtr<ID3D11Device> m_D3D11Device;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_D3D11Context;
	ID3D11ImmediateContextGate* m_contextGate = nullptr;

	void* m_encoderHandle = nullptr;
	NV_ENCODE_API_FUNCTION_LIST m_nvenc = {};

	// NVENC 에 그대로 넘기는 구조체. 앱이 준 원본은 m_userConfig 쪽이다.
	NV_ENC_INITIALIZE_PARAMS m_initParameters = {};
	NV_ENC_CONFIG m_nvencConfig = {};

	std::uint32_t m_width = 0;
	std::uint32_t m_height = 0;
	std::uint32_t m_encodeSlotCount = 1;

	// =====================================================================
	// 슬롯 리소스
	// =====================================================================
	std::unique_ptr<D3D11VideoProcessorNV12> m_converter;

	std::unique_ptr<NvEncPacketBuffer[]> m_packetBuffers;
	std::unique_ptr<NvEncPendingFrame[]> m_pendingFrames;

	std::unique_ptr<NV_ENC_REGISTERED_PTR[]> m_registeredResources;
	std::unique_ptr<NV_ENC_INPUT_PTR[]> m_mappedInputBuffers;
	std::unique_ptr<NV_ENC_OUTPUT_PTR[]> m_bitstreamBuffers;

	std::unique_ptr<Microsoft::WRL::ComPtr<ID3D11Texture2D>[]> m_bgraTextures;
	std::unique_ptr<Microsoft::WRL::ComPtr<ID3D11Texture2D>[]> m_nv12Textures;

	// 생산자 디바이스가 만든 공유 텍스처를 이 디바이스에서 연 결과.
	// RegisterSharedInputPool 에서 한 번 채우고 Destroy 까지 그대로 둔다.
	std::unique_ptr<Microsoft::WRL::ComPtr<ID3D11Texture2D>[]> m_sharedInputTextures;
	std::unique_ptr<Microsoft::WRL::ComPtr<IDXGIKeyedMutex>[]> m_sharedInputMutexes;
	std::uint32_t m_sharedInputCount = 0;

	// =====================================================================
	// 이벤트 / 스레드
	// =====================================================================
	std::unique_ptr<HANDLE[]> m_slotCompletionEvents;
	HANDLE m_eosCompletionEvent = nullptr;

	// Initialize 에서 만들고 Destroy 끝에서 닫는다. 엔코더 수명 전체에 걸쳐 유효.
	HANDLE m_allSlotsFreeEvent = nullptr;
	HANDLE m_frameSubmittedEvent = nullptr;

	std::unique_ptr<EncodeCompletionThread> m_encodeCompletionThread;

	// 큐 펌프. 앱이 StartEncodeThread 를 부를 때만 생성된다.
	std::unique_ptr<EncodeThread> m_encodeThread;

	// 유입 큐. 소비자가 이 인코더 하나뿐이라 인코더가 소유한다.
	std::unique_ptr<EncodeFrameQueue> m_inputQueue;

	// =====================================================================
	// 투입 측 — 엔코드 스레드가 쓴다
	// =====================================================================
	alignas(64) std::uint64_t m_timestamp = 0;
	std::uint32_t m_inputSequence = 0;

	// =====================================================================
	// 완료 측 — 완료 스레드가 쓴다
	// =====================================================================
	alignas(64) std::uint32_t m_outputSequence = 0;

	// =====================================================================
	// 양쪽이 함께 갱신하는 동기 카운터
	// =====================================================================
	alignas(64) volatile LONG m_pendingFrameCount = 0;

	// =====================================================================
	// 읽기 위주 플래그
	// =====================================================================
	alignas(64) volatile LONG m_forceKeyFrame = FALSE;
	volatile LONG m_acceptingFrames = FALSE;
	volatile LONG m_faulted = FALSE;

	// 호스트 수명 주기 호출은 직렬화하며, 입력 제출은 Stop 전에 모두 종료한다.
	bool m_inputSessionStarted = false;
	NvEncFrameReleaseCallback m_frameReleaseCallback = nullptr;
	void* m_frameReleaseUserData = nullptr;

	// =====================================================================
	// 콜백 / 설정
	// =====================================================================
	alignas(64) EncodedPacketCallback m_encodedPacketCallback = nullptr;
	void* m_encodedPacketCallbackUserData = nullptr;
	ErrorCallback m_errorCallback = nullptr;
	void* m_errorCallbackUserData = nullptr;
	SRWLOCK m_callbackLock = SRWLOCK_INIT;

	// 초기화 설정이다. 실행 중에는 변경하지 않는다.
	NvEncConfig m_userConfig = {};
};

