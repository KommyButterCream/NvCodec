#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "D3D11NvDecoder.h"
#include "NvDecTypes.h"

#include <cuda_runtime_api.h>
#include "../Nvidia Video Codec SDK/include/NvDecoder/nvcuvid.h"
#include "../Nvidia Video Codec SDK/include/NvDecoder/cuviddec.h"

#include <Windows.h>
#include <wrl/client.h>
#include <d3d11.h>
#include <dxgi.h>

#include <array> // for std::array
#include <atomic> // for std::atomic_bool
#include <condition_variable> // for std::condition_variable
#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t, std::uint64_t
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
	bool Initialize(ID3D11Device* device, const NvDecConfig& config, ID3D11ImmediateContextGate* contextGate);
	bool Destroy();
	bool Shutdown();

	// =====================================================================
	// 디코드 스레드 제어
	// =====================================================================
	bool StartDecodeThread();
	void StopDecodeThread();

	// =====================================================================
	// 입력 패킷 접수
	// =====================================================================
	[[nodiscard]] NvDecEnqueueResult EnqueuePacket(const NvDecPacket& packet);

	// =====================================================================
	// 콜백 등록
	// =====================================================================
	void SetFrameCallback(D3D11NvDecoder::FrameCallback callback, void* userData);
	void SetErrorCallback(ErrorCallback callback, void* userData);

	// =====================================================================
	// 비트스트림 디코딩
	// =====================================================================
	bool Parse(
	    const std::uint8_t* data,
	    std::uint32_t size,
	    std::uint64_t timestamp,
	    bool endOfPicture,
	    bool endOfStream,
	    bool discontinuity);

	// =====================================================================
	// 프레임 수신
	// =====================================================================
	Frame* AcquireFrame();
	void ReleaseFrame(const Frame* frame, bool retire = false);
	bool RetainFrame(const Frame& frame);
	bool GetSharedOutputPool(D3D11NvDecoder::SharedOutputPool& pool) const;

	// =====================================================================
	// 오류 상태 조회
	// =====================================================================
	bool IsFaulted() const noexcept;
	NvDecErrorCode GetLastError() const;
	NvDecErrorInfo GetLastErrorInfo() const;

private:
	friend class DecodeThread;

	// =====================================================================
	// 내부 자원 수명 관리 형식
	// =====================================================================
	class ScopedCudaContext;
	class ScopedFrameAccess;

	// =====================================================================
	// 출력 풀 / NVDEC 반환 규약 상수
	// =====================================================================
	static constexpr std::uint32_t kMinOutputSlotCount = 2;
	static constexpr std::uint32_t kMaxOutputSlotCount = 32;

	static constexpr std::int32_t kSequenceFailed = 0;
	static constexpr std::int32_t kKeepSurfaceCount = 1;

	// =====================================================================
	// 영상 포맷 / 출력 슬롯 형식
	// =====================================================================
	struct VideoFormatDesc
	{
		std::uint32_t m_codedWidth = 0;
		std::uint32_t m_codedHeight = 0;
		std::uint32_t m_maxCodedWidth = 0;
		std::uint32_t m_maxCodedHeight = 0;
		std::uint32_t m_outputWidth = 0;
		std::uint32_t m_outputHeight = 0;
		std::uint32_t m_decodeSurfaceCount = 0;
	};

	struct DecodeOutputSlot
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> m_bgraTexture; // BGRA 출력 텍스처 소유
		Microsoft::WRL::ComPtr<IDXGIKeyedMutex> m_keyedMutex;  // 공유 텍스처 접근권 동기화

		CUgraphicsResource m_cudaResource = nullptr;    // 텍스처의 CUDA interop 등록
		CUsurfObject m_surface = 0;        // 매핑된 출력 배열을 참조하는 surface
		bool m_cudaMapped = false;        // CUDA 매핑 해제 요청이 필요한 상태
		bool m_gpuWorkPending = false;       // 스트림 작업의 완료 확인이 필요한 상태
		CUdeviceptr m_decodedFrame = 0;       // 반납 전까지 유지할 NVDEC 입력 매핑
		bool m_keyedMutexHeld = false;       // 아직 반납하지 않은 공유 출력 접근권

		Frame m_frame = {};          // 텍스처를 빌려주는 프레임 정보
		bool m_retired = false;         // 오류 발생 시 슬롯 재사용 금지 플래그
		std::uint32_t m_referenceCount = 0;      // m_frameMutex로 보호하는 외부 참조 수
	};

private:
	// =====================================================================
	// CUDA / 파서 / 입력 큐 생성
	// =====================================================================
	bool CreateCudaResources();
	bool CreateCudaContext();
	bool CreateParser();
	bool CreateInputQueue(std::size_t depth, std::size_t initialPacketCapacity, std::size_t maxPacketSize);

	// =====================================================================
	// 출력 자원 생성
	// =====================================================================
	bool CreateOutputResources();
	bool CreateOutputResource(DecodeOutputSlot& output);

	// =====================================================================
	// NVDEC 콜백 진입점
	// =====================================================================
	// 영상 포맷 확인, 디코더·출력 풀 생성 또는 재설정
	static std::int32_t CUDAAPI VideoSequenceCallback(void* userData, CUVIDEOFORMAT* format);
	// 프레임의 디코딩 작업을 NVDEC에 제출
	static std::int32_t CUDAAPI PictureDecodeCallback(void* userData, CUVIDPICPARAMS* pictureParams);
	// 표시할 프레임을 BGRA 출력 텍스처에 직접 변환하고 게시
	static std::int32_t CUDAAPI PictureDisplayCallback(void* userData, CUVIDPARSERDISPINFO* displayInfo);

	// =====================================================================
	// 스트림 설정 / 디코딩
	// =====================================================================
	std::int32_t OnVideoSequence(CUVIDEOFORMAT* format);
	bool ValidateVideoFormat(const CUVIDEOFORMAT& format);
	bool CheckDecoderCapabilities(const CUVIDEOFORMAT& format);
	bool CreateDecoder(const CUVIDEOFORMAT& format);
	std::int32_t ReconfigureForVideoFormat(const CUVIDEOFORMAT& format);
	std::int32_t OnPictureDecode(CUVIDPICPARAMS* pictureParams);

	// =====================================================================
	// 출력 프레임 생성 / 변환
	// =====================================================================
	std::int32_t OnPictureDisplay(CUVIDPARSERDISPINFO* displayInfo);
	bool ConvertDecodedFrameToOutput(std::uint32_t slot, CUdeviceptr decodedFrame, std::size_t sourcePitch);

	bool ConvertFrameToSurface(CUsurfObject destinationSurface, CUdeviceptr decodedFrame, std::size_t sourcePitch);

	// =====================================================================
	// 출력 접근 정리
	// =====================================================================
	bool FinishOutputSurfaceAccess(DecodeOutputSlot& output);
	bool FinishFrameAccess(DecodeOutputSlot& output);
	bool UnlockVideoContext();

	// =====================================================================
	// 출력 프레임 수명 관리
	// =====================================================================
	bool IsSlotUnavailable(std::uint32_t slot) const;
	void WaitForFrameReturns();

	// =====================================================================
	// GPU 완료 대기 / 자원 해제
	// =====================================================================
	bool WaitForGpuWork();
	bool DestroyOutputResource(DecodeOutputSlot& output);
	bool DestroyOutputResources();
	bool DestroyCudaResources();

	// =====================================================================
	// 세션 상태 초기화
	// =====================================================================
	void ResetSessionState();

	// =====================================================================
	// 오류 기록 / 결과 확인
	// =====================================================================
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

	// =====================================================================
	// 사용자 콜백 통지
	// =====================================================================
	void DeferOutputUnavailable();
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
	bool m_videoContextUnlockFailed = false; // 다른 스레드에서 잠금 재획득·파괴를 시도하지 않도록 보존
	CUstream m_cudaStream = nullptr;

	CUvideodecoder m_decoderHandle = nullptr;
	CUvideoparser m_parserHandle = nullptr;

	// =====================================================================
	// 초기화 설정
	// =====================================================================
	NvDecConfig m_config = {};

	// =====================================================================
	// 출력 슬롯 리소스
	// =====================================================================
	std::uint32_t m_outputSlotCount = 0;
	std::uint64_t m_outputPoolGeneration = 0;
	// 디코딩 완료 텍스처 및 정보 저장 및 관리
	std::array<DecodeOutputSlot, kMaxOutputSlotCount> m_outputSlots = {};

	// =====================================================================
	// 스트림 포맷 상태
	// =====================================================================
	CUVIDEOFORMAT m_currentVideoFormat = {};
	VideoFormatDesc m_videoFormatDesc = {};

	// =====================================================================
	// 디코드 스레드 / 콜백
	// =====================================================================
	std::unique_ptr<DecodePacketQueue> m_inputQueue;
	// 비동기 디코딩을 처음 시작할 때 생성하고 세션 사이에도 유지한다.
	std::unique_ptr<DecodeThread> m_decodeThread;

	D3D11NvDecoder::FrameCallback m_frameCallback = nullptr;
	void* m_frameCallbackUserData = nullptr;

	ErrorCallback m_errorCallback = nullptr;
	void* m_errorCallbackUserData = nullptr;

	// =====================================================================
	// 출력 순서 / 프레임 수명 동기화
	// =====================================================================
	mutable std::mutex m_processingMutex;
	std::uint64_t m_writeSequence = 0;
	std::uint64_t m_readSequence = 0;

	mutable std::mutex m_frameMutex;
	std::condition_variable m_framesReturned;
	std::atomic_bool m_faulted = false;

	// =====================================================================
	// 오류 기록 / 대기 통지 상태
	// =====================================================================
	mutable std::mutex m_errorMutex;
	NvDecErrorInfo m_lastErrorInfo = {};
	NvDecErrorCode m_pendingFaultNotification = NvDecErrorCode::None;
	bool m_pendingOutputUnavailable = false;

	// =====================================================================
	// 세션 구성 상태
	// =====================================================================
	bool m_sessionStarted = false;
};
