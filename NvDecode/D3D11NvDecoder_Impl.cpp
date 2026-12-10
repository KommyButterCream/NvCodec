#include "pch.h"
#include "D3D11NvDecoder_Impl.h"

#include "DecodeThread.h"
#include "DecodePacketQueue.h"

#include <cudaD3D11.h>
#include <new> // for std::bad_alloc
#include <memory> // for std::make_unique
#include <utility> // for std::move
#include <cstdint> // for std::int32_t, std::uint8_t, std::uint32_t, std::uint64_t
#include <cstddef> // for std::size_t
#include <limits> // for std::numeric_limits

#include "../../D3D11EngineInterface/ID3D11ImmediateContextGate.h"
#include "ColorSpaceCuda.cuh"
#include <mutex> // for std::lock_guard, std::unique_lock, std::mutex

namespace
{
	// NVDEC 시퀀스 콜백의 반환 규약이다.
	constexpr std::int32_t kSequenceFailed = 0;
	constexpr std::int32_t kKeepSurfaceCount = 1;


	inline bool IsPowerOfTwo(uint32_t value)
	{
		return value != 0 && (value & (value - 1)) == 0;
	}
}
class D3D11NvDecoder_Impl::ScopedCudaContext
{
public:
	explicit ScopedCudaContext(D3D11NvDecoder_Impl& owner) : m_owner(owner)
	{
		if (!m_owner.m_cudaContext)
		{
			m_owner.CheckHResult(E_UNEXPECTED, "ScopedCudaContext: context");
			return;
		}
		m_active = m_owner.CheckCudaResult(cuCtxPushCurrent(m_owner.m_cudaContext), "cuCtxPushCurrent");
	}
	~ScopedCudaContext()
	{
		Close();
	}
	bool Close()
	{
		// 명시적으로 닫으면 성공 경로에서도 복원 실패를 전달할 수 있다.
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
		return m_active;
	}
private:
	D3D11NvDecoder_Impl& m_owner;
	bool m_active = false;
};

// =============================================================================
// 생성 / 소멸
// =============================================================================

D3D11NvDecoder_Impl::D3D11NvDecoder_Impl() = default;

D3D11NvDecoder_Impl::~D3D11NvDecoder_Impl()
{
	Destroy();
}

// =============================================================================
// 초기화 / 종료
// =============================================================================

bool D3D11NvDecoder_Impl::Initialize(
	ID3D11Device* device,
	const NvDecConfig& config,
	ID3D11ImmediateContextGate* contextGate)
{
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
	// 모든 프레임이 버려진다. 엔코더와 같은 이유로 최소 2 를 요구한다.
	if (config.outputSlotCount < kMinOutputSlotCount ||
		config.outputSlotCount > kMaxOutputSlotCount ||
		!IsPowerOfTwo(config.outputSlotCount))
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

	if (config.maxPacketSize == 0 ||
		config.maxPacketSize > (std::numeric_limits<std::uint32_t>::max)())
	{
		return CheckHResult(E_INVALIDARG, "Initialize: maxPacketSize");
	}

	if (config.inputQueueDepth >
		(std::numeric_limits<std::size_t>::max)() / config.maxPacketSize)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: input queue allocation size");
	}

	// 기존 디바이스와 같은 포인터를 받아도 Destroy 동안 참조를 유지한다.
	Microsoft::WRL::ComPtr<ID3D11Device> retainedDevice = device;
	Destroy();
	if (m_cudaContext || m_parserHandle || m_decoderHandle ||
		m_videoContextLock || m_cudaStream || m_D3D11Device)
	{
		return false;
	}
	ClearError();
	m_D3D11Device = std::move(retainedDevice);
	m_contextGate = contextGate;

	m_userConfig = config;
	m_outputSlotCount = config.outputSlotCount;

	m_inputSequence = 0;
	m_outputSequence = 0;
	m_faulted.store(false);


	// 디코더 생성을 위한 Cuda Driver 초기화, Context 생성/획득,
	// NVDEC 사용을 위한 ctxLock / Stream / Event / Parser 리소스 생성
	if (!CreateCudaResources())
	{
		CheckHResult(E_FAIL, "CreateCudaResources");
		Destroy();
		return false;
	}

	// 유입 큐. 소비자가 디코드 스레드 하나뿐이라 여기서 만들어 소유한다.
	if (!CreateInputQueue(config.inputQueueDepth, config.maxPacketSize))
	{
		CheckHResult(E_FAIL, "CreateInputQueue");
		Destroy();
		return false;
	}

	return true;
}

bool D3D11NvDecoder_Impl::CreateCudaResources()
{
	// 디코딩에 필요한 CUDA / NVDEC 자원을 한 번에 만든다 — driver 초기화,
	// context 획득, ctxLock, stream, 슬롯별 완료 이벤트, 그리고 파서까지.

	// Cuda Driver API 사용 전에 cuInit 호출 필수
	if (!CheckCudaResult(cuInit(0)))
	{
		return false;
	}

	Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
	Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
	if (!CheckHResult(m_D3D11Device.As(&dxgiDevice), "QueryInterface: IDXGIDevice"))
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

	if (!CheckCudaResult(cuCtxPushCurrent(m_cudaContext)))
	{
		if (CheckCudaResult(cuDevicePrimaryCtxRelease(m_cudaDevice)))
		{
			m_cudaContext = nullptr;
		}
		return false;
	}

	bool success = false;
	do
	{
		// NVDEC 내부 동기화 Lock 생성
		if (!CheckCudaResult(cuvidCtxLockCreate(&m_videoContextLock, m_cudaContext)))
		{
			break;
		}

		// 비동기 처리를 위한 Cuda Stream 생성
		if (!CheckCudaResult(cuStreamCreate(&m_cudaStream, CU_STREAM_NON_BLOCKING)))
		{
			break;
		}

		// Decode 완료 처리를 송수신 하기 위한 Cuda Event 생성
		// Cuda 명령어 사이에 Event 를 넣어서 정확한 시점에 이벤트 동기화를 수행
		for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
		{
			if (!CheckCudaResult(cuEventCreate(&m_outputSlots[slot].decodeCompleteEvent, CU_EVENT_DISABLE_TIMING)))
			{
				break;
			}
		}

		if (!m_outputSlots[m_outputSlotCount - 1].decodeCompleteEvent)
		{
			break;
		}

		// NVDEC Parser 생성
		// cuvidParseVideoData 를 호출하면 내부 Callback 구조로
		// VideoSequenceCallback -> PictureDecodeCallback -> PictureDisplayCallback 가 호출된다.
		// 이 코드에서는 H.264 코덱 기준으로 디코더를 생성.
		//
		// ulMaxDisplayDelay 0 은 저지연용이다. 파서가 표시 순서를 맞추려고
		// 프레임을 붙들지 않고 디코딩되는 즉시 내보낸다. B 프레임을 쓰면
		// 표시 순서가 어긋나지만, 이 파이프라인은 B 프레임을 쓰지 않는다.
		CUVIDPARSERPARAMS parserParameters = {};
		parserParameters.CodecType = cudaVideoCodec_H264;
		parserParameters.ulMaxNumDecodeSurfaces = m_userConfig.maxDecodeSurfaces;
		parserParameters.ulMaxDisplayDelay = 0;
		parserParameters.pUserData = this;
		parserParameters.pfnSequenceCallback = VideoSequenceCallback;
		parserParameters.pfnDecodePicture = PictureDecodeCallback;
		parserParameters.pfnDisplayPicture = PictureDisplayCallback;

		if (!CheckCudaResult(cuvidCreateVideoParser(&m_parserHandle, &parserParameters)))
		{
			break;
		}

		success = true;
	} while (false);

	if (!CheckCudaResult(cuCtxPopCurrent(nullptr), "cuCtxPopCurrent"))
	{
		success = false;
	}

	return success;
}

bool D3D11NvDecoder_Impl::CreateOutputSlots()
{
	// 디코딩 완료 시점(OnPictureDisplay)에 NV12 서페이스를 BGRA 32bit 로 변환해
	// D3D11 Texture2D 에 저장한다. 앱은 그 텍스처를 그대로 렌더링에 쓴다.
	//
	// 텍스처를 매 프레임 만들지 않고 슬롯 수만큼 미리 만들어 두고
	// CUDA interop 으로 등록해 재사용한다.

	const bool resizeRequired = (m_outputTextureWidth != m_videoFormatDesc.lumaWidth) ||
		(m_outputTextureHeight != m_videoFormatDesc.lumaHeight);

	// 모든 슬롯이 갖춰져 있는지 확인한다. 0 번만 보면 부분 실패 상태를 놓친다.
	bool allSlotsReady = true;
	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		if (!m_outputSlots[slot].texture || !m_outputSlots[slot].cudaResource)
		{
			allSlotsReady = false;
			break;
		}
	}

	if (!resizeRequired && allSlotsReady)
	{
		return true;
	}

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return false;
	}

	if (!DestroyOutputSlots())
	{
		return false;
	}
	m_outputTextureWidth = m_videoFormatDesc.lumaWidth;
	m_outputTextureHeight = m_videoFormatDesc.lumaHeight;

	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = m_videoFormatDesc.lumaWidth;
		desc.Height = m_videoFormatDesc.lumaHeight;
		desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		desc.MiscFlags = m_userConfig.sharedOutputTextureMode
			? (m_userConfig.sharedOutputKeyedMutex ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX : D3D11_RESOURCE_MISC_SHARED)
			: 0;

		// CreateTexture2D 는 디바이스 호출이라 스레드 세이프하다.
		HRESULT hr = m_D3D11Device->CreateTexture2D(&desc, nullptr, m_outputSlots[slot].texture.ReleaseAndGetAddressOf());
		if (!CheckHResult(hr, "CreateTexture2D", NvDecErrorCode::DisplayFailed))
		{
			DestroyOutputSlots();
			return false;
		}

		if (m_userConfig.sharedOutputTextureMode)
		{
			Microsoft::WRL::ComPtr<IDXGIResource> dxgiResource;
			hr = m_outputSlots[slot].texture.As(&dxgiResource);
			if (!CheckHResult(FAILED(hr) ? hr : (dxgiResource ? S_OK : E_POINTER), "QueryInterface: IDXGIResource", NvDecErrorCode::DisplayFailed))
			{
				DestroyOutputSlots();
				return false;
			}

			hr = dxgiResource->GetSharedHandle(&m_outputSlots[slot].frame.sharedHandle);
			if (!CheckHResult(FAILED(hr) ? hr : (m_outputSlots[slot].frame.sharedHandle ? S_OK : E_HANDLE), "GetSharedHandle", NvDecErrorCode::DisplayFailed))
			{
				DestroyOutputSlots();
				return false;
			}
		}

		if (m_userConfig.sharedOutputKeyedMutex)
		{
			hr = m_outputSlots[slot].texture.As(&m_outputSlots[slot].keyedMutex);
			if (!CheckHResult(hr, "QueryInterface: IDXGIKeyedMutex", NvDecErrorCode::DisplayFailed))
			{
				DestroyOutputSlots();
				return false;
			}
		}

		// CUDA interop 등록은 D3D11 리소스를 만진다. 게이트 안에서 처리한다.
		// 실패 정리(DestroyOutputSlots)가 스스로 게이트를 잡으므로
		// 이 범위를 벗어난 뒤에 호출해야 중첩 획득을 피할 수 있다.
		bool registered = false;
		{
			D3D11ImmediateContextGuard contextGuard(m_contextGate);
			registered = CheckCudaResult(cuGraphicsD3D11RegisterResource(
				&m_outputSlots[slot].cudaResource,
				m_outputSlots[slot].texture.Get(),
				CU_GRAPHICS_REGISTER_FLAGS_NONE));
		}

		if (!registered)
		{
			DestroyOutputSlots();
			return false;
		}

		m_outputSlots[slot].frame.texture = m_outputSlots[slot].texture.Get();
		m_outputSlots[slot].frame.timestamp = 0;
		m_outputSlots[slot].frame.slot = slot;
	}

	++m_outputPoolGeneration;
	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		m_outputSlots[slot].frame.poolGeneration = m_outputPoolGeneration;
	}
	return cudaContext.Close();
}

void D3D11NvDecoder_Impl::WaitForFrameReturns()
{
	// 기다리는 동안 잠금을 풀어 다른 스레드의 반납을 허용한다.
	std::unique_lock<std::mutex> frameLock(m_frameMutex);
	m_framesReturned.wait(frameLock, [this]
	{
		for (const auto& output : m_outputSlots)
		{
			if (output.referenceCount != 0)
			{
				return false;
			}
		}
		return true;
	});
}

bool D3D11NvDecoder_Impl::DestroyOutputSlots()
{
	// 호출자는 처리 경로를 직렬화하고 CUDA 컨텍스트를 활성화한다.
	WaitForFrameReturns();
	D3D11ImmediateContextGuard contextGuard(m_contextGate);
	bool succeeded = true;
	for (std::uint32_t index = 0; index < kMaxOutputSlotCount; ++index)
	{
		auto& output = m_outputSlots[index];
		if (output.cudaResource)
		{
			if (!CheckCudaResult(cuGraphicsUnregisterResource(output.cudaResource), "cuGraphicsUnregisterResource"))
			{
				// CUDA 등록이 남은 텍스처는 먼저 해제하지 않는다.
				succeeded = false;
				continue;
			}
			output.cudaResource = nullptr;
		}
		output.frame = {};
		output.frame.slot = index;
		output.keyedMutex.Reset();
		output.texture.Reset();
	}
	m_inputSequence = 0;
	m_outputSequence = 0;
	return succeeded;
}

bool D3D11NvDecoder_Impl::CreateBGRAStagingBuffers()
{
	// BGRA 32 Bit 변환 결과가 저장될 Cuda Memory 생성

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return false;
	}

	if (!DestroyBGRAStagingBuffers())
	{
		return false;
	}

	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		// GPU 내부 메모리 구조에 맞추어 Aligned 된 메모리를 생성하기 위해
		// cuMemAllocPitch 사용.
		if (!CheckCudaResult(cuMemAllocPitch(
			&m_outputSlots[slot].bgraBuffer,
			&m_outputSlots[slot].bgraPitch,
			static_cast<std::size_t>(m_videoFormatDesc.lumaWidth) * 4,
			m_videoFormatDesc.lumaHeight,
			16)))
		{
			DestroyBGRAStagingBuffers();
			return false;
		}
	}

	return cudaContext.Close();
}

bool D3D11NvDecoder_Impl::DestroyBGRAStagingBuffers()
{
	// 해제 실패한 주소는 후속 정리를 위해 유지한다.
	bool succeeded = true;
	for (auto& output : m_outputSlots)
	{
		if (output.bgraBuffer)
		{
			if (!CheckCudaResult(cuMemFree(output.bgraBuffer), "cuMemFree"))
			{
				succeeded = false;
				continue;
			}
			output.bgraBuffer = 0;
		}
		output.bgraPitch = 0;
	}
	return succeeded;
}

bool D3D11NvDecoder_Impl::WaitForGpuWork()
{
	// 이벤트 기록 전에 실패한 작업까지 같은 stream에서 기다린다.
	if (!m_cudaStream)
	{
		return true;
	}
	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return false;
	}
	const bool completed = CheckCudaResult(cuStreamSynchronize(m_cudaStream), "WaitForGpuWork: cuStreamSynchronize");
	const bool restored = cudaContext.Close();
	return completed && restored;
}

void D3D11NvDecoder_Impl::Destroy()
{
	// 워커 합류 전에 처리 잠금을 잡지 않는다.
	StopDecodeThread();
	std::lock_guard<std::mutex> processingLock(m_processingMutex);
	m_inputQueue.reset();
	WaitForFrameReturns();
	if (m_parserHandle)
	{
		if (!CheckCudaResult(cuvidDestroyVideoParser(m_parserHandle), "cuvidDestroyVideoParser"))
		{
			return;
		}
		m_parserHandle = nullptr;
	}
	if (m_cudaContext)
	{
		{
			ScopedCudaContext cudaContext(*this);
			if (!cudaContext.IsActive())
			{
				return;
			}
			if (!WaitForGpuWork() || !DestroyOutputSlots() || !DestroyBGRAStagingBuffers())
			{
				return;
			}
			if (m_decoderHandle)
			{
				if (!CheckCudaResult(cuvidDestroyDecoder(m_decoderHandle), "cuvidDestroyDecoder"))
				{
					return;
				}
				m_decoderHandle = nullptr;
			}
			for (auto& output : m_outputSlots)
			{
				if (!output.decodeCompleteEvent)
				{
					continue;
				}
				if (!CheckCudaResult(cuEventDestroy(output.decodeCompleteEvent), "cuEventDestroy"))
				{
					return;
				}
				output.decodeCompleteEvent = nullptr;
			}
			if (m_cudaStream)
			{
				if (!CheckCudaResult(cuStreamDestroy(m_cudaStream), "cuStreamDestroy"))
				{
					return;
				}
				m_cudaStream = nullptr;
			}
			if (m_videoContextLock)
			{
				if (!CheckCudaResult(cuvidCtxLockDestroy(m_videoContextLock), "cuvidCtxLockDestroy"))
				{
					return;
				}
				m_videoContextLock = nullptr;
			}
			if (!cudaContext.Close())
			{
				return;
			}
		}
		if (!CheckCudaResult(cuDevicePrimaryCtxRelease(m_cudaDevice), "cuDevicePrimaryCtxRelease"))
		{
			return;
		}
		m_cudaContext = nullptr;
	}
	m_frameCallback = nullptr;
	m_frameCallbackUserData = nullptr;
	m_errorCallback = nullptr;
	m_errorCallbackUserData = nullptr;
	m_sessionStarted = false;
	m_videoFormatDesc = {};
	m_currentVideoFormat = {};
	m_inputSequence = 0;
	m_outputSequence = 0;
	m_outputTextureWidth = 0;
	m_outputTextureHeight = 0;
	m_outputSlotCount = 0;
	m_D3D11Device.Reset();
	m_contextGate = nullptr;
}

// =============================================================================
// 재설정
// =============================================================================

int32_t D3D11NvDecoder_Impl::ReconfigureForVideoFormat(CUVIDEOFORMAT* videoFormat)
{
	// Parse의 처리 잠금 아래에서 이전 풀의 반납을 기다리고 새 설정을 적용한다.
	if (!m_decoderHandle || !videoFormat)
	{
		return kSequenceFailed;
	}
	if (videoFormat->codec != m_currentVideoFormat.codec ||
		videoFormat->chroma_format != m_currentVideoFormat.chroma_format ||
		videoFormat->bit_depth_luma_minus8 != m_currentVideoFormat.bit_depth_luma_minus8 ||
		videoFormat->bit_depth_chroma_minus8 != m_currentVideoFormat.bit_depth_chroma_minus8)
	{
		return kSequenceFailed;
	}
	if (videoFormat->coded_width > m_videoFormatDesc.maxCodedWidth ||
		videoFormat->coded_height > m_videoFormatDesc.maxCodedHeight)
	{
		CheckHResult(E_INVALIDARG, "Reconfigure: exceeds decoder capacity", NvDecErrorCode::ReconfigureFailed);
		return kSequenceFailed;
	}
	const bool resolutionChanged = videoFormat->coded_width != m_currentVideoFormat.coded_width ||
		videoFormat->coded_height != m_currentVideoFormat.coded_height;
	const auto& previous = m_currentVideoFormat.display_area;
	const auto& next = videoFormat->display_area;
	const bool displayChanged = next.left != previous.left || next.top != previous.top ||
		next.right != previous.right || next.bottom != previous.bottom;
	const bool surfacesChanged = videoFormat->min_num_decode_surfaces > m_videoFormatDesc.decodeSurfaceCount;
	if (!resolutionChanged && !displayChanged && !surfacesChanged)
	{
		m_currentVideoFormat = *videoFormat;
		return kKeepSurfaceCount;
	}
	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return kSequenceFailed;
	}
	if (!WaitForGpuWork() || !DestroyOutputSlots() || !DestroyBGRAStagingBuffers())
	{
		return kSequenceFailed;
	}
	VideoFormatDesc updated = m_videoFormatDesc;
	updated.codedWidth = videoFormat->coded_width;
	updated.codedHeight = videoFormat->coded_height;
	updated.lumaWidth = static_cast<std::uint32_t>(next.right - next.left);
	updated.lumaHeight = static_cast<std::uint32_t>(next.bottom - next.top);
	if (surfacesChanged)
	{
		updated.decodeSurfaceCount = videoFormat->min_num_decode_surfaces;
	}
	CUVIDRECONFIGUREDECODERINFO parameters = {};
	parameters.ulWidth = updated.codedWidth;
	parameters.ulHeight = updated.codedHeight;
	parameters.ulTargetWidth = updated.lumaWidth;
	parameters.ulTargetHeight = updated.lumaHeight;
	parameters.ulNumDecodeSurfaces = updated.decodeSurfaceCount;
	parameters.display_area.left = static_cast<short>(next.left);
	parameters.display_area.top = static_cast<short>(next.top);
	parameters.display_area.right = static_cast<short>(next.right);
	parameters.display_area.bottom = static_cast<short>(next.bottom);
	if (!CheckCudaResult(cuvidReconfigureDecoder(m_decoderHandle, &parameters),
		"cuvidReconfigureDecoder", NvDecErrorCode::ReconfigureFailed))
	{
		return kSequenceFailed;
	}
	m_videoFormatDesc = updated;
	if (!CreateOutputSlots() || !CreateBGRAStagingBuffers())
	{
		return kSequenceFailed;
	}
	m_currentVideoFormat = *videoFormat;
	return cudaContext.Close() ? static_cast<std::int32_t>(updated.decodeSurfaceCount) : kSequenceFailed;
}

// =============================================================================
// 디코드 스레드 제어
// =============================================================================

bool D3D11NvDecoder_Impl::StartDecodeThread()
{
	// 워커 시작 전에 소유권과 콜백 구성을 확정한다.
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
		m_decodeThread = std::make_unique<DecodeThread>();
	}
	catch (const std::bad_alloc&)
	{
		EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_OUTOFMEMORY, "Create DecodeThread");
		return false;
	}
	if (!m_decodeThread->Initialize(m_inputQueue.get(), this))
	{
		m_decodeThread.reset();
		EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_FAIL, "Start DecodeThread");
		return false;
	}
	return true;
}

void D3D11NvDecoder_Impl::StopDecodeThread()
{
	// 큐 대기를 해제하고 워커에 합류한 뒤 객체를 해제한다.
	if (!m_decodeThread)
	{
		return;
	}
	m_decodeThread->Shutdown();
	m_decodeThread.reset();
}

bool D3D11NvDecoder_Impl::CreateInputQueue(std::size_t depth, std::size_t bufferSize)
{
	// 초기화에 성공한 큐만 멤버로 넘긴다.
	try
	{
		auto queue = std::make_unique<DecodePacketQueue>();
		if (!queue->Initialize(depth, bufferSize))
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

bool D3D11NvDecoder_Impl::EnqueuePacket(const NvDecPacket& packet)
{
	if (!m_inputQueue || IsFaulted())
	{
		return false;
	}

	return m_inputQueue->EnqueuePacket(packet);
}

// =============================================================================
// 콜백 등록
// =============================================================================

void D3D11NvDecoder_Impl::SetFrameCallback(D3D11NvDecoder::FrameCallback callback, void* userData)
{
	if (m_sessionStarted)
	{
		return;
	}
	m_frameCallback = callback;
	m_frameCallbackUserData = userData;
}

void D3D11NvDecoder_Impl::SetErrorCallback(ErrorCallback callback, void* userData)
{
	if (m_sessionStarted)
	{
		return;
	}
	m_errorCallback = callback;
	m_errorCallbackUserData = userData;
}

// =============================================================================
// 비트스트림 투입
// =============================================================================

bool D3D11NvDecoder_Impl::Parse(
	const uint8_t* data,
	uint32_t size,
	uint64_t timestamp,
	bool endOfPicture,
	bool endOfStream,
	bool discontinuity)
{
	// NVDEC 콜백도 같은 처리 잠금 범위에서 실행한다.
	std::lock_guard<std::mutex> processingLock(m_processingMutex);

	// 압축 패킷을 파서에 전달한다. 처리 실패 후에는 재초기화가 필요하다.
	if (!m_parserHandle || (!data && size > 0))
	{
		return false;
	}

	if (IsFaulted())
	{
		return false;
	}

	if (!m_decodeThread)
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

	if (!CheckCudaResult(cuvidParseVideoData(m_parserHandle, &packet), "cuvidParseVideoData", NvDecErrorCode::ParseFailed))
	{
		// 파서 콜백이 먼저 오류 상태를 설정했다면 중복 통지하지 않는다.
		EnterFaultedState(NvDecErrorCode::ParseFailed);
		return false;
	}

	return !IsFaulted();
}

// =============================================================================
// 파서 콜백 (NVDEC)
// =============================================================================

int32_t CUDAAPI D3D11NvDecoder_Impl::VideoSequenceCallback(void* userData, CUVIDEOFORMAT* format)
{
	// 시퀀스 처리 실패를 세션 오류와 파서 실패로 전달한다.
	auto* decoder = static_cast<D3D11NvDecoder_Impl*>(userData);

	if (!decoder || decoder->IsFaulted())
	{
		return kSequenceFailed;
	}

	const int32_t result = decoder->OnVideoSequence(format);

	if (result <= kSequenceFailed)
	{
		// 재설정 과정에서 이미 기록한 오류 상태는 유지된다.
		decoder->EnterFaultedState(NvDecErrorCode::DecodeFailed);
		return kSequenceFailed;
	}

	return result;
}

int32_t CUDAAPI D3D11NvDecoder_Impl::PictureDecodeCallback(void* userData, CUVIDPICPARAMS* pictureParams)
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

int32_t CUDAAPI D3D11NvDecoder_Impl::PictureDisplayCallback(void* userData, CUVIDPARSERDISPINFO* displayInfo)
{
	// 출력 처리에서 사용한 지역 자원을 정리한 뒤 오류를 통지한다.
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

int32_t D3D11NvDecoder_Impl::OnVideoSequence(CUVIDEOFORMAT* videoFormat)
{
	// NVDEC Decoder 생성, 재설정
	// 스트림의 시작 또는 해상도, 포맷 변경 시 OnVideoSequence 가 호출된다.

	if (!videoFormat)
	{
		return kSequenceFailed;
	}

	// 현재 변환 커널이 처리하는 입력 범위만 허용한다.
	const bool supportedFormat =
		videoFormat->codec == cudaVideoCodec_H264
		&& videoFormat->chroma_format == cudaVideoChromaFormat_420
		&& videoFormat->bit_depth_luma_minus8 == 0
		&& videoFormat->bit_depth_chroma_minus8 == 0
		&& videoFormat->progressive_sequence != 0;

	if (!supportedFormat)
	{
		return kSequenceFailed;
	}

	// 표시 영역이 실제 영상 영역 안에 있는지 확인한다.
	const auto& display = videoFormat->display_area;

	if (videoFormat->coded_width == 0
		|| videoFormat->coded_height == 0
		|| display.left < 0
		|| display.top < 0
		|| display.right <= display.left
		|| display.bottom <= display.top
		|| static_cast<unsigned int>(display.right) > videoFormat->coded_width
		|| static_cast<unsigned int>(display.bottom) > videoFormat->coded_height)
	{
		return kSequenceFailed;
	}

	// 현재 NV12 처리 범위는 짝수 크기와 짝수 크롭 시작 좌표로 제한한다.
	const auto displayWidth = display.right - display.left;
	const auto displayHeight = display.bottom - display.top;

	if ((display.left % 2) != 0
		|| (display.top % 2) != 0
		|| (displayWidth % 2) != 0
		|| (displayHeight % 2) != 0)
	{
		return kSequenceFailed;
	}

	if (display.right > (std::numeric_limits<short>::max)() ||
		display.bottom > (std::numeric_limits<short>::max)())
	{
		CheckHResult(E_INVALIDARG, "OnVideoSequence: display area", NvDecErrorCode::DecodeFailed);
		return kSequenceFailed;
	}

	const int32_t decodeSurfaceCount = videoFormat->min_num_decode_surfaces;
	if (decodeSurfaceCount <= 0 || static_cast<std::uint32_t>(decodeSurfaceCount) > m_userConfig.maxDecodeSurfaces)
	{
		CheckHResult(E_INVALIDARG, "OnVideoSequence: decode surface count", NvDecErrorCode::DecodeFailed);
		return kSequenceFailed;
	}

	CUVIDDECODECAPS decodeCaps = {};
	decodeCaps.eCodecType = videoFormat->codec;
	decodeCaps.eChromaFormat = videoFormat->chroma_format;
	decodeCaps.nBitDepthMinus8 = videoFormat->bit_depth_luma_minus8;

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return 0;
	}

	// GPU 가 이 코덱과 해상도가 지원하는지 확인
	if (!CheckCudaResult(cuvidGetDecoderCaps(&decodeCaps)))
	{
		return 0;
	}

	if (!decodeCaps.bIsSupported)
	{
		return 0;
	}

	if ((videoFormat->coded_width > decodeCaps.nMaxWidth) ||
		(videoFormat->coded_height > decodeCaps.nMaxHeight))
	{
		return 0;
	}

	if ((videoFormat->coded_width >> 4) * (videoFormat->coded_height >> 4) > decodeCaps.nMaxMBCount)
	{
		return 0;
	}

	if (m_decoderHandle)
    {
        // 기존 세션의 스트림 변경을 처리한다.
        const int32_t result = ReconfigureForVideoFormat(videoFormat);
        if (result <= kSequenceFailed)
        {
            EnterFaultedState(NvDecErrorCode::ReconfigureFailed);
            return kSequenceFailed;
        }
        return cudaContext.Close() ? result : kSequenceFailed;
    }

	// 여기 아래서부터는 초기 1회에 대해서 Decoder 를 생성하는 부분이다.

	// NVDEC 출력 포맷 설정
	// 지원 범위를 검사했으므로 디코더 출력은 8비트 NV12로 고정한다.
	VideoFormatDesc videoFormatDesc = {};
	videoFormatDesc.codec = cudaVideoCodec_H264;
	videoFormatDesc.chromaFormat = cudaVideoChromaFormat_420;
	videoFormatDesc.bitDepthMinus8 = 0;
	videoFormatDesc.outputFormat = cudaVideoSurfaceFormat_NV12;


	videoFormatDesc.codedWidth = videoFormat->coded_width;
	videoFormatDesc.codedHeight = videoFormat->coded_height;
	videoFormatDesc.maxCodedWidth = videoFormat->coded_width;
	videoFormatDesc.maxCodedHeight = videoFormat->coded_height;
	videoFormatDesc.lumaWidth = videoFormat->display_area.right - videoFormat->display_area.left;
	videoFormatDesc.lumaHeight = videoFormat->display_area.bottom - videoFormat->display_area.top;
	videoFormatDesc.interlaceMode = cudaVideoDeinterlaceMode_Weave;
	videoFormatDesc.decodeSurfaceCount = static_cast<uint32_t>(decodeSurfaceCount);

	m_videoFormatDesc = videoFormatDesc;
	m_currentVideoFormat = *videoFormat;

	// Decoder 생성을 위한 파라메터 설정
	CUVIDDECODECREATEINFO decodeCreateInfo = {};
	decodeCreateInfo.CodecType = videoFormatDesc.codec;
	decodeCreateInfo.ulWidth = videoFormatDesc.codedWidth;
	decodeCreateInfo.ulHeight = videoFormatDesc.codedHeight;
	decodeCreateInfo.ulMaxWidth = videoFormatDesc.maxCodedWidth;
	decodeCreateInfo.ulMaxHeight = videoFormatDesc.maxCodedHeight;
	decodeCreateInfo.ulNumDecodeSurfaces = videoFormatDesc.decodeSurfaceCount;
	decodeCreateInfo.ChromaFormat = videoFormatDesc.chromaFormat;
	decodeCreateInfo.bitDepthMinus8 = videoFormatDesc.bitDepthMinus8;
	decodeCreateInfo.OutputFormat = videoFormatDesc.outputFormat;
	decodeCreateInfo.DeinterlaceMode = videoFormatDesc.interlaceMode;
	decodeCreateInfo.ulNumOutputSurfaces = 2;
	decodeCreateInfo.display_area.left = static_cast<short>(videoFormat->display_area.left);
	decodeCreateInfo.display_area.top = static_cast<short>(videoFormat->display_area.top);
	decodeCreateInfo.display_area.right = static_cast<short>(videoFormat->display_area.right);
	decodeCreateInfo.display_area.bottom = static_cast<short>(videoFormat->display_area.bottom);
	decodeCreateInfo.ulTargetWidth = videoFormatDesc.lumaWidth;
	decodeCreateInfo.ulTargetHeight = videoFormatDesc.lumaHeight;
	decodeCreateInfo.vidLock = m_videoContextLock;
	decodeCreateInfo.ulCreationFlags = cudaVideoCreate_PreferCUVID;

	// NVDEC Decoder 생성
	if (!CheckCudaResult(cuvidCreateDecoder(&m_decoderHandle, &decodeCreateInfo), "cuvidCreateDecoder", NvDecErrorCode::DecodeFailed))
	{
		m_videoFormatDesc = {};
		::ZeroMemory(&m_currentVideoFormat, sizeof(m_currentVideoFormat));
		return 0;
	}

	// Decode 결과를 저장할 출력 버퍼 생성
	if (!CreateOutputSlots() || !CreateBGRAStagingBuffers())
	{
		// 부분 생성 자원은 오류 상태 전환 후 Destroy에서 정리한다.
		return 0;
	}

	m_inputSequence = 0;
	m_outputSequence = 0;

	return cudaContext.Close() ? decodeSurfaceCount : kSequenceFailed;
}

int32_t D3D11NvDecoder_Impl::OnPictureDecode(CUVIDPICPARAMS* pictureParams)
{
	// 프레임 하나 Decode Request
	// 실제 Decode 수행을 요청

	if (!m_decoderHandle || !pictureParams)
	{
		return 0;
	}

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return -1;
	}

	const bool decoded = CheckCudaResult(cuvidDecodePicture(m_decoderHandle, pictureParams), "cuvidDecodePicture", NvDecErrorCode::DecodeFailed);
	const bool restored = cudaContext.Close();
	return decoded && restored ? 1 : 0;
}

bool D3D11NvDecoder_Impl::CopyDecodedFrameToOutput(
	std::uint32_t slot, CUdeviceptr decodedFrame, std::size_t sourcePitch)
{
	// 호출자는 CUDA 컨텍스트와 NVDEC 입력 프레임을 유지한다.
	auto& output = m_outputSlots[slot];
	if (!decodedFrame || !output.cudaResource || !output.bgraBuffer || !output.decodeCompleteEvent)
	{
		return CheckHResult(E_UNEXPECTED, "CopyDecodedFrameToOutput: resources", NvDecErrorCode::DisplayFailed);
	}
	D3D11ImmediateContextGuard contextGuard(m_contextGate);
	if (!CheckCudaResult(cuGraphicsMapResources(1, &output.cudaResource, m_cudaStream),
		"cuGraphicsMapResources", NvDecErrorCode::DisplayFailed))
	{
		return false;
	}
	// 조기 반환 뒤에도 공통 정리를 수행한다.
	bool succeeded = [&]() -> bool
	{
		CUarray destinationArray = nullptr;
		if (!CheckCudaResult(cuGraphicsSubResourceGetMappedArray(&destinationArray, output.cudaResource, 0, 0),
			"cuGraphicsSubResourceGetMappedArray", NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
		const auto* yPlane = reinterpret_cast<const std::uint8_t*>(decodedFrame);
		const auto* uvPlane = yPlane + sourcePitch * m_videoFormatDesc.lumaHeight;
		if (!CheckCudaRuntimeResult(ConvertNV12ToBGRA(yPlane, uvPlane,
			m_videoFormatDesc.lumaWidth, m_videoFormatDesc.lumaHeight,
			sourcePitch, reinterpret_cast<uchar4*>(output.bgraBuffer), output.bgraPitch, m_cudaStream),
			"ConvertNV12ToBGRA"))
		{
			return false;
		}
		CUDA_MEMCPY2D copy = {};
		copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
		copy.srcDevice = output.bgraBuffer;
		copy.srcPitch = output.bgraPitch;
		copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
		copy.dstArray = destinationArray;
		copy.WidthInBytes = static_cast<std::size_t>(m_videoFormatDesc.lumaWidth) * 4;
		copy.Height = m_videoFormatDesc.lumaHeight;
		return CheckCudaResult(cuMemcpy2DAsync(&copy, m_cudaStream), "cuMemcpy2DAsync", NvDecErrorCode::DisplayFailed);
	}();
	if (!CheckCudaResult(cuGraphicsUnmapResources(1, &output.cudaResource, m_cudaStream),
		"cuGraphicsUnmapResources", NvDecErrorCode::DisplayFailed))
	{
		succeeded = false;
	}
	if (succeeded)
	{
		if (!CheckCudaResult(cuEventRecord(output.decodeCompleteEvent, m_cudaStream),
			"cuEventRecord", NvDecErrorCode::DisplayFailed))
		{
			succeeded = false;
		}
	}
	// NVDEC 입력 프레임을 돌려주기 전에 커널의 읽기 완료를 확인한다.
	if (!CheckCudaResult(cuStreamSynchronize(m_cudaStream), "cuStreamSynchronize", NvDecErrorCode::DisplayFailed))
	{
		succeeded = false;
	}
	return succeeded;
}

int32_t D3D11NvDecoder_Impl::OnPictureDisplay(CUVIDPARSERDISPINFO* displayInfo)
{
	// 출력 선택 → 입력 매핑 → 변환·복사 → 반납 → 게시 순서로 처리한다.
	if (!m_decoderHandle || !displayInfo || m_outputSlotCount == 0)
	{
		return 0;
	}
	const std::uint64_t currentWrite = m_inputSequence;
	if (currentWrite - m_outputSequence >= m_outputSlotCount)
	{
		m_outputSequence = currentWrite - m_outputSlotCount + 1;
	}
	const std::uint32_t slot = static_cast<std::uint32_t>(currentWrite & (m_outputSlotCount - 1U));
	if (IsSlotReferenced(slot))
	{
		InvokeErrorCallback(NvDecErrorCode::OutputPoolExhausted);
		return 1;
	}
	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return 0;
	}
	if (!CheckCudaResult(cuvidCtxLock(m_videoContextLock, 0), "cuvidCtxLock", NvDecErrorCode::DisplayFailed))
	{
		return 0;
	}
	auto& output = m_outputSlots[slot];
	CUdeviceptr decodedFrame = 0;
	unsigned int sourcePitch = 0;
	bool mappedFrame = false;
	bool keyedMutexHeld = false;
	bool outputUnavailable = false;
	bool succeeded = [&]() -> bool
	{
		CUVIDPROCPARAMS parameters = {};
		parameters.progressive_frame = displayInfo->progressive_frame;
		parameters.top_field_first = displayInfo->top_field_first;
		parameters.second_field = displayInfo->repeat_first_field;
		parameters.output_stream = m_cudaStream;
		if (!CheckCudaResult(cuvidMapVideoFrame(m_decoderHandle, displayInfo->picture_index,
			&decodedFrame, &sourcePitch, &parameters), "cuvidMapVideoFrame", NvDecErrorCode::DisplayFailed))
		{
			return false;
		}
		mappedFrame = true;
		if (output.keyedMutex)
		{
			// 상대 디바이스의 접근권은 D3D11 게이트 밖에서 기다린다.
			const HRESULT result = output.keyedMutex->AcquireSync(0, 8);
			if (result == WAIT_TIMEOUT)
			{
				outputUnavailable = true;
				return true;
			}
			if (result != S_OK)
			{
				return CheckHResult(FAILED(result) ? result : E_FAIL, "AcquireSync", NvDecErrorCode::DisplayFailed);
			}
			keyedMutexHeld = true;
		}
		return CopyDecodedFrameToOutput(slot, decodedFrame, sourcePitch);
	}();
	if (mappedFrame)
	{
		if (!CheckCudaResult(cuvidUnmapVideoFrame(m_decoderHandle, decodedFrame),
			"cuvidUnmapVideoFrame", NvDecErrorCode::DisplayFailed))
		{
			succeeded = false;
		}
	}
	if (keyedMutexHeld)
	{
		const HRESULT result = output.keyedMutex->ReleaseSync(0);
		if (result != S_OK)
		{
			CheckHResult(FAILED(result) ? result : E_FAIL, "ReleaseSync", NvDecErrorCode::DisplayFailed);
			succeeded = false;
		}
	}
	if (!CheckCudaResult(cuvidCtxUnlock(m_videoContextLock, 0), "cuvidCtxUnlock", NvDecErrorCode::DisplayFailed))
	{
		succeeded = false;
	}
	if (!cudaContext.Close())
	{
		succeeded = false;
	}
	if (!succeeded)
	{
		return 0;
	}
	if (outputUnavailable)
	{
		InvokeErrorCallback(NvDecErrorCode::OutputPoolExhausted);
		return 1;
	}
	output.frame.timestamp = displayInfo->timestamp;
	++m_inputSequence;
	return 1;
}

// =============================================================================
// 프레임 수신
// =============================================================================

D3D11NvDecoder_Impl::Frame* D3D11NvDecoder_Impl::AcquireFrame()
{
	// 슬롯 선택부터 참조 확보까지 생산자와 직렬화한다.
	std::unique_lock<std::mutex> processingLock(m_processingMutex);
	if (IsFaulted() || m_outputSlotCount == 0 || m_outputSequence == m_inputSequence)
	{
		return nullptr;
	}
	bool skippedOutput = false;
	const std::uint64_t lag = m_inputSequence - m_outputSequence;
	const std::uint64_t maxLag = m_userConfig.maxOutputLagFrames;
	if (maxLag != 0 && lag > maxLag)
	{
		m_outputSequence = m_inputSequence - 1;
		skippedOutput = true;
	}
	const std::uint32_t slot = static_cast<std::uint32_t>(m_outputSequence & (m_outputSlotCount - 1U));
	auto& output = m_outputSlots[slot];
	bool acquired = false;
	{
		std::lock_guard<std::mutex> frameLock(m_frameMutex);
		if (output.referenceCount == 0)
		{
			output.referenceCount = 1;
			acquired = true;
		}
	}
	if (!acquired)
	{
		processingLock.unlock();
		EnterFaultedState(NvDecErrorCode::DisplayFailed, E_UNEXPECTED, "AcquireFrame: referenced slot");
		return nullptr;
	}
	bool ready = false;
	{
		ScopedCudaContext cudaContext(*this);
		if (cudaContext.IsActive())
		{
			if (!output.decodeCompleteEvent)
			{
				CheckHResult(E_UNEXPECTED, "AcquireFrame: completion event", NvDecErrorCode::DisplayFailed);
			}
			else
			{
				ready = CheckCudaResult(cuEventSynchronize(output.decodeCompleteEvent),
					"cuEventSynchronize", NvDecErrorCode::DisplayFailed);
			}
		}
		if (!cudaContext.Close())
		{
			ready = false;
		}
	}
	if (!ready)
	{
		ReleaseFrame(&output.frame);
		processingLock.unlock();
		EnterFaultedState(NvDecErrorCode::DisplayFailed);
		return nullptr;
	}
	++m_outputSequence;
	Frame* frame = &output.frame;
	processingLock.unlock();
	if (skippedOutput)
	{
		InvokeErrorCallback(NvDecErrorCode::OutputNotConsumed);
	}
	return frame;
}

void D3D11NvDecoder_Impl::ReleaseFrame(Frame* frame)
{
	// 외부 주소를 역참조하기 전에 이 풀의 원본인지 확인한다.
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
			if (&output.frame != frame)
			{
				continue;
			}
			if (output.referenceCount == 0)
			{
				failure = E_UNEXPECTED;
				operation = "ReleaseFrame: already released";
				break;
			}
			if (output.frame.poolGeneration != m_outputPoolGeneration)
			{
				failure = E_UNEXPECTED;
				operation = "ReleaseFrame: generation";
				break;
			}
			--output.referenceCount;
			returned = true;
			becameFree = output.referenceCount == 0;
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

// =============================================================================
// 오류 / 콜백 통지
// =============================================================================

// =============================================================================
// getter / setter
// =============================================================================

bool D3D11NvDecoder_Impl::IsFaulted() const
{
	return m_faulted.load();
}

bool D3D11NvDecoder_Impl::IsSlotReferenced(uint32_t slot) const
{
	std::lock_guard<std::mutex> frameLock(m_frameMutex);
	return slot < kMaxOutputSlotCount && m_outputSlots[slot].referenceCount != 0;
}

// 렌더러가 공유 출력 텍스처를 한 번씩 열어 등록할 수 있도록 풀 정보를 반환한다.
// 픽셀 복사나 핸들 소유권 이전은 하지 않는다. legacy 핸들이므로 소비자가 CloseHandle하면 안 된다.
// 공유 자원을 여는 동안 유효한 프레임 참조를 유지해야 풀 세대가 바뀌지 않는다.
bool D3D11NvDecoder_Impl::GetSharedOutputPool(D3D11NvDecoder::SharedOutputPool& pool) const
{
	std::lock_guard<std::mutex> processingLock(m_processingMutex);
	// 이전 호출의 슬롯 수, 세대 번호, 핸들이 결과에 남지 않도록 초기화한다.
	pool = {};

	// 현재 풀 등록 경로는 keyed mutex를 사용하는 공유 출력 모드에서만 제공한다.
	// 출력 슬롯은 스트림 포맷을 확인한 뒤 생성되므로 초기화 직후에는 없을 수 있다.
	if (!m_userConfig.sharedOutputTextureMode || !m_userConfig.sharedOutputKeyedMutex || !m_outputSlotCount)
	{
		return false;
	}

	for (uint32_t i = 0; i < m_outputSlotCount; ++i)
	{
		// 모든 슬롯의 핸들이 준비돼 있어야 풀 전체를 소비자에게 등록할 수 있다.
		// 실패 시 false를 반환하므로 호출자는 부분적으로 채워진 결과를 사용하면 안 된다.
		if (!m_outputSlots[i].frame.sharedHandle)
		{
			return false;
		}

		// 핸들 값만 빌려준다. 소비자는 자신의 디바이스에서 열어 텍스처 참조를 확보한다.
		pool.handles[i] = m_outputSlots[i].frame.sharedHandle;
	}

	// 유효한 핸들 개수와 풀 세대를 전달한다. 세대가 바뀌면 소비자는 풀을 다시 등록해야 한다.
	pool.count = m_outputSlotCount;
	pool.generation = m_outputPoolGeneration;

	return true;
}

bool D3D11NvDecoder_Impl::RetainFrame(const Frame& frame)
{
	// 이미 보유한 원본 프레임의 참조만 추가한다.
	std::lock_guard<std::mutex> frameLock(m_frameMutex);
	for (auto& output : m_outputSlots)
	{
		if (&output.frame != &frame)
		{
			continue;
		}
		if (output.referenceCount == 0 || output.frame.poolGeneration != m_outputPoolGeneration ||
			output.referenceCount == (std::numeric_limits<std::uint32_t>::max)())
		{
			return false;
		}
		++output.referenceCount;
		return true;
	}
	return false;
}

void D3D11NvDecoder_Impl::ClearError()
{
	// 기록만 초기화한다. 실행 상태는 별도로 관리한다.
	std::lock_guard<std::mutex> lock(m_errorMutex);
	m_lastErrorInfo = {};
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

NvDecErrorCode D3D11NvDecoder_Impl::GetLastError() const
{
	std::lock_guard<std::mutex> lock(m_errorMutex);
	return m_lastErrorInfo.code;
}

NvDecErrorInfo D3D11NvDecoder_Impl::GetLastErrorInfo() const
{
	std::lock_guard<std::mutex> lock(m_errorMutex);
	return m_lastErrorInfo;
}

bool D3D11NvDecoder_Impl::CheckHResult(
	HRESULT result,
	const char* operation,
	NvDecErrorCode code,
	std::source_location location)
{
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
	cudaError_t result, const char* operation, NvDecErrorCode code, std::source_location location)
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
	NvDecErrorCode reportedCode = errorCode;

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
			m_lastErrorInfo.nativeHResult =
				static_cast<std::int32_t>(detail);
			m_lastErrorInfo.operation =
				operation ? operation : location.function_name();
			m_lastErrorInfo.sourceFile = location.file_name();
			m_lastErrorInfo.sourceLine = location.line();
		}

		reportedCode = m_lastErrorInfo.code;
		m_faulted.store(true);
	}

	// 워커에서도 호출하므로 입력 대기를 깨우되 스레드 합류는 하지 않는다.
	if (m_inputQueue)
	{
		m_inputQueue->Shutdown();
	}

	InvokeErrorCallback(reportedCode);
}

void D3D11NvDecoder_Impl::InvokeFrameCallback(const Frame& frame)
{
	// 콜백은 세션 동안 고정된다.
	if (m_frameCallback)
	{
		m_frameCallback(frame, m_frameCallbackUserData);
	}
}

void D3D11NvDecoder_Impl::InvokeErrorCallback(NvDecErrorCode errorCode)
{
	// 출력 부족 통지도 이 경로를 쓰지만 최초 오류 기록에는 저장하지 않는다.
	if (m_errorCallback)
	{
		m_errorCallback(errorCode, m_errorCallbackUserData);
	}
}
