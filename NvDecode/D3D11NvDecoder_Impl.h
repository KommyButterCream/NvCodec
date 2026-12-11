#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <wrl/client.h>
#include <cuda_runtime_api.h>
#include <d3d11.h>
#include <dxgi.h>

#include "../Nvidia Video Codec SDK/include/NvDecoder/nvcuvid.h"
#include "../Nvidia Video Codec SDK/include/NvDecoder/cuviddec.h"

#include "D3D11NvDecoder.h"
#include "NvDecTypes.h"

#include <atomic> // for std::atomic_bool
#include <condition_variable> // for std::condition_variable
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t, std::uint64_t
#include <array> // for std::array
#include <cstddef> // for std::size_t
#include <memory> // for std::unique_ptr
#include <mutex> // for std::mutex
#include <source_location> // for std::source_location

class ID3D11ImmediateContextGate;
class DecodePacketQueue;
class DecodeThread;

class D3D11NvDecoder_Impl
{
public:
	using ErrorCallback = D3D11NvDecoder::ErrorCallback;
	using Frame = D3D11NvDecoder::Frame;

	// =====================================================================
	// 생성 / 소멸
	// =====================================================================
	D3D11NvDecoder_Impl();
	~D3D11NvDecoder_Impl();

	D3D11NvDecoder_Impl(const D3D11NvDecoder_Impl&) = delete;
	D3D11NvDecoder_Impl& operator=(const D3D11NvDecoder_Impl&) = delete;
	D3D11NvDecoder_Impl(D3D11NvDecoder_Impl&&) = delete;
	D3D11NvDecoder_Impl& operator=(D3D11NvDecoder_Impl&&) = delete;

	// =====================================================================
	// 초기화 / 종료
	// =====================================================================
	bool Initialize(
		ID3D11Device* device,
		const NvDecConfig& config,
		ID3D11ImmediateContextGate* contextGate);
	bool Destroy();

	// =====================================================================
	// 디코드 스레드 제어
	// =====================================================================
	bool StartDecodeThread();
	void StopDecodeThread();

	// 유입. 디코드 스레드가 꺼내 간다.
	bool EnqueuePacket(const NvDecPacket& packet);

	// =====================================================================
	// 콜백 등록
	// =====================================================================
	void SetFrameCallback(D3D11NvDecoder::FrameCallback callback, void* userData);
	void SetErrorCallback(ErrorCallback callback, void* userData);

	// =====================================================================
	// 비트스트림 투입
	// =====================================================================
	bool Parse(const std::uint8_t* data, std::uint32_t size, std::uint64_t timestamp,
		bool endOfPicture, bool endOfStream, bool discontinuity);

	// =====================================================================
	// 프레임 수신
	// =====================================================================
	Frame* AcquireFrame();
	void ReleaseFrame(Frame* frame);
	// 보유 중인 프레임의 참조만 추가한다. 추가 참조마다 한 번씩 반납한다.
	bool RetainFrame(const Frame& frame);
	bool GetSharedOutputPool(D3D11NvDecoder::SharedOutputPool& pool) const;

	bool IsFaulted() const noexcept;
	NvDecErrorCode GetLastError() const;
	NvDecErrorInfo GetLastErrorInfo() const;

private:
	friend class DecodeThread;

	// 호출 스레드의 CUDA 컨텍스트를 설정하고 이전 컨텍스트를 복원한다.
	class ScopedCudaContext;
	// NVDEC 입력 매핑과 공유 출력 접근권을 처리 범위 동안 유지한다.
	class ScopedFrameAccess;

	static constexpr std::uint32_t kMinOutputSlotCount = 2;
	static constexpr std::uint32_t kMaxOutputSlotCount = 32;

	// NVDEC 시퀀스 콜백의 반환 규약이다.
	static constexpr std::int32_t kSequenceFailed = 0;
	static constexpr std::int32_t kKeepSurfaceCount = 1;

	struct VideoFormatDesc
	{
		std::uint32_t codedWidth = 0;
		std::uint32_t codedHeight = 0;
		std::uint32_t maxCodedWidth = 0;
		std::uint32_t maxCodedHeight = 0;
		std::uint32_t outputWidth = 0;
		std::uint32_t outputHeight = 0;
		std::uint32_t decodeSurfaceCount = 0;
	};

	struct DecodeOutputSlot
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture; // BGRA 출력 텍스처 소유
		Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex; // 공유 텍스처 접근권 동기화
		CUgraphicsResource cudaResource = nullptr; // 텍스처의 CUDA interop 등록
		CUdeviceptr bgraBuffer = 0; // BGRA 변환 결과 저장 메모리
		std::size_t bgraPitch = 0; // 해당 버퍼의 실제 행 간격
		Frame frame = {}; // 텍스처를 빌려주는 프레임 정보
		std::uint32_t referenceCount = 0; // m_frameMutex로 보호하는 외부 참조 수
	};

private:
	// 초기화
	bool CreateCudaResources();
	bool CreateCudaContext();
	bool CreateParser();
	bool CreateInputQueue(std::size_t depth, std::size_t initialPacketCapacity, std::size_t maxPacketSize);

	// 출력 자원 생성
	bool CreateOutputResources();
	bool CreateOutputResource(DecodeOutputSlot& output);

	// NVDEC 콜백 진입점
	static std::int32_t CUDAAPI VideoSequenceCallback(void* userData, CUVIDEOFORMAT* format);
	static std::int32_t CUDAAPI PictureDecodeCallback(void* userData, CUVIDPICPARAMS* pictureParams);
	static std::int32_t CUDAAPI PictureDisplayCallback(void* userData, CUVIDPARSERDISPINFO* displayInfo);

	// 스트림 설정과 디코딩
	std::int32_t OnVideoSequence(CUVIDEOFORMAT* format);
	bool ValidateVideoFormat(const CUVIDEOFORMAT& format);
	bool CheckDecoderCapabilities(const CUVIDEOFORMAT& format);
	bool CreateDecoder(const CUVIDEOFORMAT& format);
	// 실패는 0, 기존 서페이스 수 유지는 1, 새 서페이스 수 지정은 2 이상이다.
	std::int32_t ReconfigureForVideoFormat(const CUVIDEOFORMAT& format);
	std::int32_t OnPictureDecode(CUVIDPICPARAMS* pictureParams);

	// 출력 프레임 생성
	std::int32_t OnPictureDisplay(CUVIDPARSERDISPINFO* displayInfo);
	bool CopyDecodedFrameToOutput(std::uint32_t slot, CUdeviceptr decodedFrame, std::size_t sourcePitch);
	bool ConvertAndCopyFrame(const DecodeOutputSlot& output, CUarray destinationArray,
		CUdeviceptr decodedFrame, std::size_t sourcePitch);

	// 출력 프레임 수명
	bool IsSlotReferenced(std::uint32_t slot) const;
	void WaitForFrameReturns();

	// GPU 완료 대기와 자원 해제
	bool WaitForGpuWork();
	bool DestroyOutputResource(DecodeOutputSlot& output);
	bool DestroyOutputResources();
	bool DestroyCudaResources();

	// 모든 자원 해제 후 세션 상태를 초기화한다.
	void ResetSessionState();

	// 오류 기록
	void ClearError();
	void RecordError(const NvDecErrorInfo& error);

	bool CheckHResult(
		HRESULT result,
		const char* operation = nullptr,
		NvDecErrorCode code = NvDecErrorCode::DecoderFaulted,
		std::source_location location = std::source_location::current());

	bool CheckCudaResult(
		CUresult result,
		const char* operation = nullptr,
		NvDecErrorCode code = NvDecErrorCode::DecoderFaulted,
		std::source_location location = std::source_location::current());

	bool CheckCudaRuntimeResult(
		cudaError_t result,
		const char* operation,
		NvDecErrorCode code = NvDecErrorCode::DisplayFailed,
		std::source_location location = std::source_location::current());

	void EnterFaultedState(
		NvDecErrorCode errorCode,
		HRESULT detail = E_FAIL,
		const char* operation = nullptr,
		std::source_location location = std::source_location::current());

	// 사용자 콜백 통지
	void DeferOutputPoolExhausted();
	void DispatchPendingErrorNotifications();
	void InvokeFrameCallback(const Frame& frame);
	void InvokeErrorCallback(NvDecErrorCode errorCode);

private:
	// =====================================================================
	// 디바이스와 CUDA / NVDEC 자원
	// =====================================================================
	Microsoft::WRL::ComPtr<ID3D11Device> m_device;
	ID3D11ImmediateContextGate* m_contextGate = nullptr;

	CUdevice m_cudaDevice = 0;
	CUcontext m_cudaContext = nullptr;
	CUvideoctxlock m_videoContextLock = nullptr;
	CUstream m_cudaStream = nullptr;

	CUvideodecoder m_decoderHandle = nullptr;
	CUvideoparser m_parserHandle = nullptr;

	// 앱이 준 설정 원본.
	NvDecConfig m_config = {};

	// =====================================================================
	// 출력 슬롯 리소스
	// =====================================================================
	std::uint32_t m_outputSlotCount = 0;
	std::uint64_t m_outputPoolGeneration = 0;
	std::array<DecodeOutputSlot, kMaxOutputSlotCount> m_outputSlots = {};


	// NVDEC 가 준 원본 포맷과, 그것을 이 클래스가 쓰기 좋게 풀어 둔 사본.
	// 스트림 포맷이 바뀌었는지는 원본끼리 비교해서 판단한다.
	CUVIDEOFORMAT m_currentVideoFormat = {};
	VideoFormatDesc m_videoFormatDesc = {};

	// =====================================================================
	// 디코드 스레드 / 콜백
	// =====================================================================

	// 워커보다 오래 살아 있어야 하므로 먼저 선언한다.
	std::unique_ptr<DecodePacketQueue> m_inputQueue;
	// 직접 Parse하는 경우에는 생성하지 않는다.
	std::unique_ptr<DecodeThread> m_decodeThread;

	// 시작 시도 또는 첫 Parse 이후에는 콜백 구성을 유지한다.
	D3D11NvDecoder::FrameCallback m_frameCallback = nullptr;
	void* m_frameCallbackUserData = nullptr;

	ErrorCallback m_errorCallback = nullptr;
	void* m_errorCallbackUserData = nullptr;

	// 출력 생성·획득·풀 조회를 직렬화한다. 반납 경로에서는 획득하지 않는다.
	mutable std::mutex m_processingMutex;
	std::uint64_t m_writeSequence = 0;
	std::uint64_t m_readSequence = 0;

	mutable std::mutex m_frameMutex;
	std::condition_variable m_framesReturned;
	std::atomic_bool m_faulted = false;

	// 오류 상세와 대기 중인 통지를 보호한다.
	mutable std::mutex m_errorMutex;
	NvDecErrorInfo m_lastErrorInfo = {};
	NvDecErrorCode m_pendingFaultNotification = NvDecErrorCode::None;
	bool m_pendingOutputPoolExhausted = false;

	// 초기화·시작·종료·콜백 등록은 호스트가 직렬화한다.
	// 시작 시도 또는 첫 Parse부터 Destroy까지 세션 구성을 고정한다.
	bool m_sessionStarted = false;
};
