#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint> // for std::int32_t, std::uint32_t, std::uint64_t, std::uint8_t

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "NvEncTypes.h"

#include "../Nvidia Video Codec SDK/Interface/nvEncodeAPI.h"

#include <Windows.h>
#include <dxgiformat.h>

#include <atomic> // for std::atomic
#include <condition_variable> // for std::condition_variable_any
#include <memory> // for std::unique_ptr
#include <mutex> // for std::mutex
#include <stop_token> // for std::stop_token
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

	// =====================================================================
	// 생성 / 소멸
	// =====================================================================
	D3D11NvEncoder_Impl();
	~D3D11NvEncoder_Impl();

	D3D11NvEncoder_Impl(const D3D11NvEncoder_Impl&) = delete;
	D3D11NvEncoder_Impl& operator=(const D3D11NvEncoder_Impl&) = delete;
	D3D11NvEncoder_Impl(D3D11NvEncoder_Impl&&) = delete;
	D3D11NvEncoder_Impl& operator=(D3D11NvEncoder_Impl&&) = delete;

public:
	// =====================================================================
	// 초기화 / 종료
	// =====================================================================
	bool Initialize(ID3D11Device* device, const NvEncConfig& config, ID3D11ImmediateContextGate* contextGate);
	void Destroy();

	// =====================================================================
	// 공유 입력 풀 등록
	// =====================================================================
	bool RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count);

	// =====================================================================
	// 인코드 스레드 제어
	// =====================================================================
	bool StartEncodeThread();
	void StopEncodeThread();

	// =====================================================================
	// 입력 프레임 접수
	// =====================================================================
	[[nodiscard]] NvEncEnqueueResult EnqueueFrame(const NvEncInputFrame& frame);

	// =====================================================================
	// 콜백 등록
	// =====================================================================
	void SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData);
	void SetErrorCallback(ErrorCallback callback, void* userData);
	void SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData);

	// =====================================================================
	// 키프레임 요청 / 제출 프레임 완료 대기
	// =====================================================================
	void RequestKeyFrame() noexcept;
	bool WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const;

	// =====================================================================
	// 상태 / 설정 조회
	// =====================================================================
	void GetConfig(NvEncConfig& config) const noexcept;
	std::uint32_t GetPendingFrameCount() const;
	bool IsFaulted() const noexcept;
	NvEncErrorCode GetLastError() const noexcept;
	NvEncErrorInfo GetLastErrorInfo() const;

private:
	friend class EncodeCompletionThread;
	friend class EncodeThread;

	// =====================================================================
	// 인코딩 풀 크기 상수
	// =====================================================================
	static constexpr std::uint32_t kMinEncodeBufferCount = 2U;

	// =====================================================================
	// 제출 상태 / 인코딩 슬롯 / 공유 입력 형식
	// =====================================================================
	struct PendingFrame
	{
		std::uint64_t m_frameId = 0;
		bool m_submitted = false;
	};

	// 한 번의 인코딩 제출에 사용하는 자원
	// NVENC 핸들과 이벤트는 세션이 살아 있을 때 Impl 에서 명시적 해제
	struct EncodeSlot
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> m_bgraTexture; // 공유 입력을 복사해 보관하는 인코더 전용 BGRA 텍스처
		Microsoft::WRL::ComPtr<ID3D11Texture2D> m_nv12Texture; // Video Processor 변환 결과이자 NVENC 인코딩 입력 텍스처

		NV_ENC_REGISTERED_PTR m_registeredResource = nullptr; // NV12 텍스처를 NVENC에 등록한 핸들
		NV_ENC_INPUT_PTR m_mappedInput = nullptr; // 등록 자원을 매핑해 얻는 제출용 핸들, 출력 회수 후 매핑 해제
		NV_ENC_OUTPUT_PTR m_bitstream = nullptr; // 슬롯마다 재사용하는 NVENC 압축 출력 버퍼 핸들

		HANDLE m_completionEvent = nullptr; // 비동기 인코딩 완료를 알리는 이벤트, 동기 모드에서는 nullptr
		PendingFrame m_pending = {}; // 현재 제출의 원본 프레임 ID와 출력 회수 전 점유 상태
	};

	// 공유 텍스처를 인코딩 디바이스에서 연 결과
	struct SharedInput
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> m_texture;
		Microsoft::WRL::ComPtr<IDXGIKeyedMutex> m_mutex;
	};

private:
	// =====================================================================
	// 초기화 / 자원 생성
	// =====================================================================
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

	// =====================================================================
	// 입력 준비 / 인코딩 제출
	// =====================================================================
	bool IsInitialized() const noexcept;
	bool CanSubmitFrame() const;
	bool WaitForInputSlot();
	HRESULT StageFrameFromSharedSlot(std::uint32_t sourceSlot, std::uint32_t encodeSlot);
	bool SubmitFrame(std::uint32_t encodeSlot, std::uint64_t frameId);
	bool MapInputResource(std::uint32_t slot);
	bool EncodePicture(std::uint32_t slot);
	std::uint32_t GetInputSlotIndex() const noexcept;

	// =====================================================================
	// 출력 완료 대기 / 회수
	// =====================================================================
	bool WaitForOutput(std::stop_token stopToken);
	bool ProcessEncodeCompletion(std::stop_token stopToken);
	HRESULT WaitForEncodeCompletion(std::uint32_t slot, std::stop_token stopToken);
	HRESULT WaitForDeviceEvent(HANDLE event, std::stop_token stopToken, std::uint32_t timeoutMilliseconds) const;
	bool ReadEncodedBitstream(std::uint32_t slot, NvEncPacket& packet);
	bool UnmapInputResource(std::uint32_t slot);
	void ClearPendingFrame(std::uint32_t slot);
	std::uint32_t GetOutputSlotIndex() const noexcept;
	HANDLE GetCompletionEvent(std::uint32_t slot) const noexcept;

	// =====================================================================
	// 종료 / 자원 해제
	// =====================================================================
	void CloseInput();
	bool DrainEncoder();
	void DestroyEncoderResources();
	void ReleaseSlotNvEncResources(EncodeSlot& slot);
	void DestroyCompletionEvent(HANDLE& event);
	void DestroyEncoder();
	void DestroyBGRAToNV12Converter();
	void DestroyEncodeSlots();
	void UnregisterSharedInputPool();

	// =====================================================================
	// 오류 기록 / 결과 확인
	// =====================================================================
	void HandleSharedInputFailure(HRESULT hr);
	void ClearError();
	void RecordError(const NvEncErrorInfo& error);
	bool CheckHResult(HRESULT result, const char* operation, NvEncErrorCode code = NvEncErrorCode::EncoderFaulted);
	bool CheckNvEncodeApi(
	    NVENCSTATUS result,
	    const char* operation,
	    NvEncErrorCode code = NvEncErrorCode::EncoderFaulted);
	void EnterFaultedState(NvEncErrorCode errorCode, HRESULT detail = E_FAIL);

	// =====================================================================
	// 사용자 콜백 통지
	// =====================================================================
	void InvokeEncodedPacketCallback(const NvEncPacket& packet);
	void InvokeErrorCallback(NvEncErrorCode errorCode);

private:
	// =====================================================================
	// 디바이스 / 컨텍스트 / NVENC 세션
	// =====================================================================
	Microsoft::WRL::ComPtr<ID3D11Device> m_d3d11Device;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_d3d11Context;
	ID3D11ImmediateContextGate* m_contextGate = nullptr;
	void* m_encoderHandle = nullptr;
	NV_ENCODE_API_FUNCTION_LIST m_nvenc = {};

	// =====================================================================
	// NVENC 초기화 설정 / 슬롯 수
	// =====================================================================
	NV_ENC_INITIALIZE_PARAMS m_initParameters = {};
	NV_ENC_CONFIG m_nvencConfig = {};
	std::uint32_t m_encodeSlotCount = 1;

	// =====================================================================
	// 변환기 / 입력 및 인코딩 자원
	// =====================================================================
	std::unique_ptr<D3D11VideoProcessorNV12> m_converter;
	std::unique_ptr<EncodeSlot[]> m_slots; // 인코딩을 위한 리소스 풀
	std::unique_ptr<SharedInput[]> m_sharedInputs; // Shared Texture 접근, 복사를 위한 리소스 풀
	std::vector<std::uint8_t> m_outputBytes;
	std::uint32_t m_sharedInputCount = 0;

	// =====================================================================
	// 완료 이벤트 / 워커 / 입력 메일박스
	// =====================================================================
	HANDLE m_eosCompletionEvent = nullptr;
	std::unique_ptr<EncodeCompletionThread> m_encodeCompletionThread;
	std::unique_ptr<EncodeThread> m_encodeThread;
	std::unique_ptr<EncodeFrameMailbox> m_inputMailbox;

	// =====================================================================
	// 프레임 타임스탬프 / 제출 및 회수 순서
	// =====================================================================
	std::uint64_t m_timestamp = 0;
	std::uint32_t m_inputSequence = 0; // 엔코드 스레드가 사용
	std::uint32_t m_outputSequence = 0; // 완료 스레드가 사용

	// =====================================================================
	// 제출 프레임 수 / 완료 대기 동기화
	// =====================================================================
	std::uint32_t m_pendingFrameCount = 0;
	mutable std::mutex m_pendingMutex;
	mutable std::condition_variable_any m_pendingCondition;

	// =====================================================================
	// 스레드 제어 / 오류 상태
	// =====================================================================
	// 스레드 간 공유하는 제어 상태와 오류 분류
	std::atomic<bool> m_forceKeyFrame{ false };
	std::atomic<bool> m_acceptingFrames{ false };
	std::atomic<NvEncErrorCode> m_lastError{ NvEncErrorCode::None };
	NvEncErrorInfo m_lastErrorInfo = {};
	std::atomic<bool> m_faulted{ false };

	// =====================================================================
	// 세션 구성 상태 / 입력 반납 콜백
	// =====================================================================
	// 호스트 수명 주기 호출은 직렬화하며, 입력 제출은 Stop 전에 모두 종료한다.
	bool m_sessionStarted = false; // 시작 시도부터 Destroy까지 유지하여 재시작과 콜백 변경을 차단
	NvEncFrameReleaseCallback m_frameReleaseCallback = nullptr;
	void* m_frameReleaseUserData = nullptr;

	// =====================================================================
	// 출력 / 오류 콜백
	// =====================================================================
	EncodedPacketCallback m_encodedPacketCallback = nullptr;
	void* m_encodedPacketCallbackUserData = nullptr;
	ErrorCallback m_errorCallback = nullptr;
	void* m_errorCallbackUserData = nullptr;

	// =====================================================================
	// 사용자 초기화 설정
	// =====================================================================
	NvEncConfig m_userConfig = {};
};
