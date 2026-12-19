#include "D3D11NvDecoder_Impl.h"

#include "DecodeThread.h"
#include "DecodePacketQueue.h"
#include "ColorSpaceCuda.cuh"
#include "../../D3D11Engine/Device/ID3D11ImmediateContextGate.h"

#include <cudaD3D11.h>

#include <bit> // for std::has_single_bit
#include <cstddef> // for std::size_t
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t, std::uint64_t
#include <limits> // for std::numeric_limits
#include <memory> // for std::make_unique
#include <mutex> // for std::lock_guard, std::unique_lock, std::mutex
#include <new> // for std::bad_alloc
#include <source_location> // for std::source_location
#include <system_error> // for std::system_error
#include <utility> // for std::move, std::exchange

namespace
{
	inline std::uint32_t WrapRingIndex(std::uint64_t sequence, std::uint32_t bufferCount) noexcept
	{
		// 0이 아닌 2의 거듭제곱 크기인 출력 풀에서 순번을 슬롯 인덱스로 변환한다.
		return static_cast<std::uint32_t>(sequence & (bufferCount - 1U));
	}
}

// 현재 스레드에서 디코더의 CUDA 컨텍스트를 사용하도록 설정
class D3D11NvDecoder_Impl::ScopedCudaContext
{
public:
	explicit ScopedCudaContext(D3D11NvDecoder_Impl& owner)
	    : m_owner(owner)
	{
		// 디코더의 CUDA 컨텍스트를 현재 스레드에 적용하고 성공 여부를 저장한다.
		if (!m_owner.m_cudaContext)
		{
			m_owner.CheckHResult(E_UNEXPECTED, "ScopedCudaContext: context");

			return;
		}

		m_active = m_owner.CheckCudaResult(cuCtxPushCurrent(m_owner.m_cudaContext), "cuCtxPushCurrent");
	}

	~ScopedCudaContext()
	{
		// 명시적인 정리가 누락된 경우 이전 CUDA 컨텍스트 복원을 시도한다.
		Close();
	}

	bool Close()
	{
		// 현재 스레드의 이전 CUDA 컨텍스트를 복원하고 성공 여부를 반환한다.
		if (!m_active)
		{
			return true;
		}

		m_active = false;

		return m_owner.CheckCudaResult(cuCtxPopCurrent(nullptr), "cuCtxPopCurrent");
	}

	ScopedCudaContext(const ScopedCudaContext&) = delete;
	ScopedCudaContext& operator=(const ScopedCudaContext&) = delete;

	bool IsActive() const noexcept
	{
		// 현재 스레드에 CUDA 컨텍스트가 적용된 상태인지 확인한다.
		return m_active;
	}

private:
	D3D11NvDecoder_Impl& m_owner;
	bool m_active = false;
};

// 처리 범위에서는 NVDEC 잠금을 관리하고, 미반납 GPU 접근 상태는 출력 슬롯에 보존한다.
class D3D11NvDecoder_Impl::ScopedFrameAccess
{
public:
	explicit ScopedFrameAccess(D3D11NvDecoder_Impl& owner, DecodeOutputSlot& output) noexcept
	    : m_owner(owner)
	    , m_output(output)
	{
		// 프레임 접근 상태를 보존할 출력 슬롯을 빌린다.
	}

	~ScopedFrameAccess()
	{
		// 명시적 Close가 없었던 경로에서만 현재 스레드의 정리를 시도한다.
		(void)Close();
	}

	ScopedFrameAccess(const ScopedFrameAccess&) = delete;
	ScopedFrameAccess& operator=(const ScopedFrameAccess&) = delete;
	ScopedFrameAccess(ScopedFrameAccess&&) = delete;
	ScopedFrameAccess& operator=(ScopedFrameAccess&&) = delete;

	HRESULT Acquire(const CUVIDPARSERDISPINFO& displayInfo)
	{
		// 미정리 상태를 덮어쓰지 않고 입력 매핑과 공유 출력 접근권을 확보한다.
		if (m_videoLockHeld || m_owner.m_videoContextUnlockFailed || m_output.m_surface != 0 || m_output.m_cudaMapped ||
		    m_output.m_gpuWorkPending || m_output.m_decodedFrame != 0 || m_output.m_keyedMutexHeld)
		{
			m_owner.CheckHResult(E_UNEXPECTED, "ScopedFrameAccess: pending access", NvDecErrorCode::DisplayFailed);

			return E_FAIL;
		}

		if (!m_owner.CheckCudaResult(
		        cuvidCtxLock(m_owner.m_videoContextLock, 0),
		        "cuvidCtxLock",
		        NvDecErrorCode::DisplayFailed))
		{
			return E_FAIL;
		}
		m_videoLockHeld = true;

		CUVIDPROCPARAMS parameters = {};
		parameters.progressive_frame = displayInfo.progressive_frame;
		parameters.top_field_first = displayInfo.top_field_first;
		parameters.second_field = displayInfo.repeat_first_field;
		parameters.output_stream = m_owner.m_cudaStream;

		CUdeviceptr decodedFrame = 0;
		if (!m_owner.CheckCudaResult(
		        cuvidMapVideoFrame(
		            m_owner.m_decoderHandle,
		            displayInfo.picture_index,
		            &decodedFrame,
		            &m_pitch,
		            &parameters),
		        "cuvidMapVideoFrame",
		        NvDecErrorCode::DisplayFailed))
		{
			return E_FAIL;
		}
		m_output.m_decodedFrame = decodedFrame;
		m_output.m_gpuWorkPending = true;

		if (!m_output.m_keyedMutex)
		{
			return S_OK;
		}

		// 공유 텍스처 접근권은 D3D11 게이트 밖에서 기다린다.
		const HRESULT result = m_output.m_keyedMutex->AcquireSync(0, 8);
		if (result == WAIT_TIMEOUT)
		{
			return S_FALSE;
		}
		if (result != S_OK)
		{
			m_owner.CheckHResult(FAILED(result) ? result : E_FAIL, "AcquireSync", NvDecErrorCode::DisplayFailed);

			return E_FAIL;
		}
		m_output.m_keyedMutexHeld = true;

		return S_OK;
	}

	bool Close()
	{
		// GPU 접근은 성공한 항목만 반납하고 스레드 소유 잠금은 이 호출에서 해제한다.
		if (!m_videoLockHeld)
		{
			return true;
		}

		const bool released = m_owner.FinishFrameAccess(m_output);
		m_pitch = 0;
		m_videoLockHeld = false;
		const bool unlocked = m_owner.UnlockVideoContext();

		return released && unlocked;
	}

	CUdeviceptr GetFrame() const noexcept
	{
		// 반납 전까지 슬롯에 보존하는 NVDEC 입력 주소를 빌려준다.
		return m_output.m_decodedFrame;
	}

	std::size_t GetPitch() const noexcept
	{
		// 이번 입력 매핑에서 받은 행 간격을 반환한다.
		return m_pitch;
	}

private:
	D3D11NvDecoder_Impl& m_owner;
	DecodeOutputSlot& m_output;
	unsigned int m_pitch = 0; // SDK의 매핑 출력 인자 타입
	bool m_videoLockHeld = false; // 현재 스레드에서만 해제할 NVDEC 잠금
};

D3D11NvDecoder_Impl::D3D11NvDecoder_Impl() = default;

D3D11NvDecoder_Impl::~D3D11NvDecoder_Impl() = default;

bool D3D11NvDecoder_Impl::Initialize(
    ID3D11Device* device,
    const NvDecConfig& config,
    ID3D11ImmediateContextGate* contextGate)
{
	// 설정을 검사하고 디바이스 참조, CUDA 자원과 입력 큐를 준비한다.
	if (m_sessionStarted)
	{
		return false;
	}

	ClearError();

	if (!device)
	{
		return CheckHResult(E_POINTER, "Initialize: device");
	}

	// 슬롯이 1 개면 앱이 프레임을 들고 있는 동안 쓸 슬롯이 없어
	// 모든 프레임이 버려진다. 최소 2 를 요구한다.
	if (config.outputSlotCount < kMinOutputSlotCount || config.outputSlotCount > kMaxOutputSlotCount ||
	    !std::has_single_bit(config.outputSlotCount))
	{
		return CheckHResult(E_INVALIDARG, "Initialize: outputSlotCount");
	}

	if (config.sharedOutputKeyedMutex && !config.sharedOutputTextureMode)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: shared output flags");
	}

	if (config.maxDecodeSurfaces == 0)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: maxDecodeSurfaces");
	}

	if (config.inputQueueDepth == 0)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: inputQueueDepth");
	}

	if (config.maxPacketSize == 0 || config.maxPacketSize > (std::numeric_limits<std::uint32_t>::max)())
	{
		return CheckHResult(E_INVALIDARG, "Initialize: maxPacketSize");
	}

	if (config.initialPacketCapacity == 0 || config.initialPacketCapacity > config.maxPacketSize)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: initialPacketCapacity");
	}

	if (config.inputQueueDepth > (std::numeric_limits<std::size_t>::max)() / config.maxPacketSize)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: input queue allocation size");
	}

	// 기존 디바이스와 같은 포인터를 받아도 Destroy 동안 참조를 유지한다.
	Microsoft::WRL::ComPtr<ID3D11Device> retainedDevice = device;

	if (!Destroy())
	{
		return false;
	}

	ClearError();

	m_device = std::move(retainedDevice);
	m_contextGate = contextGate;

	m_config = config;
	m_outputSlotCount = config.outputSlotCount;

	m_writeSequence = 0;
	m_readSequence = 0;
	m_faulted.store(false);

	// CUDA 컨텍스트와 NVDEC 처리에 필요한 자원을 준비한다.
	if (!CreateCudaResources())
	{
		CheckHResult(E_FAIL, "CreateCudaResources");
		Destroy();

		return false;
	}

	// 유입 큐. 소비자가 디코드 스레드 하나뿐이라 여기서 만들어 소유한다.
	if (!CreateInputQueue(config.inputQueueDepth, config.initialPacketCapacity, config.maxPacketSize))
	{
		CheckHResult(E_FAIL, "CreateInputQueue");
		Destroy();

		return false;
	}

	return true;
}

bool D3D11NvDecoder_Impl::Destroy()
{
	// 세션 작업과 프레임 반납을 기다린 뒤 디코더 자원을 해제하고 세션을 정리한다.
	// 워커도 처리 잠금을 사용하므로 잠금을 얻기 전에 세션을 중지한다.
	StopDecodeThread();

	std::lock_guard<std::mutex> processingLock(m_processingMutex);

	// 종료 실패 후에는 세션 사용을 재개하거나 콜백을 변경하지 않는다.
	m_faulted.store(true);
	m_sessionStarted = true;
	m_inputQueue.reset();

	WaitForFrameReturns();

	// 이후 GPU 정리가 실패해도 이전 연결의 userData를 보관하지 않는다.
	m_frameCallback = nullptr;
	m_frameCallbackUserData = nullptr;
	m_errorCallback = nullptr;
	m_errorCallbackUserData = nullptr;

	if (m_videoContextUnlockFailed)
	{
		return false;
	}

	if (m_parserHandle)
	{
		if (!CheckCudaResult(cuvidDestroyVideoParser(m_parserHandle), "cuvidDestroyVideoParser"))
		{
			return false;
		}
		m_parserHandle = nullptr;
	}

	if (!DestroyCudaResources())
	{
		return false;
	}

	ResetSessionState();

	return true;
}

bool D3D11NvDecoder_Impl::Shutdown()
{
	// 최종 GPU 정리 실패로 Impl이 보존되더라도 워커는 남기지 않는다.
	m_decodeThread.reset();

	return Destroy();
}

bool D3D11NvDecoder_Impl::StartDecodeThread()
{
	// 최초 비동기 시작 시에만 워커를 생성하고 현재 세션의 큐를 연결한다.
	if (IsFaulted() || m_sessionStarted)
	{
		return false;
	}

	if (!m_inputQueue || !m_parserHandle)
	{
		return CheckHResult(E_UNEXPECTED, "StartDecodeThread: initialization");
	}

	m_sessionStarted = true;

	try
	{
		// 디코더 스레드를 1번만 생성하고 재사용한다.
		if (!m_decodeThread)
		{
			m_decodeThread = std::make_unique<DecodeThread>(*this);
		}

		if (m_decodeThread->StartSession(*m_inputQueue))
		{
			return true;
		}

		EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_UNEXPECTED, "StartSession");
	}
	catch (const std::bad_alloc&)
	{
		EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_OUTOFMEMORY, "Create DecodeThread");
	}
	catch (const std::system_error&)
	{
		EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_FAIL, "Create DecodeThread");
	}

	DispatchPendingErrorNotifications();

	return false;
}

void D3D11NvDecoder_Impl::StopDecodeThread()
{
	// 워커 스레드를 유지하고 현재 큐와 콜백 사용이 끝날 때까지 기다린다.
	if (m_decodeThread)
	{
		m_decodeThread->StopSession();
	}
}

NvDecEnqueueResult D3D11NvDecoder_Impl::EnqueuePacket(const NvDecPacket& packet)
{
	// Destroy도 오류 플래그를 설정하므로 세션이 해제됐는지 먼저 확인한다.
	if (!m_inputQueue)
	{
		return NvDecEnqueueResult::NotRunning;
	}

	if (IsFaulted())
	{
		return NvDecEnqueueResult::DecoderFaulted;
	}

	return m_inputQueue->EnqueuePacket(packet);
}

void D3D11NvDecoder_Impl::SetFrameCallback(D3D11NvDecoder::FrameCallback callback, void* userData)
{
	// 세션 시작 전에 출력 프레임 콜백과 사용자 데이터를 등록한다.
	if (m_sessionStarted)
	{
		return;
	}

	m_frameCallback = callback;
	m_frameCallbackUserData = userData;
}

void D3D11NvDecoder_Impl::SetErrorCallback(ErrorCallback callback, void* userData)
{
	// 세션 시작 전에 오류 콜백과 사용자 데이터를 등록한다.
	if (m_sessionStarted)
	{
		return;
	}

	m_errorCallback = callback;
	m_errorCallbackUserData = userData;
}

bool D3D11NvDecoder_Impl::Parse(
    const std::uint8_t* data,
    std::uint32_t size,
    std::uint64_t timestamp,
    bool endOfPicture,
    bool endOfStream,
    bool discontinuity)
{
	// NVDEC 콜백까지 직렬화하고 사용자 통지는 잠금 밖에서 전달한다.
	std::unique_lock<std::mutex> processingLock(m_processingMutex);

	// 압축 패킷을 파서에 전달한다. 처리 실패 후에는 재초기화가 필요하다.
	if (!m_parserHandle || (!data && size > 0))
	{
		return false;
	}

	if (IsFaulted())
	{
		processingLock.unlock();
		DispatchPendingErrorNotifications();

		return false;
	}

	// 직접 Parse하는 세션도 첫 입력부터 콜백 구성을 고정한다.
	if (!m_sessionStarted)
	{
		m_sessionStarted = true;
	}

	CUVIDSOURCEDATAPACKET packet = {};
	packet.payload = data;
	packet.payload_size = size;
	packet.timestamp = static_cast<CUvideotimestamp>(timestamp);
	packet.flags = CUVID_PKT_TIMESTAMP;

	if (endOfPicture)
	{
		packet.flags |= CUVID_PKT_ENDOFPICTURE;
	}

	if (endOfStream)
	{
		packet.flags |= CUVID_PKT_ENDOFSTREAM;
	}

	if (discontinuity)
	{
		packet.flags |= CUVID_PKT_DISCONTINUITY;
	}

	// 디코딩 요청, 결과는 콜백으로 수신된다.
	if (!CheckCudaResult(
	        cuvidParseVideoData(m_parserHandle, &packet),
	        "cuvidParseVideoData",
	        NvDecErrorCode::ParseFailed))
	{
		// 파서 콜백이 먼저 오류 상태를 설정했다면 중복 통지하지 않는다.
		EnterFaultedState(NvDecErrorCode::ParseFailed);
	}

	const bool succeeded = !IsFaulted();
	processingLock.unlock();

	DispatchPendingErrorNotifications();

	return succeeded;
}

D3D11NvDecoder_Impl::Frame* D3D11NvDecoder_Impl::AcquireFrame()
{
	// 디코딩과 GPU 변환이 완료된 출력 프레임 한 장을 꺼내고,
	// 소비자가 사용하는 동안 덮어쓰지 못하도록 참조를 확보한다.
	std::unique_lock<std::mutex> processingLock(m_processingMutex);
	if (IsFaulted() || m_outputSlotCount == 0 || m_readSequence == m_writeSequence)
	{
		return nullptr;
	}

	// 소비자가 느리거나 기타 이유로 너무 밀린 경우
	// 최신 프레임을 선택하고 그 중간의 프레임은 스킵하도록 한다.
	// 오래된 화면을 보여주지 않고 최신 화면을 보여주기 위해 추가.
	bool skippedOutput = false;
	const std::uint64_t lag = m_writeSequence - m_readSequence;
	const std::uint64_t maxLag = m_config.maxOutputLagFrames;

	if (maxLag != 0 && lag > maxLag)
	{
		m_readSequence = m_writeSequence - 1;
		skippedOutput = true;
	}

	// 최신 출력 슬롯의 프레임을 반환한다.
	const std::uint32_t slot = WrapRingIndex(m_readSequence, m_outputSlotCount);
	auto& output = m_outputSlots[slot];
	bool acquired = false;
	{
		std::lock_guard<std::mutex> frameLock(m_frameMutex);
		if (!output.m_retired && output.m_referenceCount == 0)
		{
			// 사용 중을 알리는 참조수를 증가
			output.m_referenceCount = 1;
			acquired = true;
		}
	}

	if (!acquired)
	{
		processingLock.unlock();
		EnterFaultedState(NvDecErrorCode::DisplayFailed, E_UNEXPECTED, "AcquireFrame: referenced slot");
		DispatchPendingErrorNotifications();

		return nullptr;
	}

	++m_readSequence;

	// 디코딩이 끝난 프레임 반환
	Frame* frame = &output.m_frame;
	processingLock.unlock();

	if (skippedOutput)
	{
		InvokeErrorCallback(NvDecErrorCode::OutputNotConsumed);
	}

	return frame;
}

void D3D11NvDecoder_Impl::ReleaseFrame(const Frame* frame, bool retire)
{
	// 프레임을 반납하고 해당 출력 슬롯을 초기화한다.
	if (!frame)
	{
		return;
	}

	HRESULT failure = E_INVALIDARG;
	const char* operation = "ReleaseFrame: foreign frame";
	bool returned = false;
	bool becameFree = false;
	{
		std::lock_guard<std::mutex> frameLock(m_frameMutex);
		for (auto& output : m_outputSlots)
		{
			// 반납되는 프레임과 일치하는 슬롯을 찾는다.
			if (&output.m_frame != frame)
			{
				continue;
			}

			// 슬롯을 찾은 후 참조수와 poolGeneration 검증한다.
			if (output.m_referenceCount == 0)
			{
				failure = E_UNEXPECTED;
				operation = "ReleaseFrame: already released";

				break;
			}

			if (output.m_frame.poolGeneration != m_outputPoolGeneration)
			{
				failure = E_UNEXPECTED;
				operation = "ReleaseFrame: generation";

				break;
			}

			// 해당 슬롯에 대한 참조수를 하나 내린다.
			// 콜백의 임시 참조가 뒤늦게 반납되어도 격리 상태를 유지한다.
			output.m_retired |= retire;
			--output.m_referenceCount;
			returned = true;
			becameFree = output.m_referenceCount == 0;

			break;
		}
	}

	if (!returned)
	{
		CheckHResult(failure, operation);

		return;
	}

	if (becameFree)
	{
		m_framesReturned.notify_all();
	}
}

bool D3D11NvDecoder_Impl::RetainFrame(const Frame& frame)
{
	// 이미 획득한 출력 프레임의 참조 수를 하나 늘려, 더 오래 사용할 수 있게 한다.
	// 렌더 스레드에서 나중에 출력에 사용하려면 콜백 반환 전에 호출하여 참조를 확보해야 한다.
	std::lock_guard<std::mutex> frameLock(m_frameMutex);

	for (auto& output : m_outputSlots)
	{
		// 일치하는 출력 슬롯을 찾는다.
		if (&output.m_frame != &frame)
		{
			continue;
		}

		// 해당 슬롯의 상태 검증
		if (output.m_retired || output.m_referenceCount == 0 ||
		    output.m_frame.poolGeneration != m_outputPoolGeneration ||
		    output.m_referenceCount == (std::numeric_limits<std::uint32_t>::max)())
		{
			return false;
		}

		// 참조수를 하나 증가시켜서 사용 중임을 알린다.
		++output.m_referenceCount;

		return true;
	}

	return false;
}

bool D3D11NvDecoder_Impl::GetSharedOutputPool(D3D11NvDecoder::SharedOutputPool& pool) const
{
	// 공유 출력 자원의 준비 상태를 검사하고 핸들과 풀 세대를 빌려준다.

	std::lock_guard<std::mutex> processingLock(m_processingMutex);

	pool = {}; // 이전 호출의 슬롯 수, 세대 번호, 핸들이 결과에 남지 않도록 초기화한다.

	// 현재 풀 등록 경로는 keyed mutex를 사용하는 공유 출력 모드에서만 제공한다.
	// 출력 슬롯은 스트림 포맷을 확인한 뒤 생성되므로 초기화 직후에는 없을 수 있다.
	if (IsFaulted() || !m_config.sharedOutputTextureMode || !m_config.sharedOutputKeyedMutex || !m_outputSlotCount)
	{
		return false;
	}

	for (std::uint32_t i = 0; i < m_outputSlotCount; ++i)
	{
		// 모든 슬롯의 핸들이 준비돼 있어야 풀 전체를 소비자에게 등록할 수 있다.
		// 실패 시 false를 반환하므로 호출자는 부분적으로 채워진 결과를 사용하면 안 된다.
		const auto& output = m_outputSlots[i];

		if (!output.m_bgraTexture || !output.m_keyedMutex || !output.m_cudaResource || !output.m_frame.texture ||
		    !output.m_frame.sharedHandle || output.m_frame.poolGeneration != m_outputPoolGeneration)
		{
			return false;
		}

		// 핸들 값만 빌려준다. 소비자는 자신의 디바이스에서 열어 텍스처 참조를 확보한다.
		pool.handles[i] = output.m_frame.sharedHandle;
	}

	// 유효한 핸들 개수와 풀 세대를 전달한다. 세대가 바뀌면 소비자는 풀을 다시 등록해야 한다.
	pool.count = m_outputSlotCount;
	pool.generation = m_outputPoolGeneration;

	return true;
}

bool D3D11NvDecoder_Impl::IsFaulted() const noexcept
{
	// 세션이 오류 상태로 전환되었는지 확인한다.
	return m_faulted.load();
}

NvDecErrorCode D3D11NvDecoder_Impl::GetLastError() const
{
	// 잠금으로 보호된 최초 오류의 분류를 조회한다.
	std::lock_guard<std::mutex> lock(m_errorMutex);

	return m_lastErrorInfo.code;
}

NvDecErrorInfo D3D11NvDecoder_Impl::GetLastErrorInfo() const
{
	// 잠금으로 보호된 최초 오류의 상세 정보를 복사해 반환한다.
	std::lock_guard<std::mutex> lock(m_errorMutex);

	return m_lastErrorInfo;
}

bool D3D11NvDecoder_Impl::CreateCudaResources()
{
	// 컨텍스트 확보 후 잠금, 스트림, 파서를 순서대로 준비한다.
	if (!CreateCudaContext())
	{
		return false;
	}

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return false;
	}

	if (!CheckCudaResult(cuvidCtxLockCreate(&m_videoContextLock, m_cudaContext), "cuvidCtxLockCreate"))
	{
		return false;
	}

	if (!CheckCudaResult(cuStreamCreate(&m_cudaStream, CU_STREAM_NON_BLOCKING), "cuStreamCreate"))
	{
		return false;
	}

	if (!CreateParser())
	{
		return false;
	}

	return cudaContext.Close();
}

bool D3D11NvDecoder_Impl::CreateCudaContext()
{
	// D3D11 디바이스와 같은 GPU의 primary context 참조를 확보한다.
	// Cuda Driver API 사용 전에 cuInit 호출 필수
	if (!CheckCudaResult(cuInit(0)))
	{
		return false;
	}

	Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
	Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;

	if (!CheckHResult(m_device.As(&dxgiDevice), "QueryInterface: IDXGIDevice"))
	{
		return false;
	}

	if (!CheckHResult(dxgiDevice->GetAdapter(adapter.GetAddressOf()), "GetAdapter"))
	{
		return false;
	}

	if (!CheckCudaResult(cuD3D11GetDevice(&m_cudaDevice, adapter.Get()), "cuD3D11GetDevice"))
	{
		return false;
	}

	// 같은 GPU의 primary context를 유지한다.
	if (!CheckCudaResult(cuDevicePrimaryCtxRetain(&m_cudaContext, m_cudaDevice)))
	{
		return false;
	}

	return true;
}

bool D3D11NvDecoder_Impl::CreateParser()
{
	// H.264 저지연 파서와 콜백을 구성한다.
	CUVIDPARSERPARAMS parserParameters = {};
	parserParameters.CodecType = cudaVideoCodec_H264;
	parserParameters.ulMaxNumDecodeSurfaces = m_config.maxDecodeSurfaces;
	parserParameters.ulMaxDisplayDelay = 0;
	parserParameters.pUserData = this;
	parserParameters.pfnSequenceCallback = VideoSequenceCallback;
	parserParameters.pfnDecodePicture = PictureDecodeCallback;
	parserParameters.pfnDisplayPicture = PictureDisplayCallback;

	if (!CheckCudaResult(cuvidCreateVideoParser(&m_parserHandle, &parserParameters)))
	{
		return false;
	}

	return true;
}

bool D3D11NvDecoder_Impl::CreateInputQueue(
    std::size_t depth,
    std::size_t initialPacketCapacity,
    std::size_t maxPacketSize)
{
	// 초기화에 성공한 큐만 멤버로 넘긴다.
	try
	{
		auto queue = std::make_unique<DecodePacketQueue>();
		if (!queue->Initialize(depth, initialPacketCapacity, maxPacketSize))
		{
			return CheckHResult(E_FAIL, "Initialize DecodePacketQueue");
		}

		m_inputQueue = std::move(queue);

		return true;
	}
	catch (const std::bad_alloc&)
	{
		return CheckHResult(E_OUTOFMEMORY, "Create DecodePacketQueue");
	}
}

bool D3D11NvDecoder_Impl::CreateOutputResources()
{
	// 출력 풀을 다시 만들고 모든 슬롯이 준비되면 새 풀 세대를 설정한다.
	// 호출자는 처리 직렬화, 이전 GPU 완료와 CUDA 컨텍스트 활성화를 보장한다.
	if (!m_device || m_outputSlotCount == 0 || m_outputSlotCount > kMaxOutputSlotCount ||
	    m_videoFormatDesc.m_outputWidth == 0 || m_videoFormatDesc.m_outputHeight == 0)
	{
		return CheckHResult(E_UNEXPECTED, "CreateOutputResources: state", NvDecErrorCode::DisplayFailed);
	}

	if (!DestroyOutputResources())
	{
		return false;
	}

	for (std::uint32_t index = 0; index < m_outputSlotCount; ++index)
	{
		if (!CreateOutputResource(m_outputSlots[index]))
		{
			// 최초 오류를 보존하며 남은 자원은 종료 시 재시도한다.
			(void)DestroyOutputResources();

			return false;
		}
	}

	// 전체 자원 준비에 성공한 뒤 새 풀을 게시한다.
	++m_outputPoolGeneration;

	for (std::uint32_t index = 0; index < m_outputSlotCount; ++index)
	{
		auto& output = m_outputSlots[index];
		output.m_frame.texture = output.m_bgraTexture.Get();
		output.m_frame.timestamp = 0;
		output.m_frame.slot = index;
		output.m_frame.poolGeneration = m_outputPoolGeneration;
	}

	return true;
}

bool D3D11NvDecoder_Impl::CreateOutputResource(DecodeOutputSlot& output)
{
	// 출력 슬롯 하나의 BGRA 텍스처와 CUDA interop 등록을 준비한다.
	// 호출자는 CUDA 컨텍스트를 활성화한다. 부분 실패 정리는 풀 생성자가 담당한다.
	// 설정에 따라 일반 출력 또는 공유 출력 텍스처를 생성한다.
	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = m_videoFormatDesc.m_outputWidth;
	desc.Height = m_videoFormatDesc.m_outputHeight;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	desc.MiscFlags =
	    m_config.sharedOutputTextureMode
	        ? (m_config.sharedOutputKeyedMutex ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED)
	        : 0;

	// CreateTexture2D 는 디바이스 호출이라 스레드 세이프하다.
	HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, output.m_bgraTexture.ReleaseAndGetAddressOf());
	if (!CheckHResult(hr, "CreateTexture2D", NvDecErrorCode::DisplayFailed))
	{
		return false;
	}

	if (m_config.sharedOutputTextureMode)
	{
		Microsoft::WRL::ComPtr<IDXGIResource> dxgiResource;

		hr = output.m_bgraTexture.As(&dxgiResource);
		if (!CheckHResult(
		        FAILED(hr) ? hr : (dxgiResource ? S_OK : E_POINTER),
		        "QueryInterface: IDXGIResource",
		        NvDecErrorCode::DisplayFailed))
		{
			return false;
		}

		hr = dxgiResource->GetSharedHandle(&output.m_frame.sharedHandle);
		if (!CheckHResult(
		        FAILED(hr) ? hr : (output.m_frame.sharedHandle ? S_OK : E_HANDLE),
		        "GetSharedHandle",
		        NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
	}

	if (m_config.sharedOutputKeyedMutex)
	{
		hr = output.m_bgraTexture.As(&output.m_keyedMutex);
		if (!CheckHResult(hr, "QueryInterface: IDXGIKeyedMutex", NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
	}

	// CUDA interop 등록은 D3D11 리소스를 만진다. 게이트 안에서 처리한다.
	// 부분 실패 정리는 이 메서드가 반환된 뒤 풀 생성자가 수행한다.
	// CUDA kernel 에서 텍스처를 직접 수정하기 위한 리소스 등록.
	bool registered = false;
	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		registered = CheckCudaResult(
		    cuGraphicsD3D11RegisterResource(
		        &output.m_cudaResource,
		        output.m_bgraTexture.Get(),
		        CU_GRAPHICS_REGISTER_FLAGS_SURFACE_LDST),
		    "cuGraphicsD3D11RegisterResource");
	}

	return registered;
}

std::int32_t CUDAAPI D3D11NvDecoder_Impl::VideoSequenceCallback(void* userData, CUVIDEOFORMAT* format)
{
	// 시퀀스 처리 실패를 세션 오류와 파서 실패로 전달한다.
	auto* decoder = static_cast<D3D11NvDecoder_Impl*>(userData);

	if (!decoder || decoder->IsFaulted())
	{
		return kSequenceFailed;
	}

	const std::int32_t result = decoder->OnVideoSequence(format);

	if (result <= kSequenceFailed)
	{
		// 재설정 과정에서 이미 기록한 오류 상태는 유지된다.
		decoder->EnterFaultedState(NvDecErrorCode::DecodeFailed);

		return kSequenceFailed;
	}

	return result;
}

std::int32_t CUDAAPI D3D11NvDecoder_Impl::PictureDecodeCallback(void* userData, CUVIDPICPARAMS* pictureParams)
{
	// 내부 음수 반환도 SDK에는 실패 값 0으로 전달한다.
	auto* decoder = static_cast<D3D11NvDecoder_Impl*>(userData);

	if (!decoder || decoder->IsFaulted())
	{
		return 0;
	}

	if (decoder->OnPictureDecode(pictureParams) <= 0)
	{
		decoder->EnterFaultedState(NvDecErrorCode::DecodeFailed);

		return 0;
	}

	return 1;
}

std::int32_t CUDAAPI D3D11NvDecoder_Impl::PictureDisplayCallback(void* userData, CUVIDPARSERDISPINFO* displayInfo)
{
	// 출력 처리를 호출하고 실패하면 세션 오류 상태와 지연 통지를 설정한다.
	auto* decoder = static_cast<D3D11NvDecoder_Impl*>(userData);

	if (!decoder || decoder->IsFaulted())
	{
		return 0;
	}

	if (decoder->OnPictureDisplay(displayInfo) <= 0)
	{
		decoder->EnterFaultedState(NvDecErrorCode::DisplayFailed);

		return 0;
	}

	return 1;
}

std::int32_t D3D11NvDecoder_Impl::OnVideoSequence(CUVIDEOFORMAT* format)
{
	// 포맷과 GPU 지원 범위를 확인한 뒤 최초 생성 또는 재설정을 선택한다.
	if (!format)
	{
		CheckHResult(E_POINTER, "OnVideoSequence: format", NvDecErrorCode::DecodeFailed);

		return kSequenceFailed;
	}

	if (!ValidateVideoFormat(*format))
	{
		return kSequenceFailed;
	}

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive() || !CheckDecoderCapabilities(*format))
	{
		return kSequenceFailed;
	}

	std::int32_t result = kSequenceFailed;
	if (m_decoderHandle)
	{
		result = ReconfigureForVideoFormat(*format);

		if (result == kSequenceFailed)
		{
			EnterFaultedState(NvDecErrorCode::ReconfigureFailed);

			return kSequenceFailed;
		}
	}
	else
	{
		if (!CreateDecoder(*format))
		{
			return kSequenceFailed;
		}

		result = static_cast<std::int32_t>(m_videoFormatDesc.m_decodeSurfaceCount);
	}

	return cudaContext.Close() ? result : kSequenceFailed;
}

bool D3D11NvDecoder_Impl::ValidateVideoFormat(const CUVIDEOFORMAT& format)
{
	// 변환 커널의 지원 포맷과 표시 영역을 검사한다.
	const NvDecErrorCode errorCode = m_decoderHandle ? NvDecErrorCode::ReconfigureFailed : NvDecErrorCode::DecodeFailed;

	// 현재 변환 커널이 처리하는 입력 범위만 허용한다.
	const bool supportedFormat =
	    format.codec == cudaVideoCodec_H264 && format.chroma_format == cudaVideoChromaFormat_420 &&
	    format.bit_depth_luma_minus8 == 0 && format.bit_depth_chroma_minus8 == 0 && format.progressive_sequence != 0;

	if (!supportedFormat)
	{
		return CheckHResult(E_INVALIDARG, "ValidateVideoFormat: unsupported format", errorCode);
	}

	// 표시 영역이 실제 영상 영역 안에 있는지 확인한다.
	const auto& display = format.display_area;

	if (format.coded_width == 0 || format.coded_height == 0 || display.left < 0 || display.top < 0 ||
	    display.right <= display.left || display.bottom <= display.top ||
	    static_cast<std::uint32_t>(display.right) > format.coded_width ||
	    static_cast<std::uint32_t>(display.bottom) > format.coded_height)
	{
		return CheckHResult(E_INVALIDARG, "ValidateVideoFormat: display area", errorCode);
	}

	// 현재 NV12 처리 범위는 짝수 크기와 짝수 크롭 시작 좌표로 제한한다.
	const auto displayWidth = display.right - display.left;
	const auto displayHeight = display.bottom - display.top;

	if ((display.left % 2) != 0 || (display.top % 2) != 0 || (displayWidth % 2) != 0 || (displayHeight % 2) != 0)
	{
		return CheckHResult(E_INVALIDARG, "ValidateVideoFormat: NV12 alignment", errorCode);
	}

	if (display.right > (std::numeric_limits<short>::max)() || display.bottom > (std::numeric_limits<short>::max)())
	{
		return CheckHResult(E_INVALIDARG, "ValidateVideoFormat: display coordinate range", errorCode);
	}

	const std::int32_t decodeSurfaceCount = format.min_num_decode_surfaces;
	if (decodeSurfaceCount <= 0 || static_cast<std::uint32_t>(decodeSurfaceCount) > m_config.maxDecodeSurfaces)
	{
		return CheckHResult(E_INVALIDARG, "ValidateVideoFormat: decode surface count", errorCode);
	}

	return true;
}

bool D3D11NvDecoder_Impl::CheckDecoderCapabilities(const CUVIDEOFORMAT& format)
{
	// GPU가 입력 포맷, 해상도와 NV12 출력을 지원하는지 검사한다.
	// 호출자는 CUDA 컨텍스트를 활성화한다.
	const NvDecErrorCode errorCode = m_decoderHandle ? NvDecErrorCode::ReconfigureFailed : NvDecErrorCode::DecodeFailed;

	CUVIDDECODECAPS capabilities = {};
	capabilities.eCodecType = format.codec;
	capabilities.eChromaFormat = format.chroma_format;
	capabilities.nBitDepthMinus8 = format.bit_depth_luma_minus8;

	if (!CheckCudaResult(cuvidGetDecoderCaps(&capabilities), "cuvidGetDecoderCaps", errorCode))
	{
		return false;
	}

	if (!capabilities.bIsSupported)
	{
		return CheckHResult(E_INVALIDARG, "CheckDecoderCapabilities: codec", errorCode);
	}

	const std::uint32_t outputBit = 1U << static_cast<std::uint32_t>(cudaVideoSurfaceFormat_NV12);
	if ((capabilities.nOutputFormatMask & outputBit) == 0)
	{
		return CheckHResult(E_INVALIDARG, "CheckDecoderCapabilities: NV12 output", errorCode);
	}

	if (format.coded_width < capabilities.nMinWidth || format.coded_height < capabilities.nMinHeight ||
	    format.coded_width > capabilities.nMaxWidth || format.coded_height > capabilities.nMaxHeight)
	{
		return CheckHResult(E_INVALIDARG, "CheckDecoderCapabilities: dimensions", errorCode);
	}

	// 끝부분의 불완전한 블록을 포함하고 곱셈은 64비트로 수행한다.
	const std::uint64_t blocksWide = (static_cast<std::uint64_t>(format.coded_width) + 15U) / 16U;
	const std::uint64_t blocksHigh = (static_cast<std::uint64_t>(format.coded_height) + 15U) / 16U;
	if (blocksWide * blocksHigh > capabilities.nMaxMBCount)
	{
		return CheckHResult(E_INVALIDARG, "CheckDecoderCapabilities: macroblock count", errorCode);
	}

	return true;
}

bool D3D11NvDecoder_Impl::CreateDecoder(const CUVIDEOFORMAT& format)
{
	// 검증된 포맷으로 디코더와 출력 풀을 처음 생성한다.
	const VideoFormatDesc videoFormatDesc = {
	    .m_codedWidth = format.coded_width,
	    .m_codedHeight = format.coded_height,
	    .m_maxCodedWidth = format.coded_width,
	    .m_maxCodedHeight = format.coded_height,
	    .m_outputWidth = static_cast<std::uint32_t>(format.display_area.right - format.display_area.left),
	    .m_outputHeight = static_cast<std::uint32_t>(format.display_area.bottom - format.display_area.top),
	    .m_decodeSurfaceCount = static_cast<std::uint32_t>(format.min_num_decode_surfaces),
	};

	// Decoder 생성을 위한 파라메터 설정
	CUVIDDECODECREATEINFO decodeCreateInfo = {};
	decodeCreateInfo.CodecType = cudaVideoCodec_H264;
	decodeCreateInfo.ulWidth = videoFormatDesc.m_codedWidth;
	decodeCreateInfo.ulHeight = videoFormatDesc.m_codedHeight;
	decodeCreateInfo.ulMaxWidth = videoFormatDesc.m_maxCodedWidth;
	decodeCreateInfo.ulMaxHeight = videoFormatDesc.m_maxCodedHeight;
	decodeCreateInfo.ulNumDecodeSurfaces = videoFormatDesc.m_decodeSurfaceCount;
	decodeCreateInfo.ChromaFormat = cudaVideoChromaFormat_420;
	decodeCreateInfo.bitDepthMinus8 = 0;
	decodeCreateInfo.OutputFormat = cudaVideoSurfaceFormat_NV12;
	decodeCreateInfo.DeinterlaceMode = cudaVideoDeinterlaceMode_Weave;
	decodeCreateInfo.ulNumOutputSurfaces = 2;
	decodeCreateInfo.display_area.left = static_cast<short>(format.display_area.left);
	decodeCreateInfo.display_area.top = static_cast<short>(format.display_area.top);
	decodeCreateInfo.display_area.right = static_cast<short>(format.display_area.right);
	decodeCreateInfo.display_area.bottom = static_cast<short>(format.display_area.bottom);
	decodeCreateInfo.ulTargetWidth = videoFormatDesc.m_outputWidth;
	decodeCreateInfo.ulTargetHeight = videoFormatDesc.m_outputHeight;
	decodeCreateInfo.vidLock = m_videoContextLock;
	decodeCreateInfo.ulCreationFlags = cudaVideoCreate_PreferCUVID;

	// NVDEC Decoder 생성
	if (!CheckCudaResult(
	        cuvidCreateDecoder(&m_decoderHandle, &decodeCreateInfo),
	        "cuvidCreateDecoder",
	        NvDecErrorCode::DecodeFailed))
	{
		m_videoFormatDesc = {};
		m_currentVideoFormat = {};

		return false;
	}

	m_videoFormatDesc = videoFormatDesc;

	// 출력 자원을 준비한다.
	// 디코딩 입력의 실제 해상도, 포맷을 스트림에서 읽어와야 출력 슬롯을 생성할 수 있으므로
	// 첫 비트스틤 입력에서 처음 1회 생성하도록 한다.
	if (!CreateOutputResources())
	{
		// 부분 생성 자원은 오류 상태 전환 후 Destroy에서 정리한다.
		return false;
	}

	m_writeSequence = 0;
	m_readSequence = 0;

	m_currentVideoFormat = format;

	return true;
}

std::int32_t D3D11NvDecoder_Impl::ReconfigureForVideoFormat(const CUVIDEOFORMAT& format)
{
	// 영상 변경이 허용 범위인지 확인하고 필요한 디코더 설정과 출력 풀을 갱신한다.
	// 호출자는 포맷 검증, 처리 잠금과 CUDA 컨텍스트 활성화를 보장한다.
	if (!m_decoderHandle)
	{
		CheckHResult(E_UNEXPECTED, "ReconfigureForVideoFormat: decoder", NvDecErrorCode::ReconfigureFailed);

		return kSequenceFailed;
	}

	if (format.codec != m_currentVideoFormat.codec || format.chroma_format != m_currentVideoFormat.chroma_format ||
	    format.bit_depth_luma_minus8 != m_currentVideoFormat.bit_depth_luma_minus8 ||
	    format.bit_depth_chroma_minus8 != m_currentVideoFormat.bit_depth_chroma_minus8)
	{
		CheckHResult(E_INVALIDARG, "ReconfigureForVideoFormat: incompatible format", NvDecErrorCode::ReconfigureFailed);

		return kSequenceFailed;
	}

	if (format.coded_width > m_videoFormatDesc.m_maxCodedWidth ||
	    format.coded_height > m_videoFormatDesc.m_maxCodedHeight)
	{
		CheckHResult(E_INVALIDARG, "Reconfigure: exceeds decoder capacity", NvDecErrorCode::ReconfigureFailed);

		return kSequenceFailed;
	}

	const bool resolutionChanged = format.coded_width != m_currentVideoFormat.coded_width ||
	                               format.coded_height != m_currentVideoFormat.coded_height;

	const auto& previous = m_currentVideoFormat.display_area;
	const auto& next = format.display_area;
	const bool displayChanged = next.left != previous.left || next.top != previous.top ||
	                            next.right != previous.right || next.bottom != previous.bottom;
	const bool surfacesChanged = format.min_num_decode_surfaces > m_videoFormatDesc.m_decodeSurfaceCount;

	if (!resolutionChanged && !displayChanged && !surfacesChanged)
	{
		m_currentVideoFormat = format;

		return kKeepSurfaceCount;
	}

	if (!WaitForGpuWork() || !DestroyOutputResources())
	{
		return kSequenceFailed;
	}

	VideoFormatDesc updated = m_videoFormatDesc;
	updated.m_codedWidth = format.coded_width;
	updated.m_codedHeight = format.coded_height;
	updated.m_outputWidth = static_cast<std::uint32_t>(next.right - next.left);
	updated.m_outputHeight = static_cast<std::uint32_t>(next.bottom - next.top);

	if (surfacesChanged)
	{
		updated.m_decodeSurfaceCount = format.min_num_decode_surfaces;
	}

	CUVIDRECONFIGUREDECODERINFO parameters = {};
	parameters.ulWidth = updated.m_codedWidth;
	parameters.ulHeight = updated.m_codedHeight;
	parameters.ulTargetWidth = updated.m_outputWidth;
	parameters.ulTargetHeight = updated.m_outputHeight;
	parameters.ulNumDecodeSurfaces = updated.m_decodeSurfaceCount;
	parameters.display_area.left = static_cast<short>(next.left);
	parameters.display_area.top = static_cast<short>(next.top);
	parameters.display_area.right = static_cast<short>(next.right);
	parameters.display_area.bottom = static_cast<short>(next.bottom);

	if (!CheckCudaResult(
	        cuvidReconfigureDecoder(m_decoderHandle, &parameters),
	        "cuvidReconfigureDecoder",
	        NvDecErrorCode::ReconfigureFailed))
	{
		return kSequenceFailed;
	}

	m_videoFormatDesc = updated;

	if (!CreateOutputResources())
	{
		return kSequenceFailed;
	}

	m_currentVideoFormat = format;

	return static_cast<std::int32_t>(updated.m_decodeSurfaceCount);
}

std::int32_t D3D11NvDecoder_Impl::OnPictureDecode(CUVIDPICPARAMS* pictureParams)
{
	// 파서가 전달한 프레임 정보를 NVDEC에 제출해 디코딩을 요청한다.

	if (!m_decoderHandle || !pictureParams)
	{
		return 0;
	}

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return -1;
	}

	// 실제 NvDec 디코딩 요청
	const bool decoded = CheckCudaResult(
	    cuvidDecodePicture(m_decoderHandle, pictureParams),
	    "cuvidDecodePicture",
	    NvDecErrorCode::DecodeFailed);

	const bool restored = cudaContext.Close();

	return decoded && restored ? 1 : 0;
}

std::int32_t D3D11NvDecoder_Impl::OnPictureDisplay(CUVIDPARSERDISPINFO* displayInfo)
{
	// 출력 선택 → 입력 매핑 → surface 변환 → 접근 반납 → 게시 순서로 처리한다.
	if (!m_decoderHandle || !displayInfo || m_outputSlotCount == 0)
	{
		CheckHResult(E_UNEXPECTED, "OnPictureDisplay: state", NvDecErrorCode::DisplayFailed);

		return 0;
	}

	const std::uint64_t currentWrite = m_writeSequence;
	if (currentWrite - m_readSequence >= m_outputSlotCount)
	{
		m_readSequence = currentWrite - m_outputSlotCount + 1;
	}

	// 디코딩 결과를 저장할 슬롯 인덱스 계산
	const std::uint32_t slot = WrapRingIndex(currentWrite, m_outputSlotCount);
	if (IsSlotUnavailable(slot))
	{
		// 외부에서 사용 중이거나 격리한 슬롯은 덮어쓰지 않는다.
		DeferOutputUnavailable();

		return 1;
	}

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return 0;
	}

	// 비어 있는 슬롯 획득
	auto& output = m_outputSlots[slot];

	ScopedFrameAccess frameAccess(*this, output);

	// ContextLock, 리소스 매핑, KeyedMutex 확보 (Close() 로 소멸)
	const HRESULT acquired = frameAccess.Acquire(*displayInfo);
	bool succeeded = SUCCEEDED(acquired);

	if (acquired == S_OK)
	{
		// NVDEC 입력을 출력 텍스처에 직접 변환한다. 완료 확인은 Close에서 수행한다.
		succeeded = ConvertDecodedFrameToOutput(slot, frameAccess.GetFrame(), frameAccess.GetPitch());
	}

	// 입력과 접근권을 반납한 뒤 이전 CUDA 컨텍스트를 복원한다.
	const bool released = frameAccess.Close();
	const bool restored = cudaContext.Close();
	if (!succeeded || !released || !restored)
	{
		return 0;
	}

	if (acquired == S_FALSE)
	{
		// 공유 텍스처의 keyed mutex 획득 시간 초과
		DeferOutputUnavailable();

		return 1;
	}

	// GPU 완료와 모든 반납에 성공한 출력만 소비자에게 게시한다.
	output.m_frame.timestamp = displayInfo->timestamp;
	++m_writeSequence;

	return 1;
}

bool D3D11NvDecoder_Impl::ConvertDecodedFrameToOutput(
    std::uint32_t slot,
    CUdeviceptr decodedFrame,
    std::size_t sourcePitch)
{
	// 출력 텍스처를 매핑하고 surface 변환을 제출한다. 정리는 프레임 접근 범위가 담당한다.
	auto& output = m_outputSlots[slot];
	if (!decodedFrame || !output.m_cudaResource || !m_cudaStream || output.m_surface != 0 || output.m_cudaMapped ||
	    (output.m_keyedMutex && !output.m_keyedMutexHeld))
	{
		return CheckHResult(E_UNEXPECTED, "ConvertDecodedFrameToOutput: resources", NvDecErrorCode::DisplayFailed);
	}

	D3D11ImmediateContextGuard contextGuard(m_contextGate);
	if (!CheckCudaResult(
	        cuGraphicsMapResources(1, &output.m_cudaResource, m_cudaStream),
	        "cuGraphicsMapResources",
	        NvDecErrorCode::DisplayFailed))
	{
		return false;
	}
	output.m_cudaMapped = true;
	output.m_gpuWorkPending = true;

	CUarray destinationArray = nullptr;
	if (!CheckCudaResult(
	        cuGraphicsSubResourceGetMappedArray(&destinationArray, output.m_cudaResource, 0, 0),
	        "cuGraphicsSubResourceGetMappedArray",
	        NvDecErrorCode::DisplayFailed))
	{
		return false;
	}

	CUDA_RESOURCE_DESC resourceDesc = {};
	resourceDesc.resType = CU_RESOURCE_TYPE_ARRAY;
	resourceDesc.res.array.hArray = destinationArray;
	CUsurfObject surface = 0;
	if (!CheckCudaResult(
	        cuSurfObjectCreate(&surface, &resourceDesc),
	        "cuSurfObjectCreate",
	        NvDecErrorCode::DisplayFailed))
	{
		return false;
	}
	output.m_surface = surface;

	return ConvertFrameToSurface(output.m_surface, decodedFrame, sourcePitch);
}

bool D3D11NvDecoder_Impl::ConvertFrameToSurface(
    CUsurfObject destinationSurface,
    CUdeviceptr decodedFrame,
    std::size_t sourcePitch)
{
	// NV12 입력을 2×2 단위로 변환해 BGRA surface에 직접 기록하도록 제출한다.
	// surface와 입력의 수명 유지 및 GPU 완료 대기는 호출자가 담당한다.
	if (!CheckCudaRuntimeResult(cudaGetLastError(), "Before LaunchConvertNV12ToBGRA2x2"))
	{
		return false;
	}

	const std::uint32_t width = m_videoFormatDesc.m_outputWidth;
	const std::uint32_t height = m_videoFormatDesc.m_outputHeight;

	if (!decodedFrame || destinationSurface == 0 || width == 0 || height == 0 || sourcePitch < width)
	{
		return CheckHResult(E_INVALIDARG, "ConvertFrameToSurface: input", NvDecErrorCode::DisplayFailed);
	}

	// UV 시작 주소를 계산하기 전에 곱셈 오버플로를 검사한다.
	constexpr std::size_t maxSize = (std::numeric_limits<std::size_t>::max)();

	if (sourcePitch > maxSize / height)
	{
		return CheckHResult(E_INVALIDARG, "ConvertFrameToSurface: source pitch", NvDecErrorCode::DisplayFailed);
	}

	const auto* yPlane = reinterpret_cast<const std::uint8_t*>(decodedFrame);
	const auto* uvPlane = yPlane + sourcePitch * height;

	// NV12 -> BGRA 변환
	// 호스트에서 만든 surface 핸들을 커널에 전달해 매핑된 출력 텍스처에 기록한다.
	return CheckCudaRuntimeResult(
	    LaunchConvertNV12ToBGRA2x2(
	        yPlane,
	        uvPlane,
	        width,
	        height,
	        sourcePitch,
	        static_cast<cudaSurfaceObject_t>(destinationSurface),
	        m_cudaStream),
	    "LaunchConvertNV12ToBGRA2x2");
}

bool D3D11NvDecoder_Impl::FinishOutputSurfaceAccess(DecodeOutputSlot& output)
{
	// GPU 완료 → surface 제거 → 매핑 해제 순서로 성공한 상태만 초기화한다.
	// 호출자는 CUDA 컨텍스트와 D3D11 게이트를 유지한다.
	if (output.m_gpuWorkPending)
	{
		if (!m_cudaStream)
		{
			return CheckHResult(E_UNEXPECTED, "FinishOutputSurfaceAccess: stream", NvDecErrorCode::DisplayFailed);
		}
		if (!CheckCudaResult(
		        cuStreamSynchronize(m_cudaStream),
		        "FinishOutputSurfaceAccess: GPU completion",
		        NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
		output.m_gpuWorkPending = false;
	}

	if (output.m_surface != 0)
	{
		if (!CheckCudaResult(
		        cuSurfObjectDestroy(output.m_surface),
		        "cuSurfObjectDestroy",
		        NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
		output.m_surface = 0;
	}

	if (output.m_cudaMapped)
	{
		if (!CheckCudaResult(
		        cuGraphicsUnmapResources(1, &output.m_cudaResource, m_cudaStream),
		        "cuGraphicsUnmapResources",
		        NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
		output.m_cudaMapped = false;
		output.m_gpuWorkPending = true;

		if (!CheckCudaResult(
		        cuStreamSynchronize(m_cudaStream),
		        "FinishOutputSurfaceAccess: unmap completion",
		        NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
		output.m_gpuWorkPending = false;
	}
	return true;
}

bool D3D11NvDecoder_Impl::FinishFrameAccess(DecodeOutputSlot& output)
{
	// 출력 접근이 끝난 뒤 입력 매핑과 공유 접근권을 반납한다. 실패한 상태는 슬롯에 남긴다.
	// 입력 매핑이 있으면 호출자는 현재 스레드에서 NVDEC 잠금을 보유해야 한다.
	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		if (!FinishOutputSurfaceAccess(output))
		{
			return false;
		}
	}

	if (output.m_decodedFrame != 0)
	{
		if (!CheckCudaResult(
		        cuvidUnmapVideoFrame(m_decoderHandle, output.m_decodedFrame),
		        "cuvidUnmapVideoFrame",
		        NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
		output.m_decodedFrame = 0;
	}

	if (output.m_keyedMutexHeld)
	{
		const HRESULT result = output.m_keyedMutex->ReleaseSync(0);
		if (result != S_OK)
		{
			return CheckHResult(FAILED(result) ? result : E_FAIL, "ReleaseSync", NvDecErrorCode::DisplayFailed);
		}
		output.m_keyedMutexHeld = false;
	}
	return true;
}

bool D3D11NvDecoder_Impl::UnlockVideoContext()
{
	// 스레드 소유 잠금의 해제 실패는 보존하며 다른 스레드에서 잠금 복구를 시도하지 않는다.
	if (!CheckCudaResult(cuvidCtxUnlock(m_videoContextLock, 0), "cuvidCtxUnlock", NvDecErrorCode::DisplayFailed))
	{
		m_videoContextUnlockFailed = true;

		return false;
	}
	return true;
}

bool D3D11NvDecoder_Impl::IsSlotUnavailable(std::uint32_t slot) const
{
	// 소비자가 사용 중인 슬롯과 공유 접근권을 잃은 슬롯은 다시 쓰지 않는다.
	std::lock_guard<std::mutex> frameLock(m_frameMutex);

	return slot >= kMaxOutputSlotCount || m_outputSlots[slot].m_retired || m_outputSlots[slot].m_referenceCount != 0;
}

void D3D11NvDecoder_Impl::WaitForFrameReturns()
{
	// 모든 출력 프레임의 외부 참조가 반납될 때까지 기다린다.
	// 기다리는 동안 잠금을 풀어 다른 스레드의 반납을 허용한다.
	std::unique_lock<std::mutex> frameLock(m_frameMutex);

	m_framesReturned.wait(
	    frameLock,
	    [this]
	    {
		    for (const auto& output : m_outputSlots)
		    {
			    if (output.m_referenceCount != 0)
			    {
				    return false;
			    }
		    }

		    return true;
	    });
}

bool D3D11NvDecoder_Impl::WaitForGpuWork()
{
	// 호출자가 CUDA 컨텍스트를 활성화한다. 오류 전에 제출된 작업까지 기다린다.
	if (!m_cudaStream)
	{
		return true;
	}

	return CheckCudaResult(cuStreamSynchronize(m_cudaStream), "WaitForGpuWork: cuStreamSynchronize");
}

bool D3D11NvDecoder_Impl::DestroyOutputResource(DecodeOutputSlot& output)
{
	// 미반납 접근 상태를 정리한 뒤 CUDA 등록과 출력 텍스처를 해제한다.
	// 호출자는 GPU 완료, 외부 참조 반납과 CUDA 컨텍스트 활성화를 보장한다.
	if (m_videoContextUnlockFailed)
	{
		return false;
	}

	// 남은 NVDEC 입력 매핑은 현재 스레드에서 잠금을 확보한 뒤 반납한다.
	const bool needsVideoLock = output.m_decodedFrame != 0;
	if (needsVideoLock && !CheckCudaResult(cuvidCtxLock(m_videoContextLock, 0), "DestroyOutputResource: cuvidCtxLock"))
	{
		return false;
	}

	const bool accessReleased = FinishFrameAccess(output);

	// 입력 반납이 실패해도 현재 스레드에서 확보한 잠금은 해제한다.
	const bool unlocked = !needsVideoLock || UnlockVideoContext();
	if (!accessReleased || !unlocked)
	{
		return false;
	}

	D3D11ImmediateContextGuard contextGuard(m_contextGate);
	if (output.m_cudaResource)
	{
		if (!CheckCudaResult(cuGraphicsUnregisterResource(output.m_cudaResource), "cuGraphicsUnregisterResource"))
		{
			return false;
		}
		output.m_cudaResource = nullptr;
	}

	// CUDA 접근과 등록 해제가 끝난 텍스처만 COM 참조를 반납한다.
	output.m_retired = false;
	output.m_frame = {};
	output.m_keyedMutex.Reset();
	output.m_bgraTexture.Reset();

	return true;
}

bool D3D11NvDecoder_Impl::DestroyOutputResources()
{
	// 외부 프레임 반납을 기다린 뒤 전체 출력 자원을 해제하고 읽기·쓰기 순서를 초기화한다.
	// 호출자는 처리 직렬화, GPU 완료와 CUDA 컨텍스트 활성화를 보장한다.
	WaitForFrameReturns();

	bool succeeded = true;
	for (auto& output : m_outputSlots)
	{
		if (!DestroyOutputResource(output))
		{
			succeeded = false;
		}
	}

	m_writeSequence = 0;
	m_readSequence = 0;

	return succeeded;
}

bool D3D11NvDecoder_Impl::DestroyCudaResources()
{
	// GPU 완료를 확인하고 출력·디코더·스트림·잠금과 CUDA 컨텍스트 참조를 해제한다.
	// 잠금 해제에 실패한 경우 다른 스레드에서 드라이버 잠금을 기다리거나 파괴하지 않는다.
	if (m_videoContextUnlockFailed)
	{
		return false;
	}
	// 컨텍스트 확보 전 초기화에 실패했다면 해제할 GPU 자원이 없다.
	if (!m_cudaContext)
	{
		return true;
	}

	{
		ScopedCudaContext cudaContext(*this);
		if (!cudaContext.IsActive())
		{
			return false;
		}

		// 완료를 확인하지 못하면 GPU가 사용 중일 수 있는 자원을 유지한다.
		if (m_cudaStream)
		{
			if (!CheckCudaResult(cuStreamSynchronize(m_cudaStream), "DestroyCudaResources: cuStreamSynchronize"))
			{
				return false;
			}
		}

		// 미반납 NVDEC 입력이 있을 수 있으므로 출력 접근 정리에 실패하면 디코더를 유지한다.
		if (!DestroyOutputResources())
		{
			return false;
		}
		bool decoderReleased = true;
		if (m_decoderHandle)
		{
			decoderReleased = CheckCudaResult(cuvidDestroyDecoder(m_decoderHandle), "cuvidDestroyDecoder");
			if (decoderReleased)
			{
				m_decoderHandle = nullptr;
			}
		}

		if (!decoderReleased)
		{
			return false;
		}

		if (m_cudaStream)
		{
			if (!CheckCudaResult(cuStreamDestroy(m_cudaStream), "cuStreamDestroy"))
			{
				return false;
			}
			m_cudaStream = nullptr;
		}

		if (m_videoContextLock)
		{
			if (!CheckCudaResult(cuvidCtxLockDestroy(m_videoContextLock), "cuvidCtxLockDestroy"))
			{
				return false;
			}
			m_videoContextLock = nullptr;
		}

		if (!cudaContext.Close())
		{
			return false;
		}
	}

	// 이전 컨텍스트를 복원한 뒤 소유한 primary context 참조를 반납한다.
	if (!CheckCudaResult(cuDevicePrimaryCtxRelease(m_cudaDevice), "cuDevicePrimaryCtxRelease"))
	{
		return false;
	}
	m_cudaContext = nullptr;

	return true;
}

void D3D11NvDecoder_Impl::ResetSessionState()
{
	// 자원 해제 후 세션 상태와 콜백을 초기화하되 최초 오류와 풀 세대는 보존한다.
	{
		std::lock_guard<std::mutex> lock(m_errorMutex);
		m_pendingFaultNotification = NvDecErrorCode::None;
		m_pendingOutputUnavailable = false;
	}

	// 자원 해제 성공 후 상태를 초기화한다. 최초 오류와 풀 세대는 보존한다.
	m_sessionStarted = false;
	m_config = {};
	m_videoFormatDesc = {};
	m_currentVideoFormat = {};
	m_writeSequence = 0;
	m_readSequence = 0;
	m_outputSlotCount = 0;
	m_cudaDevice = 0;
	m_device.Reset();
	m_contextGate = nullptr;
}

void D3D11NvDecoder_Impl::ClearError()
{
	// 최초 오류와 이전 세션의 미전달 알림을 초기화한다.
	std::lock_guard<std::mutex> lock(m_errorMutex);

	m_lastErrorInfo = {};
	m_pendingFaultNotification = NvDecErrorCode::None;
	m_pendingOutputUnavailable = false;
}

void D3D11NvDecoder_Impl::RecordError(const NvDecErrorInfo& error)
{
	// 후속 실패나 정리 과정의 오류가 최초 원인을 덮어쓰지 않게 한다.
	if (error.code == NvDecErrorCode::None)
	{
		return;
	}

	std::lock_guard<std::mutex> lock(m_errorMutex);

	if (m_lastErrorInfo.code == NvDecErrorCode::None)
	{
		m_lastErrorInfo = error;
	}
}

bool D3D11NvDecoder_Impl::CheckHResult(
    HRESULT result,
    const char* operation,
    NvDecErrorCode code,
    std::source_location location)
{
	// HRESULT 성공 여부를 확인하고 실패하면 원본 코드와 호출 위치를 기록한다.
	if (SUCCEEDED(result))
	{
		return true;
	}

	NvDecErrorInfo error = {};
	error.code = code;
	error.nativeHResult = static_cast<std::int32_t>(result);
	error.operation = operation ? operation : location.function_name();
	error.sourceFile = location.file_name();
	error.sourceLine = location.line();

	RecordError(error);

	return false;
}

bool D3D11NvDecoder_Impl::CheckCudaResult(
    CUresult result,
    const char* operation,
    NvDecErrorCode code,
    std::source_location location)
{
	// CUDA Driver 호출의 성공 여부를 확인하고 실패 정보와 호출 위치를 기록한다.
	if (result == CUDA_SUCCESS)
	{
		return true;
	}

	NvDecErrorInfo error = {};
	error.code = code;
	error.cudaResult = static_cast<std::int32_t>(result);
	error.operation = operation ? operation : location.function_name();
	error.sourceFile = location.file_name();
	error.sourceLine = location.line();

	RecordError(error);

	return false;
}

bool D3D11NvDecoder_Impl::CheckCudaRuntimeResult(
    cudaError_t result,
    const char* operation,
    NvDecErrorCode code,
    std::source_location location)
{
	// Runtime 원본 값을 Driver 오류와 구분해 보관한다.
	if (result == cudaSuccess)
	{
		return true;
	}

	NvDecErrorInfo error = {};
	error.code = code;
	error.cudaRuntimeResult = static_cast<std::int32_t>(result);
	error.operation = operation ? operation : location.function_name();
	error.sourceFile = location.file_name();
	error.sourceLine = location.line();

	RecordError(error);

	return false;
}

void D3D11NvDecoder_Impl::EnterFaultedState(
    NvDecErrorCode errorCode,
    HRESULT detail,
    const char* operation,
    std::source_location location)
{
	// 최초 오류를 보존하며 세션을 오류 상태로 전환하고 입력 큐를 닫는다.

	{
		std::lock_guard<std::mutex> lock(m_errorMutex);

		if (m_faulted.load())
		{
			return;
		}

		// API 검사에서 기록한 원인이 없을 때만 오류 정보를 보충한다.
		if (m_lastErrorInfo.code == NvDecErrorCode::None)
		{
			m_lastErrorInfo.code = errorCode;
			m_lastErrorInfo.nativeHResult = static_cast<std::int32_t>(detail);
			m_lastErrorInfo.operation = operation ? operation : location.function_name();
			m_lastErrorInfo.sourceFile = location.file_name();
			m_lastErrorInfo.sourceLine = location.line();
		}

		m_pendingFaultNotification = m_lastErrorInfo.code;
		m_faulted.store(true);
	}

	// 워커에서도 호출하므로 입력 대기를 깨우되 스레드 합류는 하지 않는다.
	if (m_inputQueue)
	{
		m_inputQueue->Shutdown();
	}
}

void D3D11NvDecoder_Impl::DeferOutputUnavailable()
{
	// 출력 슬롯을 사용할 수 없어 프레임 출력을 건너뛰었으니,
	// 나중에 사용자에게 알림을 전달해야 한다는 플래그 설정
	// DispatchPendingErrorNotifications 에서 에러 콜백을 호출 한다.
	std::lock_guard<std::mutex> lock(m_errorMutex);

	m_pendingOutputUnavailable = true;
}

void D3D11NvDecoder_Impl::DispatchPendingErrorNotifications()
{
	// 대기 중인 오류 알림을 꺼내 오류 잠금 밖에서 사용자 콜백에 전달한다.
	// 호출자는 처리·프레임 잠금과 GPU 접근권을 보유하지 않는다.
	NvDecErrorCode fault = NvDecErrorCode::None;
	bool outputUnavailable = false;
	ErrorCallback callback = nullptr;
	void* userData = nullptr;

	{
		std::lock_guard<std::mutex> lock(m_errorMutex);
		fault = std::exchange(m_pendingFaultNotification, NvDecErrorCode::None);
		outputUnavailable = std::exchange(m_pendingOutputUnavailable, false);
		// 콜백 구성은 세션 동안 고정되고 종료·재등록은 호스트가 직렬화한다.
		callback = m_errorCallback;
		userData = m_errorCallbackUserData;
	}

	if (!callback)
	{
		return;
	}

	if (outputUnavailable)
	{
		callback(NvDecErrorCode::OutputUnavailable, userData);
	}

	if (fault != NvDecErrorCode::None)
	{
		callback(fault, userData);
	}
}

void D3D11NvDecoder_Impl::InvokeFrameCallback(const Frame& frame)
{
	// 등록된 프레임 콜백에 완료된 출력 프레임을 빌려준다.
	if (m_frameCallback)
	{
		m_frameCallback(frame, m_frameCallbackUserData);
	}
}

void D3D11NvDecoder_Impl::InvokeErrorCallback(NvDecErrorCode errorCode)
{
	// 내부 잠금 밖에서 등록된 오류 콜백에 오류 분류를 전달한다.
	if (m_errorCallback)
	{
		m_errorCallback(errorCode, m_errorCallbackUserData);
	}
}
