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
#include <atomic> // for std::atomic
#include <mutex> // for std::mutex
#include <condition_variable> // for std::condition_variable

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct IDXGIKeyedMutex;
class ID3D11ImmediateContextGate;
class D3D11VideoProcessorNV12;
class EncodeCompletionThread;
class EncodeFrameQueue;
class EncodeThread;

// 완료 워커가 재사용하는 CPU 비트스트림 저장소다.
struct NvEncPacketBuffer
{
    std::unique_ptr<std::uint8_t[]> streamData;
    std::uint32_t streamDataCapacity = 0;
};

struct NvEncPendingFrame
{
	std::uint64_t frameId = 0;
	bool submitted = false;
};

// 한 번의 인코딩 제출에 사용하는 자원
// NVENC 핸들과 이벤트는 세션이 살아 있을 때 Impl 에서 명시적 해제
struct NvEncSlot
{
	Microsoft::WRL::ComPtr<ID3D11Texture2D> bgraTexture;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> nv12Texture;

	NV_ENC_REGISTERED_PTR registeredResource = nullptr;
	NV_ENC_INPUT_PTR mappedInput = nullptr;
	NV_ENC_OUTPUT_PTR bitstream = nullptr;

	HANDLE completionEvent = nullptr;
	NvEncPendingFrame pending = {};
};

// 공유 텍스처를 인코딩 디바이스에서 연 결과
struct NvEncSharedInput
{
	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
	Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;
};

class D3D11NvEncoder_Impl
{
friend class EncodeCompletionThread;
friend class EncodeThread;

public:
	using EncodedPacketCallback = void (*)(const NvEncPacket& packet, void* userData);
	using ErrorCallback = void (*)(NvEncErrorCode errorCode, void* userData);

	// 생성 / 소멸
	D3D11NvEncoder_Impl();
	~D3D11NvEncoder_Impl();

	D3D11NvEncoder_Impl(const D3D11NvEncoder_Impl&) = delete;
	D3D11NvEncoder_Impl& operator=(const D3D11NvEncoder_Impl&) = delete;
	D3D11NvEncoder_Impl(D3D11NvEncoder_Impl&&) = delete;
	D3D11NvEncoder_Impl& operator=(D3D11NvEncoder_Impl&&) = delete;

	// 초기화 / 종료
	bool Initialize(
		ID3D11Device* device,
		const NvEncConfig& config,
		ID3D11ImmediateContextGate* contextGate);
	void Destroy();

	// 공유 입력 풀 (생산자 디바이스 연결)
	bool RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count);

	// 인코드 스레드 제어

	bool StartEncodeThread();
	void StopEncodeThread();

	// 유입. 인코드 스레드가 꺼내 간다.
	bool EnqueueFrame(const NvEncInputFrame& frame);

	// 콜백 등록
	void SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData);
	void SetErrorCallback(ErrorCallback callback, void* userData);
	void SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData);

	// 프레임 투입
	void RequestKeyFrame() noexcept;
	bool WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const;

	// 상태 / 설정 조회
	void GetConfig(NvEncConfig& config) const noexcept;
	std::uint32_t GetPendingFrameCount() const;
	bool IsFaulted() const noexcept;
	NvEncErrorCode GetLastError() const noexcept;
	NvEncErrorInfo GetLastErrorInfo() const;

private:
	void UnregisterSharedInputPool();
	HRESULT StageFrameFromSharedSlot(std::uint32_t sourceSlot, std::uint32_t encodeSlot);
	void HandleSharedInputFailure(HRESULT hr);
	bool SubmitFrame(std::uint32_t encodeSlot, std::uint64_t frameId);
	bool IsInitialized() const noexcept;
	bool CanSubmitFrame() const;

	bool WaitForInputSlot();

	// --- 초기화 / 리소스 생성 ---
	bool LoadNvEncApi();
	bool OpenEncodeSession();

	// 게이트를 획득한 상태에서 호출된다. 내부에서 게이트를 다시 잡아서는 안 된다.
	bool CreateEncoderResources();
	// 워커 합류 후 호출자가 게이트를 보유하고 호출한다.
	void DestroyEncoderResources();

	// 초기화 설정을 NVENC 구조체에 적용한다.
	void ApplyInitOnlyConfig(const NvEncConfig& config);
	void ApplyRateControlConfig(const NvEncConfig& config);

	bool InitializeEncoder();
	void DestroyEncoder();

	bool CreateEncodeSlots();
	void DestroyEncodeSlots();

	bool CreateCompletionEvents();
	void DestroyCompletionEvents();

	void DestroyMappedInputBuffers();

	bool CreateBitstreamBuffers();
	void DestroyBitstreamBuffers();

	void DestroyRegisteredResources();

	bool CreateInputTextures();
	void DestroyInputTextures();

	bool CreateBGRAToNV12Converter();
	void DestroyBGRAToNV12Converter();

	bool CreateEncodeCompletionThread();
	void DestroyEncodeCompletionThread();

	bool CreateInputQueue();
	void DestroyInputQueue();
	static void QueueFrameReleaseCallback(const NvEncInputFrame& frame, void* userData);

	// --- 인코드 파이프라인 ---
	bool MapInputResource(std::uint32_t slot);
	bool UnmapInputResource(std::uint32_t slot);

	bool EncodePicture(std::uint32_t slot);
	HRESULT WaitForEncodeCompletion(std::uint32_t slot, HANDLE stopEvent);
	HRESULT WaitForDeviceEvent(HANDLE event, HANDLE stopEvent, std::uint32_t timeoutMilliseconds) const;
	bool ReadEncodedBitstream(std::uint32_t slot, NvEncPacket& packet);
	bool Flush();

	// 가장 오래된 제출 프레임 하나를 끝낸다 — 완료 대기, 비트스트림 회수,
	// 입력 리소스 unmap, 슬롯 반납까지. 완료 스레드가 호출한다.
	bool ProcessEncodeCompletion(HANDLE stopEvent);
	bool WaitForOutput();
	void RequestCompletionStop();
	void ClearPendingFrame(std::uint32_t slot);

	// --- 입력 리소스 등록 ---
	bool RegisterResource(void* buffer, NV_ENC_INPUT_RESOURCE_TYPE resourceType,
		std::uint32_t width, std::uint32_t height, std::uint32_t pitch, NV_ENC_BUFFER_FORMAT bufferFormat, NV_ENC_BUFFER_USAGE bufferUsage,
		NV_ENC_REGISTERED_PTR& registeredResource);

	bool RegisterInputResources(void** inputFrames, std::uint32_t inputFrameCount, NV_ENC_INPUT_RESOURCE_TYPE resourceType,
		std::uint32_t width, std::uint32_t height, std::uint32_t pitch, NV_ENC_BUFFER_FORMAT bufferFormat);

	bool SetConverterOutputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount);
	bool SetConverterInputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount);

	// --- 오류 / 콜백 통지 ---
	void EnterFaultedState(NvEncErrorCode errorCode, HRESULT detail = E_FAIL);
	void InvokeEncodedPacketCallback(const NvEncPacket& packet);
	void InvokeErrorCallback(NvEncErrorCode errorCode);

	// --- 조회 ---
	std::uint32_t GetInputSlotIndex() const noexcept;
	std::uint32_t GetOutputSlotIndex() const noexcept;
	HANDLE GetCompletionEvent(std::uint32_t slot) const noexcept;

	std::int32_t GetCapabilityValue(GUID guidCodec, NV_ENC_CAPS capsToQuery);
	std::uint32_t GetEncodeWidth() const noexcept;
	std::uint32_t GetEncodeHeight() const noexcept;
	std::uint32_t GetMaxEncodeWidth() const noexcept;
	std::uint32_t GetMaxEncodeHeight() const noexcept;
	NV_ENC_BUFFER_FORMAT GetPixelFormat() const noexcept;
	DXGI_FORMAT GetD3D11Format(NV_ENC_BUFFER_FORMAT bufferFormat) const noexcept;


private:
	void ClearError();
	void RecordError(const NvEncErrorInfo& error);

	bool CheckHResult(
		HRESULT result,
		const char* operation,
		NvEncErrorCode code = NvEncErrorCode::EncoderFaulted);

	bool CheckNvEncodeApi(
		NVENCSTATUS result,
		const char* operation,
		NvEncErrorCode code = NvEncErrorCode::EncoderFaulted);

	bool ValidateInitializeArguments(ID3D11Device* device, const NvEncConfig& config);

private:
	// 초기화 시점에 정해지고 이후 바뀌지 않는 것들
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

	// 슬롯 리소스
	std::unique_ptr<D3D11VideoProcessorNV12> m_converter;

	std::unique_ptr<NvEncSlot[]> m_slots;
	std::unique_ptr<NvEncSharedInput[]> m_sharedInputs;

	NvEncPacketBuffer m_packetBuffer;

	std::uint32_t m_sharedInputCount = 0;

	// 이벤트 / 스레드
	HANDLE m_eosCompletionEvent = nullptr;

	std::unique_ptr<EncodeCompletionThread> m_encodeCompletionThread;

	// 큐 펌프. 앱이 StartEncodeThread 를 부를 때만 생성된다.
	std::unique_ptr<EncodeThread> m_encodeThread;

	// 유입 큐. 소비자가 이 인코더 하나뿐이라 인코더가 소유한다.
	std::unique_ptr<EncodeFrameQueue> m_inputQueue;

	// 투입 측 — 엔코드 스레드가 쓴다
	std::uint64_t m_timestamp = 0;
	std::uint32_t m_inputSequence = 0;

	// 완료 측 — 완료 스레드가 쓴다
	std::uint32_t m_outputSequence = 0;

	// pending 슬롯과 개수는 같은 mutex로 보호한다. 콜백·드라이버 호출은 락 밖에서 수행한다.
	std::uint32_t m_pendingFrameCount = 0;
	mutable std::mutex m_pendingMutex;
	mutable std::condition_variable m_pendingCv;

	// 읽기 위주 플래그
	std::atomic<bool> m_forceKeyFrame{ false };
	std::atomic<bool> m_acceptingFrames{ false };
	std::atomic<NvEncErrorCode> m_lastError{ NvEncErrorCode::None };
	std::atomic<bool> m_completionStopping{ false };
	NvEncErrorInfo m_lastErrorInfo = {};
	std::atomic<bool> m_faulted{ false };

	// 호스트 수명 주기 호출은 직렬화하며, 입력 제출은 Stop 전에 모두 종료한다.
	// 시작 시도부터 Destroy까지 유지하여 재시작과 콜백 변경을 차단한다.
	bool m_inputSessionStarted = false;
	NvEncFrameReleaseCallback m_frameReleaseCallback = nullptr;
	void* m_frameReleaseUserData = nullptr;

	// 콜백 / 설정
	EncodedPacketCallback m_encodedPacketCallback = nullptr;
	void* m_encodedPacketCallbackUserData = nullptr;
	ErrorCallback m_errorCallback = nullptr;
	void* m_errorCallbackUserData = nullptr;

	// 초기화 설정이다. 실행 중에는 변경하지 않는다.
	NvEncConfig m_userConfig = {};
};

