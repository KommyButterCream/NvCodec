#include "pch.h"
#include "D3D11NvDecoder_Impl.h"

#include "DecodeThread.h"
#include "DecodePacketQueue.h"

#include <cudaD3D11.h>
#include <new> // for std::nothrow
#include <cstdint> // for std::int32_t, std::uint32_t
#include <cstddef> // for std::size_t
#include <limits> // for std::numeric_limits

#include "../../D3D11EngineInterface/ID3D11ImmediateContextGate.h"
#include "ColorSpaceCuda.cuh"
#include <mutex> // for std::lock_guard, std::mutex

namespace
{
	// NVDEC 시퀀스 콜백의 반환 규약이다.
	constexpr std::int32_t kSequenceFailed = 0;
	constexpr std::int32_t kKeepSurfaceCount = 1;


	// 해상도 변경 등의 이유로 Reconfigure 중
	// Display Callback 이 동시에 호출되어 해제된 리소스에 접근하는 것을 방지
	class ScopedReconfigureFlag
	{
	public:
		explicit ScopedReconfigureFlag(volatile LONG* flag)
			: m_flag(flag)
		{
			::InterlockedExchange(m_flag, TRUE);
		}

		~ScopedReconfigureFlag()
		{
			::InterlockedExchange(m_flag, FALSE);
		}

	private:
		volatile LONG* m_flag = nullptr;
	};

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
		if (m_active)
		{
			m_owner.CheckCudaResult(cuCtxPopCurrent(nullptr), "cuCtxPopCurrent");
		}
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

	Destroy();
	ClearError();

	// 건네 받은 D3D11 Device, Context 포인터의 참조 횟수 증가
	// Destroy 시점에 Release 호출 필요
	m_D3D11Device = device;
	m_D3D11Device->AddRef();
	m_D3D11Device->GetImmediateContext(&m_D3D11Context);
	m_contextGate = contextGate;

	m_userConfig = config;
	m_outputSlotCount = config.outputSlotCount;

	::InterlockedExchange(&m_inputSequence, 0);
	::InterlockedExchange(&m_outputSequence, 0);
	::InterlockedExchange(&m_faulted, FALSE);
	::InterlockedExchange(&m_referencedSlotCount, 0);

	for (uint32_t slot = 0; slot < kMaxOutputSlotCount; ++slot)
	{
		::InterlockedExchange(&m_slotReferenceCounts[slot], 0);
	}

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

	IDXGIDevice* dxgiDevice = nullptr;
	IDXGIAdapter* adapter = nullptr;
	// D3D11 리소스와 같은 GPU만 사용한다.
	HRESULT hr = m_D3D11Device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice));
	if (!CheckHResult(hr, "QueryInterface: IDXGIDevice"))
	{
		return false;
	}
	hr = dxgiDevice->GetAdapter(&adapter);
	dxgiDevice->Release();
	if (!CheckHResult(hr, "GetAdapter"))
	{
		return false;
	}
	const CUresult matched = cuD3D11GetDevice(&m_cudaDevice, adapter);
	adapter->Release();
	if (!CheckCudaResult(matched, "cuD3D11GetDevice"))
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
		CheckCudaResult(cuDevicePrimaryCtxRelease(m_cudaDevice));
		m_cudaContext = nullptr;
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
			if (!CheckCudaResult(cuEventCreate(&m_decodeCompleteEvents[slot], CU_EVENT_DISABLE_TIMING)))
			{
				break;
			}
		}

		if (!m_decodeCompleteEvents[m_outputSlotCount - 1])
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

	if (!success)
	{
		Destroy();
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
		if (!m_outputTextures[slot] || !m_cudaOutputResources[slot])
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

	DestroyOutputSlots();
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
		HRESULT hr = m_D3D11Device->CreateTexture2D(&desc, nullptr, &m_outputTextures[slot]);
		if (!CheckHResult(hr, "CreateTexture2D", NvDecErrorCode::DisplayFailed))
		{
			DestroyOutputSlots();
			return false;
		}

		if (m_userConfig.sharedOutputTextureMode)
		{
			IDXGIResource* dxgiResource = nullptr;
			hr = m_outputTextures[slot]->QueryInterface(
				__uuidof(IDXGIResource), reinterpret_cast<void**>(&dxgiResource));
			if (!CheckHResult(FAILED(hr) ? hr : (dxgiResource ? S_OK : E_POINTER), "QueryInterface: IDXGIResource", NvDecErrorCode::DisplayFailed))
			{
				DestroyOutputSlots();
				return false;
			}

			hr = dxgiResource->GetSharedHandle(&m_outputFrames[slot].sharedHandle);
			dxgiResource->Release();
			if (!CheckHResult(FAILED(hr) ? hr : (m_outputFrames[slot].sharedHandle ? S_OK : E_HANDLE), "GetSharedHandle", NvDecErrorCode::DisplayFailed))
			{
				DestroyOutputSlots();
				return false;
			}
		}

		if (m_userConfig.sharedOutputKeyedMutex)
		{
			hr = m_outputTextures[slot]->QueryInterface(__uuidof(IDXGIKeyedMutex),
				reinterpret_cast<void**>(&m_outputKeyedMutexes[slot]));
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
				&m_cudaOutputResources[slot],
				m_outputTextures[slot],
				CU_GRAPHICS_REGISTER_FLAGS_NONE));
		}

		if (!registered)
		{
			DestroyOutputSlots();
			return false;
		}

		m_outputFrames[slot].texture = m_outputTextures[slot];
		m_outputFrames[slot].timestamp = 0;
		m_outputFrames[slot].slot = slot;
	}

	++m_outputPoolGeneration;
	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		m_outputFrames[slot].poolGeneration = m_outputPoolGeneration;
	}
	return true;
}

void D3D11NvDecoder_Impl::DestroyOutputSlots()
{
	// Never destroy a generation while an asynchronous consumer owns a slot.
	::AcquireSRWLockExclusive(&m_leaseLock);
	while (::ReadAcquire(&m_referencedSlotCount) > 0)
	{
		::SleepConditionVariableSRW(&m_leaseChanged, &m_leaseLock, INFINITE, 0);
	}
	::ReleaseSRWLockExclusive(&m_leaseLock);
	// 생성 순서와 반대로 해제한다.
	// cuGraphicsUnregisterResource 는 D3D11 리소스를 만지므로 게이트가 필요하다.
	// 호출자가 게이트를 잡은 상태로 부르면 안 된다(재귀 획득 불가).
	D3D11ImmediateContextGuard contextGuard(m_contextGate);

	for (uint32_t slot = 0; slot < kMaxOutputSlotCount; ++slot)
	{
		if (m_cudaOutputResources[slot])
		{
			CheckCudaResult(cuGraphicsUnregisterResource(m_cudaOutputResources[slot]));
			m_cudaOutputResources[slot] = nullptr;
		}

		if (m_outputKeyedMutexes[slot])
		{
			m_outputKeyedMutexes[slot]->Release();
			m_outputKeyedMutexes[slot] = nullptr;
		}

		if (m_outputTextures[slot])
		{
			m_outputTextures[slot]->Release();
			m_outputTextures[slot] = nullptr;
		}

		m_outputFrames[slot].texture = nullptr;
		m_outputFrames[slot].sharedHandle = nullptr;
		m_outputFrames[slot].timestamp = 0;
		m_outputFrames[slot].slot = slot;
	}
}

bool D3D11NvDecoder_Impl::CreateBGRAStagingBuffers()
{
	// BGRA 32 Bit 변환 결과가 저장될 Cuda Memory 생성

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return false;
	}

	DestroyBGRAStagingBuffers();
	m_bgraStagingPitch = 0;

	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		// GPU 내부 메모리 구조에 맞추어 Aligned 된 메모리를 생성하기 위해
		// cuMemAllocPitch 사용.
		if (!CheckCudaResult(cuMemAllocPitch(
			&m_bgraStagingBuffers[slot],
			&m_bgraStagingPitch,
			m_videoFormatDesc.lumaWidth * 4,
			m_videoFormatDesc.lumaHeight,
			16)))
		{
			DestroyBGRAStagingBuffers();
			return false;
		}
	}

	return true;
}

void D3D11NvDecoder_Impl::DestroyBGRAStagingBuffers()
{
	// Cuda Device 메모리 해제
	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		if (m_bgraStagingBuffers[slot])
		{
			CheckCudaResult(cuMemFree(m_bgraStagingBuffers[slot]));
			m_bgraStagingBuffers[slot] = 0;
		}
	}
	m_bgraStagingPitch = 0;
}

void D3D11NvDecoder_Impl::WaitForAllSlotGpuWork()
{
	// cuEvent 로 모든 프레임이 Idle 상태인지 체크
	// Decode 중 이라면 cuEventSynchronize 로 대기
	// 이벤트는 OnPictureDisplay 가 스트림에 기록해 둔다.

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return;
	}

	for (uint32_t slot = 0; slot < m_outputSlotCount; ++slot)
	{
		if (!m_decodeCompleteEvents[slot])
		{
			continue;
		}

		if (cuEventQuery(m_decodeCompleteEvents[slot]) == CUDA_SUCCESS)
		{
			continue;
		}

		CheckCudaResult(cuEventSynchronize(m_decodeCompleteEvents[slot]));
	}
}

void D3D11NvDecoder_Impl::Destroy()
{
	// 큐 펌프를 먼저 멈춘다. 이게 살아 있으면 해체 중인 파서로 패킷이 계속 들어온다.
	StopDecodeThread();

	// 소비자가 멈춘 뒤에 큐를 닫는다.
	DestroyInputQueue();

	// 파서를 먼저 없애야 이후 콜백이 들어오지 않는다.
	if (m_parserHandle)
	{
		CheckCudaResult(cuvidDestroyVideoParser(m_parserHandle));
		m_parserHandle = nullptr;
	}

	if (m_cudaContext)
	{
		ScopedCudaContext cudaContext(*this);
		if (cudaContext.IsActive())
		{
			// Decode 수행 중인 프레임이 있다면 전부 기다린 후에 해제한다.
			WaitForAllSlotGpuWork();
			DestroyOutputSlots();
			DestroyBGRAStagingBuffers();

			if (m_decoderHandle)
			{
				CheckCudaResult(cuvidDestroyDecoder(m_decoderHandle));
				m_decoderHandle = nullptr;
			}

			for (uint32_t slot = 0; slot < kMaxOutputSlotCount; ++slot)
			{
				if (m_decodeCompleteEvents[slot])
				{
					CheckCudaResult(cuEventDestroy(m_decodeCompleteEvents[slot]));
					m_decodeCompleteEvents[slot] = nullptr;
				}
			}

			if (m_cudaStream)
			{
				CheckCudaResult(cuStreamDestroy(m_cudaStream));
				m_cudaStream = nullptr;
			}
		}

		if (m_videoContextLock)
		{
			CheckCudaResult(cuvidCtxLockDestroy(m_videoContextLock));
			m_videoContextLock = nullptr;
		}
	}

	if (m_cudaContext)
	{
		CheckCudaResult(cuDevicePrimaryCtxRelease(m_cudaDevice));
		m_cudaContext = nullptr;
	}

	m_frameCallback = nullptr;
	m_frameCallbackUserData = nullptr;
	m_errorCallback = nullptr;
	m_errorCallbackUserData = nullptr;
	m_sessionStarted = false;

	m_videoFormatDesc = {};
	::ZeroMemory(&m_currentVideoFormat, sizeof(m_currentVideoFormat));
	::InterlockedExchange(&m_inputSequence, 0);
	::InterlockedExchange(&m_outputSequence, 0);
	::InterlockedExchange(&m_reconfiguring, FALSE);
	::InterlockedExchange(&m_referencedSlotCount, 0);
	m_outputTextureWidth = 0;
	m_outputTextureHeight = 0;
	m_bgraStagingPitch = 0;
	m_outputSlotCount = 0;

	for (uint32_t slot = 0; slot < kMaxOutputSlotCount; ++slot)
	{
		::InterlockedExchange(&m_slotReferenceCounts[slot], 0);
	}

	if (m_D3D11Context)
	{
		m_D3D11Context->Release();
		m_D3D11Context = nullptr;
	}

	if (m_D3D11Device)
	{
		m_D3D11Device->Release();
		m_D3D11Device = nullptr;
	}

	m_contextGate = nullptr;
}

// =============================================================================
// 재설정
// =============================================================================

int32_t D3D11NvDecoder_Impl::ReconfigureForVideoFormat(CUVIDEOFORMAT* videoFormat)
{
	// NVDEC 해상도가 변경되거나 Display Area 가 변경된 경우
	// Decode 중인 Frame 의 진행 완료를 대기한 후에
	// 변경된 해상도, Display Area 에 맞추어
	// 텍스쳐풀, 메모리풀을 삭제 후 Reconfigure 후 텍스쳐풀, 메모리풀을 다시 생성한다.

	if (!m_decoderHandle || !videoFormat)
	{
		return kSequenceFailed;
	}

	ScopedReconfigureFlag reconfigureFlag(&m_reconfiguring);

	if (videoFormat->bit_depth_luma_minus8 != m_currentVideoFormat.bit_depth_luma_minus8 ||
		videoFormat->bit_depth_chroma_minus8 != m_currentVideoFormat.bit_depth_chroma_minus8)
	{
		return kSequenceFailed;
	}

	if (videoFormat->chroma_format != m_currentVideoFormat.chroma_format)
	{
		return kSequenceFailed;
	}

	const bool isDecodeResChange = !(videoFormat->coded_width == m_currentVideoFormat.coded_width && videoFormat->coded_height == m_currentVideoFormat.coded_height);
	const bool isDisplayRectChange =
		!(videoFormat->display_area.bottom == m_currentVideoFormat.display_area.bottom &&
			videoFormat->display_area.top == m_currentVideoFormat.display_area.top &&
			videoFormat->display_area.left == m_currentVideoFormat.display_area.left &&
			videoFormat->display_area.right == m_currentVideoFormat.display_area.right);

	if (!isDecodeResChange && isDisplayRectChange)
	{
		// Display Rectangle 만 변경된 경우
		// VideoFormatDesc 만 업데이트 하고 종료
		m_videoFormatDesc.lumaWidth = videoFormat->display_area.right - videoFormat->display_area.left;
		m_videoFormatDesc.lumaHeight = videoFormat->display_area.bottom - videoFormat->display_area.top;
		m_currentVideoFormat = *videoFormat;
		return kKeepSurfaceCount;
	}

	if (!isDecodeResChange)
	{
		// Decoder 해상도가 변경되지 않은 경우라면
		// m_currentVideoFormat 만 갱신하고 종료
		m_currentVideoFormat = *videoFormat;
		return kKeepSurfaceCount;
	}


	// 여기까지 온 경우라면 디코더 해상도가 변경된 경우
	// 리소스를 해제할 예정이므로 디코딩 중인 모든 프레임이 끝날 때까지 대기
	WaitForAllSlotGpuWork();

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return kSequenceFailed;
	}

	// 리소스 해제
	DestroyOutputSlots();
	DestroyBGRAStagingBuffers();

	// VideoFormatDesc 업데이트
	m_videoFormatDesc.codedWidth = videoFormat->coded_width;
	m_videoFormatDesc.codedHeight = videoFormat->coded_height;
	m_videoFormatDesc.lumaWidth = videoFormat->display_area.right - videoFormat->display_area.left;
	m_videoFormatDesc.lumaHeight = videoFormat->display_area.bottom - videoFormat->display_area.top;
	if (m_videoFormatDesc.decodeSurfaceCount < videoFormat->min_num_decode_surfaces)
	{
		m_videoFormatDesc.decodeSurfaceCount = videoFormat->min_num_decode_surfaces;
	}

	// Cuda NVDEC Reconfigure 옵션 설정 후 Reconfigure 수행
	CUVIDRECONFIGUREDECODERINFO reconfigureParameters = {};
	reconfigureParameters.ulWidth = m_videoFormatDesc.codedWidth;
	reconfigureParameters.ulHeight = m_videoFormatDesc.codedHeight;
	// SDK 안에서 타입이 어긋나 있다. CUVIDEOFORMAT::display_area 는 int 이고
	// CUVIDRECONFIGUREDECODERINFO::display_area 는 short 다. 축소 변환을
	// 명시해 둔다 — 표시 좌표가 32767 을 넘을 일은 없다(NVDEC 최대 해상도가
	// 8192 급이다). 암묵 변환으로 두면 /W4 에서 매번 경고가 난다.
	reconfigureParameters.display_area.left = static_cast<short>(videoFormat->display_area.left);
	reconfigureParameters.display_area.top = static_cast<short>(videoFormat->display_area.top);
	reconfigureParameters.display_area.right = static_cast<short>(videoFormat->display_area.right);
	reconfigureParameters.display_area.bottom = static_cast<short>(videoFormat->display_area.bottom);
	reconfigureParameters.ulTargetWidth = m_videoFormatDesc.codedWidth;
	reconfigureParameters.ulTargetHeight = m_videoFormatDesc.codedHeight;
	reconfigureParameters.ulNumDecodeSurfaces = m_videoFormatDesc.decodeSurfaceCount;

	if (!CheckCudaResult(cuvidReconfigureDecoder(m_decoderHandle, &reconfigureParameters), "cuvidReconfigureDecoder", NvDecErrorCode::ReconfigureFailed))
	{
		return kSequenceFailed;
	}

	// 새로운 해상도에 맞추어 리소스 재생성
	if (!CreateOutputSlots() || !CreateBGRAStagingBuffers())
	{
		DestroyOutputSlots();
		DestroyBGRAStagingBuffers();
		return kSequenceFailed;
	}

	// 기타 정보 재생성
	m_currentVideoFormat = *videoFormat;
	m_inputSequence = 0;
	m_outputSequence = 0;

	return m_videoFormatDesc.decodeSurfaceCount;
}

// =============================================================================
// 디코드 스레드 제어
// =============================================================================

bool D3D11NvDecoder_Impl::StartDecodeThread()
{
	if (IsFaulted() || m_sessionStarted)
	{
		return false;
	}
	if (!m_inputQueue || !m_parserHandle)
	{
		return CheckHResult(E_UNEXPECTED, "StartDecodeThread: initialization");
	}
	// 스레드 생성 전에 콜백 구성을 고정한다.
	m_sessionStarted = true;
	m_decodeThread = new (std::nothrow) DecodeThread();
	if (!m_decodeThread)
	{
		EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_OUTOFMEMORY, "Create DecodeThread");
		return false;
	}
	if (!m_decodeThread->Initialize(m_inputQueue, this))
	{
		delete m_decodeThread;
		m_decodeThread = nullptr;
		EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_FAIL, "Start DecodeThread");
		return false;
	}
	return true;
}

void D3D11NvDecoder_Impl::StopDecodeThread()
{
	if (!m_decodeThread)
	{
		return;
	}

	m_decodeThread->Shutdown();
	delete m_decodeThread;
	m_decodeThread = nullptr;
}

bool D3D11NvDecoder_Impl::CreateInputQueue(size_t depth, size_t bufferSize)
{
	DestroyInputQueue();

	m_inputQueue = new (std::nothrow) DecodePacketQueue();
	if (!m_inputQueue)
	{
		return false;
	}

	if (!m_inputQueue->Initialize(depth, bufferSize))
	{
		DestroyInputQueue();
		return false;
	}

	return true;
}

void D3D11NvDecoder_Impl::DestroyInputQueue()
{
	if (!m_inputQueue)
	{
		return;
	}

	// 큐는 패킷을 자기 버퍼로 복사해 두므로 돌려줄 것이 없다.
	// Shutdown 은 대기 중인 리더를 깨우기 위한 것이다.
	m_inputQueue->Shutdown();
	delete m_inputQueue;
	m_inputQueue = nullptr;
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

	const int32_t decodeSurfaceCount = videoFormat->min_num_decode_surfaces;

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
        return result;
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
	decodeCreateInfo.ulTargetWidth = videoFormatDesc.codedWidth;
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
		DestroyOutputSlots();
		DestroyBGRAStagingBuffers();
		CheckCudaResult(cuvidDestroyDecoder(m_decoderHandle));
		m_decoderHandle = nullptr;
		m_videoFormatDesc = {};
		::ZeroMemory(&m_currentVideoFormat, sizeof(m_currentVideoFormat));
		return 0;
	}

	m_inputSequence = 0;
	m_outputSequence = 0;

	return decodeSurfaceCount;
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

	return CheckCudaResult(cuvidDecodePicture(m_decoderHandle, pictureParams), "cuvidDecodePicture", NvDecErrorCode::DecodeFailed) ? 1 : -1;
}

int32_t D3D11NvDecoder_Impl::OnPictureDisplay(CUVIDPARSERDISPINFO* displayInfo)
{
	// Decode 결과를 가져와서 NV12 -> BGRA 변환 후 사전에 등록된 BGRA D3D11Texture2D 에 저장한다.
	// 이때 NV12 -> BGRA 변환 작업은 VideoProcessor 가 아닌 Cuda Kernel 을 통해 작동한다.
	if (!m_decoderHandle || !displayInfo)
	{
		return 0;
	}

	// Reconfigure 가 수행 중이라면 버퍼 초기화가 수행되므로 함수를 그냥 빠져나가도록 한다.
	if (::ReadAcquire(&m_reconfiguring) == TRUE)
	{
		return 0;
	}

	ScopedCudaContext cudaContext(*this);
	if (!cudaContext.IsActive())
	{
		return -1;
	}

	CUVIDPROCPARAMS vidProcParameters = {};
	vidProcParameters.progressive_frame = displayInfo->progressive_frame;
	vidProcParameters.top_field_first = displayInfo->top_field_first;
	vidProcParameters.second_field = displayInfo->repeat_first_field;
	vidProcParameters.output_stream = m_cudaStream;

	CUdeviceptr srcFrame = 0;   // Decode 결과 NVDEC 내부 프레임 포인터가 저장 되어 있다
	unsigned int srcPitch = 0;
	int32_t result = 1;
	bool mappedVideoFrame = false;
	bool mappedGraphicsResource = false;
	bool keyedMutexHeld = false;
	bool frameReady = false;
	uint32_t slot = 0;
	LONG currentWrite = 0;
	LONG currentRead = 0;
	CUarray cuArrayTexture = nullptr;
	CUDA_MEMCPY2D copy = {};

	// goto 로 건너뛰는 구간에 생성자가 있는 지역 객체를 둘 수 없다.
	// 이 함수가 이미 쓰는 mapped* 플래그와 같은 방식으로 게이트도 직접 여닫는다.
	bool gateEntered = false;

	if (!CheckCudaResult(cuvidCtxLock(m_videoContextLock, 0), "cuvidCtxLock", NvDecErrorCode::DisplayFailed))
	{
		return -1;
	}

	// Decoding 된 프레임 가져오기
	if (!CheckCudaResult(cuvidMapVideoFrame(m_decoderHandle, displayInfo->picture_index, &srcFrame, &srcPitch, &vidProcParameters), "cuvidMapVideoFrame", NvDecErrorCode::DisplayFailed))
	{
		CheckCudaResult(cuvidCtxUnlock(m_videoContextLock, 0), "cuvidCtxUnlock", NvDecErrorCode::DisplayFailed);
		return -1;
	}
	mappedVideoFrame = true;

	// Atomic 하게 Current Write, Read Pos 를 읽어온다.
	currentWrite = ::ReadAcquire(&m_inputSequence);
	currentRead = ::ReadAcquire(&m_outputSequence);
	if ((currentWrite - currentRead) >= static_cast<LONG>(m_outputSlotCount))
	{
		// 앱이 가져가지 않아 링이 한 바퀴 찼다. 오래된 것을 버리고 진행한다.
		const LONG skipTo = currentWrite - static_cast<LONG>(m_outputSlotCount) + 1;
		::InterlockedExchange(&m_outputSequence, skipTo);
	}

	slot = static_cast<uint32_t>(currentWrite) & (m_outputSlotCount - 1U);

	// 앱이 아직 이 슬롯을 들고 있으면 덮어쓸 수 없다.
	// 여기서 덮어쓰면 앱이 렌더링 중인 텍스처가 찢어진다.
	// 이번 프레임을 버리고 앱에 알린다.
	if (IsSlotReferenced(slot))
	{
		const bool unmapped = CheckCudaResult(cuvidUnmapVideoFrame(m_decoderHandle, srcFrame), "cuvidUnmapVideoFrame", NvDecErrorCode::DisplayFailed);
		const bool unlocked = CheckCudaResult(cuvidCtxUnlock(m_videoContextLock, 0), "cuvidCtxUnlock", NvDecErrorCode::DisplayFailed);
		if (!unmapped || !unlocked)
		{
			return 0;
		}
		InvokeErrorCallback(NvDecErrorCode::OutputPoolExhausted);
		return 1;
	}

	if (m_outputKeyedMutexes[slot])
	{
		const HRESULT acquired = m_outputKeyedMutexes[slot]->AcquireSync(0, 8);
		if (acquired != S_OK)
		{
			if (acquired == WAIT_TIMEOUT)
			{
				InvokeErrorCallback(NvDecErrorCode::OutputPoolExhausted);
			}
			else
			{
				CheckHResult(FAILED(acquired) ? acquired : E_FAIL, "AcquireSync", NvDecErrorCode::DisplayFailed);
				result = -1;
			}
			goto cleanup;
		}
		keyedMutexHeld = true;
	}

	// 여기부터 cleanup 까지 D3D11 리소스를 CUDA 에 매핑한 상태다.
	// 커널 실행과 memcpy 는 스트림에 실리는 비동기 명령이라 게이트를 오래 잡지 않는다.
	gateEntered = (m_contextGate != nullptr) && m_contextGate->Enter();

	// 사전에 등록된 D3D11Texture2D 에 Map
	if (!CheckCudaResult(cuGraphicsMapResources(1, &m_cudaOutputResources[slot], m_cudaStream), "cuGraphicsMapResources", NvDecErrorCode::DisplayFailed))
	{
		result = -1;
		goto cleanup;
	}
	mappedGraphicsResource = true;

	// Decode 결과는 NV12(YUV 4:2:0) 이므로 Cuda Kernel 로 BGRA 로 변환한다.
	{
		uint8_t* yPlane = reinterpret_cast<uint8_t*>(srcFrame);
		uint8_t* uvPlane = yPlane + srcPitch * m_videoFormatDesc.lumaHeight;


		ConvertNV12ToBGRA(
			yPlane,
			uvPlane,
			m_videoFormatDesc.lumaWidth,
			m_videoFormatDesc.lumaHeight,
			srcPitch,
			reinterpret_cast<uchar4*>(m_bgraStagingBuffers[slot]),
			static_cast<int32_t>(m_bgraStagingPitch),
			m_cudaStream);
	}

	// NV12 -> BGRA8 변환이 끝난 후 D3D11 Texture 로 데이터 복사
	if (!CheckCudaResult(cuGraphicsSubResourceGetMappedArray(&cuArrayTexture, m_cudaOutputResources[slot], 0, 0), "cuGraphicsSubResourceGetMappedArray", NvDecErrorCode::DisplayFailed))
	{
		result = -1;
		goto cleanup;
	}

	// Device to Device 로의 복사가 수행되어 매우 빠르다.
	copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
	copy.srcDevice = m_bgraStagingBuffers[slot];
	copy.srcPitch = m_bgraStagingPitch;
	copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
	copy.dstArray = cuArrayTexture;
	copy.WidthInBytes = m_videoFormatDesc.lumaWidth * 4;
	copy.Height = m_videoFormatDesc.lumaHeight;

	if (!CheckCudaResult(cuMemcpy2DAsync(&copy, m_cudaStream), "cuMemcpy2DAsync", NvDecErrorCode::DisplayFailed))
	{
		result = -1;
		goto cleanup;
	}

	frameReady = true;

cleanup:
	if (mappedGraphicsResource && !CheckCudaResult(cuGraphicsUnmapResources(1, &m_cudaOutputResources[slot], m_cudaStream), "cuGraphicsUnmapResources", NvDecErrorCode::DisplayFailed))
	{
		result = -1;
	}

	// The event covers Unmap as well as the CUDA copy. A keyed producer must
	// finish GPU access before handing ownership to the other D3D11 device.
	if (frameReady && result > 0 && !CheckCudaResult(cuEventRecord(m_decodeCompleteEvents[slot], m_cudaStream), "cuEventRecord", NvDecErrorCode::DisplayFailed))
	{
		result = -1;
	}
	if (keyedMutexHeld)
	{
		if (!CheckCudaResult(cuStreamSynchronize(m_cudaStream), "cuStreamSynchronize", NvDecErrorCode::DisplayFailed))
		{
			result = -1;
		}
		const HRESULT released = m_outputKeyedMutexes[slot]->ReleaseSync(0);
		if (!CheckHResult(released == S_OK ? S_OK : (FAILED(released) ? released : E_FAIL), "ReleaseSync", NvDecErrorCode::DisplayFailed))
		{
			result = -1;
		}
	}

	if (mappedVideoFrame && !CheckCudaResult(cuvidUnmapVideoFrame(m_decoderHandle, srcFrame), "cuvidUnmapVideoFrame", NvDecErrorCode::DisplayFailed))
	{
		result = -1;
	}

	if (!CheckCudaResult(cuvidCtxUnlock(m_videoContextLock, 0), "cuvidCtxUnlock", NvDecErrorCode::DisplayFailed))
	{
		result = -1;
	}

	if (gateEntered)
	{
		m_contextGate->Leave();
	}

	if (frameReady && result > 0)
	{
		m_outputFrames[slot].timestamp = displayInfo->timestamp;
		::InterlockedIncrement(&m_inputSequence);
	}
	return result;
}

// =============================================================================
// 프레임 수신
// =============================================================================

D3D11NvDecoder_Impl::Frame* D3D11NvDecoder_Impl::AcquireFrame()
{
	// 준비된 프레임을 하나 꺼낸다.
	// 돌려준 슬롯은 ReleaseFrame 이 불릴 때까지 디코더가 덮어쓰지 않는다.
	if (IsFaulted() || m_outputSlotCount == 0)
	{
		return nullptr;
	}

	LONG currentWrite = ::ReadAcquire(&m_inputSequence);
	LONG currentRead = ::ReadAcquire(&m_outputSequence);

	if (currentRead >= currentWrite)
	{
		return nullptr;
	}

	// 앱이 못 따라가 밀렸으면 최신 쪽으로 건너뛴다.
	// 라이브 영상에서는 오래된 프레임을 전달하는 것보다 버리는 편이 낫다.
	const LONG lag = currentWrite - currentRead;
	const LONG maxLag = static_cast<LONG>(m_userConfig.maxOutputLagFrames);
	if (maxLag > 0 && lag > maxLag)
	{
		const LONG skipTarget = currentWrite - 1;
		const LONG skipped = skipTarget - currentRead;
		if (skipped > 0)
		{
			::InterlockedExchange(&m_outputSequence, skipTarget);
			currentRead = skipTarget;
			InvokeErrorCallback(NvDecErrorCode::OutputNotConsumed);
		}
	}

	const uint32_t slot = static_cast<uint32_t>(currentRead) & (m_outputSlotCount - 1U);

	// 이 슬롯을 앱이 이미 들고 있으면 안 된다. 링 장부가 어긋났다는 뜻이다.
	if (IsSlotReferenced(slot))
	{
		EnterFaultedState(NvDecErrorCode::DisplayFailed, E_UNEXPECTED, "AcquireFrame: referenced slot");
		return nullptr;
	}

	// Decode 완료 이벤트를 기다린 후에 넘긴다.
	if (m_decodeCompleteEvents[slot])
	{
		ScopedCudaContext cudaContext(*this);
		if (!cudaContext.IsActive())
		{
			EnterFaultedState(NvDecErrorCode::DisplayFailed);
			return nullptr;
		}

		if (!CheckCudaResult(cuEventSynchronize(m_decodeCompleteEvents[slot]), "cuEventSynchronize", NvDecErrorCode::DisplayFailed))
		{
			EnterFaultedState(NvDecErrorCode::DisplayFailed);
			return nullptr;
		}
	}

	::InterlockedExchange(&m_slotReferenceCounts[slot], 1);
	::InterlockedIncrement(&m_referencedSlotCount);
	::InterlockedIncrement(&m_outputSequence);

	m_outputFrames[slot].slot = slot;
	return &m_outputFrames[slot];
}

void D3D11NvDecoder_Impl::ReleaseFrame(Frame* frame)
{
	if (!frame)
	{
		return;
	}

	const uint32_t slot = frame->slot;
	if (slot >= m_outputSlotCount || frame != &m_outputFrames[slot])
	{
		CheckHResult(E_INVALIDARG, "ReleaseFrame: foreign frame");
		return;
	}

	::AcquireSRWLockExclusive(&m_leaseLock);
	const LONG refs = ::ReadAcquire(&m_slotReferenceCounts[slot]);
	if (refs > 0)
	{
		::InterlockedDecrement(&m_slotReferenceCounts[slot]);
		if (refs == 1)
		{
			::InterlockedDecrement(&m_referencedSlotCount);
		}
		::WakeAllConditionVariable(&m_leaseChanged);
	}
	else
	{
		CheckHResult(E_UNEXPECTED, "ReleaseFrame: already released");
	}
	::ReleaseSRWLockExclusive(&m_leaseLock);
}

// =============================================================================
// 오류 / 콜백 통지
// =============================================================================

// =============================================================================
// getter / setter
// =============================================================================

bool D3D11NvDecoder_Impl::IsFaulted() const
{
	return ::ReadAcquire(&m_faulted) == TRUE;
}

bool D3D11NvDecoder_Impl::IsSlotReferenced(uint32_t slot) const
{
	if (slot >= kMaxOutputSlotCount)
	{
		return false;
	}

	return ::ReadAcquire(&m_slotReferenceCounts[slot]) > 0;
}

// 렌더러가 공유 출력 텍스처를 한 번씩 열어 등록할 수 있도록 풀 정보를 반환한다.
// 픽셀 복사나 핸들 소유권 이전은 하지 않는다. legacy 핸들이므로 소비자가 CloseHandle하면 안 된다.
// 프레임 콜백 안이나 파싱이 정지된 상태에서 호출해야 풀 재생성과 겹치지 않는다.
bool D3D11NvDecoder_Impl::GetSharedOutputPool(D3D11NvDecoder::SharedOutputPool& pool) const
{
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
		if (!m_outputFrames[i].sharedHandle)
		{
			return false;
		}

		// 핸들 값만 빌려준다. 소비자는 자신의 디바이스에서 열어 텍스처 참조를 확보한다.
		pool.handles[i] = m_outputFrames[i].sharedHandle;
	}

	// 유효한 핸들 개수와 풀 세대를 전달한다. 세대가 바뀌면 소비자는 풀을 다시 등록해야 한다.
	pool.count = m_outputSlotCount;
	pool.generation = m_outputPoolGeneration;

	return true;
}

// 이미 AcquireFrame한 출력 슬롯의 참조를 하나 추가해 콜백 밖에서도 프레임을 유지한다.
// 픽셀 복사나 COM AddRef가 아니라 슬롯 재사용을 막는 참조다.
// 성공한 호출마다 원래 Frame 포인터로 ReleaseFrame을 한 번 호출해야 한다.
bool D3D11NvDecoder_Impl::RetainFrame(const Frame& frame)
{
	const uint32_t slot = frame.slot;

	// ReleaseFrame과 검사/증가를 직렬화해 마지막 반납과 참조 추가가 엇갈리지 않게 한다.
	::AcquireSRWLockExclusive(&m_leaseLock);

	// 슬롯 범위를 먼저 확인해 아래 배열 접근이 유효한지 보장한다.
	const bool valid = slot < m_outputSlotCount &&
		// 이 디코더가 보관한 원본 Frame만 허용한다. 구조체를 복사한 사본은 허용하지 않는다.
		&frame == &m_outputFrames[slot] &&
		// 현재 출력 풀에 속하는 프레임인지 확인한다.
		frame.poolGeneration == m_outputPoolGeneration &&
		// 이미 획득한 프레임만 유지할 수 있다. 반납이 끝난 슬롯을 다시 획득하는 함수가 아니다.
		::ReadAcquire(&m_slotReferenceCounts[slot]) > 0;

	// 기존 참조가 있으므로 참조 중인 슬롯의 총개수는 바꾸지 않고, 이 슬롯의 참조 수만 늘린다.
	if (valid)
	{
		::InterlockedIncrement(&m_slotReferenceCounts[slot]);
	}

	::ReleaseSRWLockExclusive(&m_leaseLock);

	// true일 때만 추가 참조를 확보했으며, 호출자에게 반납 책임이 생긴다.
	return valid;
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

void D3D11NvDecoder_Impl::EnterFaultedState(
	NvDecErrorCode errorCode,
	HRESULT detail,
	const char* operation,
	std::source_location location)
{
	NvDecErrorCode reportedCode = errorCode;

	{
		std::lock_guard<std::mutex> lock(m_errorMutex);

		if (::ReadAcquire(&m_faulted) != FALSE)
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
		::InterlockedExchange(&m_faulted, TRUE);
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
