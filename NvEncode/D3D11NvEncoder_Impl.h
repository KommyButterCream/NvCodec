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
#include "NvEncTypes.h"

#include <memory> // for std::unique_ptr
#include <atomic> // for std::atomic
#include <mutex> // for std::mutex
#include <condition_variable> // for std::condition_variable
#include <vector> // for std::vector

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct IDXGIKeyedMutex;
class ID3D11ImmediateContextGate;
class D3D11VideoProcessorNV12;
class EncodeCompletionThread;
class EncodeFrameMailbox;
class EncodeThread;

class D3D11NvEncoder_Impl
{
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

public:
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

	// 키프레임 요청과 제출 슬롯 회수 대기
	void RequestKeyFrame() noexcept;
	bool WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const;

	// 상태 / 설정 조회
	void GetConfig(NvEncConfig& config) const noexcept;
	std::uint32_t GetPendingFrameCount() const;
	bool IsFaulted() const noexcept;
	NvEncErrorCode GetLastError() const noexcept;
	NvEncErrorInfo GetLastErrorInfo() const;

private:
	friend class EncodeCompletionThread;
	friend class EncodeThread;

	static constexpr std::uint32_t kMinEncodeBufferCount = 2U;
	
	struct PendingFrame
	{
		std::uint64_t frameId = 0;
		bool submitted = false;
	};

	// 한 번의 인코딩 제출에 사용하는 자원
	// NVENC 핸들과 이벤트는 세션이 살아 있을 때 Impl 에서 명시적 해제
	struct EncodeSlot
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> bgraTexture; // 공유 입력을 복사해 보관하는 인코더 전용 BGRA 텍스처
		Microsoft::WRL::ComPtr<ID3D11Texture2D> nv12Texture; // Video Processor 변환 결과이자 NVENC 인코딩 입력 텍스처

		NV_ENC_REGISTERED_PTR registeredResource = nullptr; // NV12 텍스처를 NVENC에 등록한 핸들
		NV_ENC_INPUT_PTR mappedInput = nullptr; // 등록 자원을 매핑해 얻는 제출용 핸들, 출력 회수 후 매핑 해제
		NV_ENC_OUTPUT_PTR bitstream = nullptr; // 슬롯마다 재사용하는 NVENC 압축 출력 버퍼 핸들

		HANDLE completionEvent = nullptr; // 비동기 인코딩 완료를 알리는 이벤트, 동기 모드에서는 nullptr
		PendingFrame pending = {}; // 현재 제출의 원본 프레임 ID와 출력 회수 전 점유 상태
	};

	// 공유 텍스처를 인코딩 디바이스에서 연 결과
	struct SharedInput
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
		Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;
	};

private:
	// 초기화와 자원 생성
	bool ValidateInitializeArguments(ID3D11Device* device, const NvEncConfig& config);
	bool CreateEncoderResources();
	bool LoadNvEncApi();
	bool OpenEncodeSession();
	bool InitializeEncoder();
	void ApplyInitOnlyConfig(const NvEncConfig& config);
	void ApplyRateControlConfig(const NvEncConfig& config);
	std::int32_t GetCapabilityValue(GUID guidCodec, NV_ENC_CAPS capsToQuery);
	bool CreateBGRAToNV12Converter();
	bool CreateEncodeTextureSlots();
	bool CreateSlotResources(EncodeSlot& slot);
	bool CreateCompletionEvent(HANDLE& event);
	bool CreateEncodeCompletionThread();

	// 입력 준비와 제출
	bool IsInitialized() const noexcept;
	bool CanSubmitFrame() const;
	bool WaitForInputSlot();
	HRESULT StageFrameFromSharedSlot(std::uint32_t sourceSlot, std::uint32_t encodeSlot);
	bool SubmitFrame(std::uint32_t encodeSlot, std::uint64_t frameId);
	bool MapInputResource(std::uint32_t slot);
	bool EncodePicture(std::uint32_t slot);
	std::uint32_t GetInputSlotIndex() const noexcept;

	// 출력 대기와 회수
	bool WaitForOutput();
	bool ProcessEncodeCompletion(HANDLE stopEvent);
	HRESULT WaitForEncodeCompletion(std::uint32_t slot, HANDLE stopEvent);
	HRESULT WaitForDeviceEvent(HANDLE event, HANDLE stopEvent, std::uint32_t timeoutMilliseconds) const;
	bool ReadEncodedBitstream(std::uint32_t slot, NvEncPacket& packet);
	bool UnmapInputResource(std::uint32_t slot);
	void ClearPendingFrame(std::uint32_t slot);
	std::uint32_t GetOutputSlotIndex() const noexcept;
	HANDLE GetCompletionEvent(std::uint32_t slot) const noexcept;

	// 종료와 자원 해제
	void CloseInput();
	bool DrainEncoder();
	void RequestCompletionStop();
	void DestroyEncodeCompletionThread();
	void DestroyEncoderResources();
	void ReleaseSlotNvEncResources(EncodeSlot& slot);
	void DestroyCompletionEvent(HANDLE& event);
	void DestroyEncoder();
	void DestroyBGRAToNV12Converter();
	void DestroyEncodeSlots();
	void UnregisterSharedInputPool();

	// 오류 기록과 콜백
	void HandleSharedInputFailure(HRESULT hr);
	void ClearError();
	void RecordError(const NvEncErrorInfo& error);
	bool CheckHResult(HRESULT result, const char* operation, NvEncErrorCode code = NvEncErrorCode::EncoderFaulted);
	bool CheckNvEncodeApi(NVENCSTATUS result, const char* operation, NvEncErrorCode code = NvEncErrorCode::EncoderFaulted);
	void EnterFaultedState(NvEncErrorCode errorCode, HRESULT detail = E_FAIL);
	void InvokeEncodedPacketCallback(const NvEncPacket& packet);
	void InvokeErrorCallback(NvEncErrorCode errorCode);

private:
	// 세션 동안 유지하는 디바이스·컨텍스트 참조와 외부 동기화 객체
	Microsoft::WRL::ComPtr<ID3D11Device> m_D3D11Device;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_D3D11Context;
	ID3D11ImmediateContextGate* m_contextGate = nullptr;

	void* m_encoderHandle = nullptr;
	NV_ENCODE_API_FUNCTION_LIST m_nvenc = {};

	// NVENC 에 그대로 넘기는 구조체. 앱이 준 원본은 m_userConfig 쪽이다.
	NV_ENC_INITIALIZE_PARAMS m_initParameters = {};
	NV_ENC_CONFIG m_nvencConfig = {};

	std::uint32_t m_encodeSlotCount = 1;

	// 슬롯 리소스
	std::unique_ptr<D3D11VideoProcessorNV12> m_converter;

	std::unique_ptr<EncodeSlot[]> m_slots;			// 인코딩을 위한 리소스 풀
	std::unique_ptr<SharedInput[]> m_sharedInputs;  // Shared Texture 접근, 복사를 위한 리소스 풀

	// 완료 워커가 재사용하며, 출력 콜백 동안 바이트를 빌려준다.
	std::vector<std::uint8_t> m_outputBytes;

	std::uint32_t m_sharedInputCount = 0;

	// 이벤트 / 스레드
	HANDLE m_eosCompletionEvent = nullptr;

	std::unique_ptr<EncodeCompletionThread> m_encodeCompletionThread;

	// 입력 제출 워커. 앱이 StartEncodeThread 를 부를 때만 생성된다.
	std::unique_ptr<EncodeThread> m_encodeThread;

	// 입력 메일박스. 소비자가 이 인코더 하나뿐이라 인코더가 소유한다.
	std::unique_ptr<EncodeFrameMailbox> m_inputMailbox;

	std::uint64_t m_timestamp = 0;
	std::uint32_t m_inputSequence = 0; // 엔코드 스레드가 사용
	std::uint32_t m_outputSequence = 0;	// 완료 스레드가 사용

	// pending 슬롯과 개수는 같은 mutex로 보호한다. 콜백·드라이버 호출은 락 밖에서 수행한다.
	std::uint32_t m_pendingFrameCount = 0;
	mutable std::mutex m_pendingMutex;
	mutable std::condition_variable m_pendingCondition;

	// 스레드 간 공유하는 제어 상태와 오류 분류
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

