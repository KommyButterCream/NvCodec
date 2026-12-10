#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include "../Nvidia Video Codec SDK/include/NvDecoder/nvcuvid.h"
#include "../Nvidia Video Codec SDK/include/NvDecoder/cuviddec.h"

#include "D3D11NvDecoder.h"
#include "NvDecConfig.h"

#include <array> // for std::array
#include <cstddef> // for std::size_t
#include <memory> // for std::unique_ptr
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <mutex> // for std::mutex
#include <source_location> // for std::source_location

class ID3D11ImmediateContextGate;
class DecodePacketQueue;
class DecodeThread;

class D3D11NvDecoder_Impl
{
public:
	struct VideoFormatDesc
	{
		cudaVideoCodec codec = cudaVideoCodec::cudaVideoCodec_H264;
		cudaVideoChromaFormat chromaFormat = cudaVideoChromaFormat::cudaVideoChromaFormat_420;
		cudaVideoSurfaceFormat outputFormat = cudaVideoSurfaceFormat::cudaVideoSurfaceFormat_NV12;
		cudaVideoDeinterlaceMode interlaceMode = cudaVideoDeinterlaceMode::cudaVideoDeinterlaceMode_Weave;

		uint8_t bitDepthMinus8 = 0;


		uint32_t codedWidth = 0;
		uint32_t codedHeight = 0;

		uint32_t maxCodedWidth = 0;
		uint32_t maxCodedHeight = 0;

		uint32_t lumaWidth = 0;
		uint32_t lumaHeight = 0;
		uint32_t decodeSurfaceCount = 0;
	};

	using ErrorCallback = D3D11NvDecoder::ErrorCallback;
	using Frame = D3D11NvDecoder::Frame;

	// =====================================================================
	// 생성 / 소멸
	// =====================================================================
	D3D11NvDecoder_Impl();
	~D3D11NvDecoder_Impl();

	D3D11NvDecoder_Impl(const D3D11NvDecoder_Impl&) = delete;
	D3D11NvDecoder_Impl& operator=(const D3D11NvDecoder_Impl&) = delete;

	// =====================================================================
	// 초기화 / 종료
	// =====================================================================
	bool Initialize(
		ID3D11Device* device,
		const NvDecConfig& config,
		ID3D11ImmediateContextGate* contextGate);
	void Destroy();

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
	bool Parse(const uint8_t* data, uint32_t size, uint64_t timestamp,
		bool endOfPicture, bool endOfStream, bool discontinuity);

	// =====================================================================
	// 프레임 수신
	// =====================================================================
	Frame* AcquireFrame();
	void ReleaseFrame(Frame* frame);
	// Retain only an acquired frame (e.g. inside FrameCallback). Release once per retain.
	// All retained frames must be released before Destroy; reconfiguration waits for them.
	bool RetainFrame(const Frame& frame);
	bool GetSharedOutputPool(D3D11NvDecoder::SharedOutputPool& pool) const;


	bool IsFaulted() const;
	NvDecErrorCode GetLastError() const;
	NvDecErrorInfo GetLastErrorInfo() const;

private:
	// --- 파서 콜백 (NVDEC) ---
	static int32_t CUDAAPI VideoSequenceCallback(void* userData, CUVIDEOFORMAT* format);
	static int32_t CUDAAPI PictureDecodeCallback(void* userData, CUVIDPICPARAMS* pictureParams);
	static int32_t CUDAAPI PictureDisplayCallback(void* userData, CUVIDPARSERDISPINFO* displayInfo);

	int32_t OnVideoSequence(CUVIDEOFORMAT* format);
	int32_t OnPictureDecode(CUVIDPICPARAMS* pictureParams);
	int32_t OnPictureDisplay(CUVIDPARSERDISPINFO* displayInfo);

	// --- 초기화 / 리소스 생성 ---
	bool CreateCudaResources();

	bool CreateOutputSlots();
	void DestroyOutputSlots();

	bool CreateBGRAStagingBuffers();
	void DestroyBGRAStagingBuffers();

	bool CreateInputQueue(std::size_t depth, std::size_t bufferSize);

	void WaitForAllSlotGpuWork();

	// 파서 규약에 따라 실패는 0, 기존 서페이스 수 유지는 1,
	// 새 서페이스 수를 지정할 때는 2 이상의 값을 반환한다.
	int32_t ReconfigureForVideoFormat(CUVIDEOFORMAT* videoFormat);

	// --- 오류 / 콜백 통지 ---
	// CUDA context의 push/pop을 이 Impl의 오류 기록에 연결한다.
	class ScopedCudaContext;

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

	void EnterFaultedState(
		NvDecErrorCode errorCode,
		HRESULT detail = E_FAIL,
		const char* operation = nullptr,
		std::source_location location = std::source_location::current());

	void InvokeFrameCallback(const Frame& frame);
	void InvokeErrorCallback(NvDecErrorCode errorCode);
	// --- 조회 ---
	bool IsSlotReferenced(uint32_t slot) const;

private:
	friend class DecodeThread;

	// 출력 슬롯. 하나의 슬롯 번호가 아래를 전부 색인한다.
	// 엔코더의 슬롯 링과 같은 구조다.
	static constexpr uint32_t kMaxOutputSlotCount = 32;
	static constexpr uint32_t kMinOutputSlotCount = 2;

	struct DecodeOutputSlot
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture; // BGRA 출력 텍스처 소유
		Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyedMutex; // 공유 텍스처 접근권 동기화
		CUgraphicsResource cudaResource = nullptr; // 텍스처의 CUDA interop 등록
		CUevent decodeCompleteEvent = nullptr; // 변환·복사 완료 이벤트
		CUdeviceptr bgraBuffer = 0; // BGRA 변환 결과 저장 메모리
		std::size_t bgraPitch = 0; // 해당 버퍼의 실제 행 간격
		Frame frame = {}; // 텍스처를 빌려주는 프레임 정보
	};

	// =====================================================================
	// 초기화 시점에 정해지고 이후 바뀌지 않는 것들
	// =====================================================================
	Microsoft::WRL::ComPtr<ID3D11Device> m_D3D11Device;
	ID3D11ImmediateContextGate* m_contextGate = nullptr;

	CUdevice m_cudaDevice = 0;
	CUcontext m_cudaContext = nullptr;
	CUvideoctxlock m_videoContextLock = nullptr;
	CUstream m_cudaStream = nullptr;

	CUvideodecoder m_decoderHandle = nullptr;
	CUvideoparser m_parserHandle = nullptr;

	// 앱이 준 설정 원본.
	NvDecConfig m_userConfig = {};

	// =====================================================================
	// 출력 슬롯 리소스
	// =====================================================================
	uint32_t m_outputSlotCount = 0;
	uint64_t m_outputPoolGeneration = 0;
	std::array<DecodeOutputSlot, kMaxOutputSlotCount> m_outputSlots = {};

	uint32_t m_outputTextureWidth = 0;
	uint32_t m_outputTextureHeight = 0;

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

	// StartDecodeThread 이전에 SetFrameCallback 이 불릴 수 있다.
	D3D11NvDecoder::FrameCallback m_frameCallback = nullptr;
	void* m_frameCallbackUserData = nullptr;

	ErrorCallback m_errorCallback = nullptr;
	void* m_errorCallbackUserData = nullptr;

	// =====================================================================
	// 생산 측 — 파싱 / 표시 경로가 쓴다
	// 래핑하지 않는 단조증가 카운터. 슬롯은 & (count - 1) 로 얻는다.
	// =====================================================================
	alignas(64) volatile LONG m_inputSequence = 0;

	// =====================================================================
	// 소비 측 — AcquireFrame / ReleaseFrame 이 쓴다
	// =====================================================================
	alignas(64) volatile LONG m_outputSequence = 0;
	SRWLOCK m_leaseLock = SRWLOCK_INIT;
	CONDITION_VARIABLE m_leaseChanged = CONDITION_VARIABLE_INIT;
	// 참조 수가 1 이상인 출력 슬롯의 개수.
	volatile LONG m_referencedSlotCount = 0;

	// =====================================================================
	// 읽기 위주 상태
	// =====================================================================
	alignas(64) volatile LONG m_faulted = FALSE;
	volatile LONG m_reconfiguring = FALSE;

	// 출력 슬롯별 참조 수. AcquireFrame에서 1로 설정하고 RetainFrame/ReleaseFrame에서 증감한다.
	// 참조 수가 0이 될 때까지 해당 슬롯에는 새 프레임을 쓸 수 없다.
	alignas(64) volatile LONG m_slotReferenceCounts[kMaxOutputSlotCount] = {};

	// 오류 상세를 읽고 쓰는 동안만 사용한다.
	mutable std::mutex m_errorMutex;
	NvDecErrorInfo m_lastErrorInfo = {};

	// 호스트의 초기화·시작·종료·콜백 등록 호출은 직렬화한다.
	// 시작 시도 또는 첫 Parse부터 Destroy까지 콜백 변경을 금지한다.
	bool m_sessionStarted = false;
};
