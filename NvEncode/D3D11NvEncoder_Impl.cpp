#include "pch.h"

#include <cstdint> // for std::int32_t, std::uint16_t, std::uint32_t, std::uint64_t, std::uint8_t
#include "D3D11NvEncoder_Impl.h"
#include "D3D11NvEncoder.h"   // for NVENC_SHARED_INPUT_MUTEX_*

// ID3D11Device1::OpenSharedResource1 과 IDXGIKeyedMutex 를 쓴다.
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include "../../D3D11EngineInterface/ID3D11ImmediateContextGate.h"
#include "D3D11VideoProcessorNV12.h"
#include "EncodeCompletionThread.h"
#include "EncodeThread.h"
#include "EncodeFrameQueue.h"

#include <new> // for std::bad_alloc
#include <memory> // for std::make_unique
#include <utility> // for std::move
#include <mutex> // for std::lock_guard, std::unique_lock, std::mutex
#include <chrono> // for std::chrono::steady_clock, std::chrono::milliseconds, std::chrono::duration_cast
#include <cstring> // for std::memcpy, std::memset
#include <limits> // for std::numeric_limits
#include <bit> // for std::has_single_bit

namespace
{
	// async 파이프라인이 성립하는 최소 버퍼 수량.
	constexpr std::uint32_t kMinEncodeBufferCount = 2U;

	inline std::uint32_t WrapRingIndex(std::uint32_t sequence, std::uint32_t bufferCount) noexcept
	{
		return sequence & (bufferCount - 1);
	}

	// 저지연 기본값: VBV 를 1 프레임 분량으로 잡는다.
	// 이보다 크면 복잡한 장면에서 프레임 하나가 부풀어 전송이 늦어지고,
	// 작으면 화질이 과하게 떨어진다.
	std::uint32_t ComputeSingleFrameVbvBits(std::uint32_t bitrateBps, std::uint32_t fpsNum, std::uint32_t fpsDen)
	{
		if (bitrateBps == 0 || fpsNum == 0 || fpsDen == 0)
		{
			return 0;
		}

		const std::uint64_t bits =
			(static_cast<std::uint64_t>(bitrateBps) * static_cast<std::uint64_t>(fpsDen))
			/ static_cast<std::uint64_t>(fpsNum);

		return static_cast<std::uint32_t>(bits);
	}
}

D3D11NvEncoder_Impl::D3D11NvEncoder_Impl() = default;

D3D11NvEncoder_Impl::~D3D11NvEncoder_Impl()
{
	Destroy();
}

bool D3D11NvEncoder_Impl::Initialize(
	ID3D11Device* device,
	const NvEncConfig& config,
	ID3D11ImmediateContextGate* contextGate)
{
	// 시작한 세션은 먼저 Destroy해야 한다.
	if (m_inputSessionStarted)
	{
		return false;
	}

	ClearError();

	if (!ValidateInitializeArguments(device, config))
	{
		return false;
	}

	// 임시 COM 참조 device 를 생성
	Microsoft::WRL::ComPtr<ID3D11Device> retainedDevice = device;

	Destroy();
	ClearError();
	m_faulted.store(false);

	// 이 람다는 context gate를 보유하지 않은 위치에서만 호출한다.
	const auto fail = [this](HRESULT hr, const char* operation)
		{
			CheckHResult(hr, operation);
			Destroy();
			return false;
		};

	try
	{
		m_D3D11Device = std::move(retainedDevice);
		m_D3D11Device->GetImmediateContext(m_D3D11Context.ReleaseAndGetAddressOf());

		m_contextGate = contextGate;
		m_userConfig = config;
		m_width = config.width;
		m_height = config.height;
		m_encodeSlotCount = config.encodeSlotCount;

		m_timestamp = 0;
		m_inputSequence = 0;
		m_outputSequence = 0;
		m_pendingFrameCount = 0;

		m_forceKeyFrame.store(false);
		m_acceptingFrames.store(false);
		m_completionStopping.store(false);

		bool resourcesCreated = false;

		{
			D3D11ImmediateContextGuard contextGuard(m_contextGate);
			resourcesCreated = CreateEncoderResources();
		}

		// gate를 해제한 뒤 Destroy가 포함된 실패 처리를 호출한다.
		if (!resourcesCreated)
		{
			return fail(E_FAIL, "CreateEncoderResources");
		}

		if (!CreateInputQueue())
		{
			return fail(E_FAIL, "CreateInputQueue");
		}

		return true;
	}
	catch (const std::bad_alloc&)
	{
		// 스택 해제로 context guard가 해제된 후 이 경로로 들어온다.
		return fail(E_OUTOFMEMORY, "Initialize: allocation");
	}
}

void D3D11NvEncoder_Impl::Destroy()
{
	StopEncodeThread();
	DestroyInputQueue();

	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		DestroyEncoderResources();
	}

	m_D3D11Context.Reset();
	m_D3D11Device.Reset();
	m_contextGate = nullptr;

	m_frameReleaseCallback = nullptr;
	m_frameReleaseUserData = nullptr;

	m_encodedPacketCallback = nullptr;
	m_encodedPacketCallbackUserData = nullptr;

	m_errorCallback = nullptr;
	m_errorCallbackUserData = nullptr;

	m_inputSessionStarted = false;
	m_acceptingFrames.store(false);
}

bool D3D11NvEncoder_Impl::RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count)
{
	if (m_inputSessionStarted || m_encodeThread || IsFaulted())
	{
		return false;
	}

	ClearError();

	try
	{
		if (!sharedHandles || count == 0 ||
			!m_encoderHandle ||
			!m_D3D11Device ||
			!m_slots || !m_slots[0].bgraTexture)
		{
			return CheckHResult(E_INVALIDARG, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
		}

		Microsoft::WRL::ComPtr<ID3D11Device1> device1;

		HRESULT hr = m_D3D11Device->QueryInterface(IID_PPV_ARGS(device1.GetAddressOf()));
		if (!CheckHResult(hr, "QueryInterface: ID3D11Device1", NvEncErrorCode::SharedInputFailed))
		{
			return false;
		}

		auto inputs = std::make_unique<NvEncSharedInput[]>(count);

		D3D11_TEXTURE2D_DESC expected = {};
		m_slots[0].bgraTexture->GetDesc(&expected);

		for (std::uint32_t i = 0; i < count; ++i)
		{
			if (!sharedHandles[i] || sharedHandles[i] == INVALID_HANDLE_VALUE)
			{
				return CheckHResult(E_INVALIDARG, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
			}

			hr = device1->OpenSharedResource1(sharedHandles[i], IID_PPV_ARGS(inputs[i].texture.GetAddressOf()));
			if (!CheckHResult(hr, "OpenSharedResource1", NvEncErrorCode::SharedInputFailed))
			{
				return false;
			}

			D3D11_TEXTURE2D_DESC actual = {};
			inputs[i].texture->GetDesc(&actual);
			const bool compatible = actual.Width == expected.Width && actual.Height == expected.Height
				&& actual.Format == expected.Format && actual.MipLevels == 1 && actual.ArraySize == 1
				&& actual.SampleDesc.Count == expected.SampleDesc.Count
				&& actual.SampleDesc.Quality == expected.SampleDesc.Quality
				&& (actual.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0;

			if (!compatible)
			{
				return CheckHResult(E_INVALIDARG, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
			}

			hr = inputs[i].texture->QueryInterface(IID_PPV_ARGS(inputs[i].mutex.GetAddressOf()));
			if (!CheckHResult(hr, "QueryInterface: IDXGIKeyedMutex", NvEncErrorCode::SharedInputFailed))
			{
				return false;
			}
		}

		// 모두 성공한 뒤 교체하여 실패 시 기존 등록을 유지한다.
		m_sharedInputs = std::move(inputs);
		m_sharedInputCount = count;

		return true;
	}
	catch (const std::bad_alloc&)
	{
		return CheckHResult(E_OUTOFMEMORY, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
	}
}

bool D3D11NvEncoder_Impl::StartEncodeThread()
{
    if (IsFaulted() || m_inputSessionStarted)
    {
        return false;
    }

    ClearError();

    if (!IsInitialized() || !m_inputQueue->IsRunning()
        || !m_frameReleaseCallback || m_sharedInputCount == 0)
    {
        return CheckHResult(E_UNEXPECTED, "StartEncodeThread: prerequisites");
    }

    // 스레드를 만들기 전에 콜백 등록을 닫는다. 실패한 시작도 재초기화가 필요하다.
    m_inputSessionStarted = true;
    try
    {
        if (!CreateEncodeCompletionThread())
        {
            CheckHResult(E_FAIL, "CreateEncodeCompletionThread");
            EnterFaultedState(NvEncErrorCode::EncoderFaulted);
            StopEncodeThread();

            return false;
        }

        m_encodeThread = std::make_unique<EncodeThread>();
        m_acceptingFrames.store(true);

        if (!m_encodeThread->Initialize(m_inputQueue.get(), this))
        {
            CheckHResult(E_FAIL, "EncodeThread.Initialize");
            EnterFaultedState(NvEncErrorCode::EncoderFaulted);
            StopEncodeThread();

            return false;
        }

        return true;
    }
    catch (const std::bad_alloc&)
    {
        CheckHResult(E_OUTOFMEMORY, "StartEncodeThread");
        EnterFaultedState(NvEncErrorCode::EncoderFaulted, E_OUTOFMEMORY);
        StopEncodeThread();

        return false;
    }
}

void D3D11NvEncoder_Impl::StopEncodeThread()
{
	// 호스트는 새 제출을 차단하고 진행 중인 EnqueueFrame 호출을 끝낸다.
	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);
		m_acceptingFrames.store(false);
	}

	// 슬롯을 기다리는 제출 워커를 깨운다.
	m_pendingCv.notify_all();

	if (m_inputQueue)
	{
		// 입력을 기다리는 제출 워커를 깨우고 대기 입력을 반납한다.
		m_inputQueue->Shutdown();
	}

	if (m_encodeThread)
	{
		m_encodeThread->Shutdown();
		m_encodeThread.reset();
	}

	// 입력 제출이 끝난 뒤 정상 상태에서만 남은 출력을 회수한다.
	if (m_encodeCompletionThread && !IsFaulted())
	{
		if (!Flush())
		{
			EnterFaultedState(NvEncErrorCode::EncoderFaulted);
		}
	}

	DestroyEncodeCompletionThread();
}

bool D3D11NvEncoder_Impl::EnqueueFrame(const NvEncInputFrame& frame)
{
	if (!m_encoderHandle || !m_inputQueue || !m_inputSessionStarted || !m_encodeThread
		|| !m_frameReleaseCallback || frame.inputToken == 0 || frame.sourceSlotId < 0
		|| !m_acceptingFrames.load() || IsFaulted())
	{
		return false;
	}

	if (static_cast<std::uint64_t>(frame.sourceSlotId) >= m_sharedInputCount)
	{
		return false;
	}

	return m_inputQueue->EnqueueFrame(frame);
}

void D3D11NvEncoder_Impl::SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData)
{
    if (m_inputSessionStarted)
    {
        return;
    }

    m_encodedPacketCallback = callback;
    m_encodedPacketCallbackUserData = userData;
}

void D3D11NvEncoder_Impl::SetErrorCallback(ErrorCallback callback, void* userData)
{
    if (m_inputSessionStarted)
    {
        return;
    }

    m_errorCallback = callback;
    m_errorCallbackUserData = userData;
}

void D3D11NvEncoder_Impl::SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData)
{
    if (m_inputSessionStarted)
    {
        return;
    }

    m_frameReleaseCallback = callback;
    m_frameReleaseUserData = userData;
}

void D3D11NvEncoder_Impl::RequestKeyFrame() noexcept
{
	m_forceKeyFrame.store(true);
}

bool D3D11NvEncoder_Impl::WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const
{
    std::unique_lock<std::mutex> lock(m_pendingMutex);

    const bool signaled = m_pendingCv.wait_for(
		lock,
        std::chrono::milliseconds(timeoutMilliseconds),
        [this] 
		{ 
			return m_pendingFrameCount == 0 || IsFaulted(); 
		});

    return signaled && !IsFaulted() && m_pendingFrameCount == 0;
}

void D3D11NvEncoder_Impl::GetConfig(NvEncConfig& config) const noexcept
{
	config = m_userConfig;
}

std::uint32_t D3D11NvEncoder_Impl::GetPendingFrameCount() const
{
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    return m_pendingFrameCount;
}

bool D3D11NvEncoder_Impl::IsFaulted() const noexcept
{
    return m_faulted.load();
}

NvEncErrorCode D3D11NvEncoder_Impl::GetLastError() const noexcept
{
    return m_lastError.load();
}

NvEncErrorInfo D3D11NvEncoder_Impl::GetLastErrorInfo() const
{
	std::lock_guard<std::mutex> lock(m_pendingMutex);

	return m_lastErrorInfo;
}

void D3D11NvEncoder_Impl::UnregisterSharedInputPool()
{
	m_sharedInputs.reset();
	m_sharedInputCount = 0;
}

HRESULT D3D11NvEncoder_Impl::StageFrameFromSharedSlot(std::uint32_t sourceSlot, std::uint32_t encodeSlot)
{
	if (!m_encoderHandle)
	{
		return E_UNEXPECTED;
	}

	if (!m_D3D11Device ||
		!m_D3D11Context ||
		!m_sharedInputs ||
		!m_slots)
	{
		return E_POINTER;
	}

	if (sourceSlot >= m_sharedInputCount)
	{
		return E_INVALIDARG;
	}

	if (!CanSubmitFrame())
	{
		return S_FALSE;
	}


	if (encodeSlot >= m_encodeSlotCount)
	{
		return E_UNEXPECTED;
	}

	ID3D11Texture2D* source = m_sharedInputs[sourceSlot].texture.Get();
	ID3D11Texture2D* destination = m_slots[encodeSlot].bgraTexture.Get();
	IDXGIKeyedMutex* mutex = m_sharedInputs[sourceSlot].mutex.Get();

	if (!source || !destination || !mutex)
	{
		return E_POINTER;
	}

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(NVENC_SHARED_INPUT_MUTEX_TIMEOUT_MS);
    
	for (;;)
    {
        if (!m_acceptingFrames.load() || IsFaulted())
        {
            return S_FALSE;
        }

        const HRESULT acquired = mutex->AcquireSync(NVENC_SHARED_INPUT_MUTEX_KEY, 1);
        if (acquired == S_OK)
        {
            break;
        }

        if (acquired == WAIT_ABANDONED)
        {
            return HRESULT_FROM_WIN32(WAIT_ABANDONED);
        }

        if (acquired != WAIT_TIMEOUT)
        {
            return FAILED(acquired) ? acquired : E_FAIL;
        }

        if (std::chrono::steady_clock::now() >= deadline)
        {
            return S_FALSE;
        }
    }

	{
		D3D11ImmediateContextGuard guard(m_contextGate);
		m_D3D11Context->CopyResource(destination, source);
		// GPU 명령 제출이다. CPU에서 복사 완료를 기다리는 것은 아니다.
		m_D3D11Context->Flush();
	}

	const HRESULT released = mutex->ReleaseSync(NVENC_SHARED_INPUT_MUTEX_KEY);

	if (released != S_OK)
	{
		return FAILED(released) ? released : E_FAIL;
	}

	return m_D3D11Device->GetDeviceRemovedReason();
}

void D3D11NvEncoder_Impl::HandleSharedInputFailure(HRESULT hr)
{
    CheckHResult(hr, "StageFrameFromSharedSlot", NvEncErrorCode::SharedInputFailed);
    EnterFaultedState(NvEncErrorCode::SharedInputFailed, hr);
}

bool D3D11NvEncoder_Impl::SubmitFrame(std::uint32_t encodeSlot, std::uint64_t frameId)
{
    if (!CanSubmitFrame())
    {
        return false;
    }

    if (encodeSlot >= m_encodeSlotCount || encodeSlot != GetInputSlotIndex())
    {
        EnterFaultedState(NvEncErrorCode::SlotRingCorrupted);
        return false;
    }

    bool occupied = false;
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        occupied = m_slots[encodeSlot].pending.submitted;
    }

    if (occupied)
    {
        EnterFaultedState(NvEncErrorCode::SlotRingCorrupted);
        return false;
    }

    const HRESULT converted = m_converter ? m_converter->Convert(encodeSlot) : E_UNEXPECTED;
    if (!CheckHResult(converted, "VideoProcessor.Convert"))
    {
        EnterFaultedState(NvEncErrorCode::EncoderFaulted);
        return false;
    }

    if (!MapInputResource(encodeSlot))
    {
        EnterFaultedState(NvEncErrorCode::EncoderFaulted);
        return false;
    }

    if (!EncodePicture(encodeSlot))
    {
        // 드라이버가 입력을 보유할 수 있으므로 여기서 Unmap/재사용하지 않는다.
        EnterFaultedState(NvEncErrorCode::EncoderFaulted);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        // 제출 중 오류가 발생해도 수락된 입력은 종료 시 정리할 수 있게 기록한다.
        m_slots[encodeSlot].pending = { frameId, true };
        ++m_inputSequence;
        ++m_pendingFrameCount;
    }

    m_pendingCv.notify_all();

    return true;
}

bool D3D11NvEncoder_Impl::IsInitialized() const noexcept
{
    // 입력 큐는 모든 인코딩 자원 생성에 성공한 뒤 마지막으로 만든다.
    // 수명 제어 호출과 직렬화해서 사용한다. 실행·정지 이력과는 별개다.
    return m_encoderHandle != nullptr && m_inputQueue != nullptr;
}

bool D3D11NvEncoder_Impl::CanSubmitFrame() const
{
    return m_encoderHandle && m_slots && m_acceptingFrames.load()
        && !IsFaulted() && GetPendingFrameCount() < m_encodeSlotCount;
}

bool D3D11NvEncoder_Impl::WaitForInputSlot()
{
	std::unique_lock<std::mutex> lock(m_pendingMutex);

	m_pendingCv.wait(lock, [this]
		{
			return !m_acceptingFrames.load()
				|| IsFaulted()
				|| m_pendingFrameCount < m_encodeSlotCount;
		});

	return m_acceptingFrames.load() && !IsFaulted();
}

bool D3D11NvEncoder_Impl::LoadNvEncApi()
{
	// NVENC API Function Table 을 로드한다.
	std::uint32_t version = 0;
	std::uint32_t currentVersion = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
	if (!CheckNvEncodeApi(NvEncodeAPIGetMaxSupportedVersion(&version), "NvEncodeAPIGetMaxSupportedVersion"))
	{
		return false;
	}

	if (currentVersion > version)
	{
		CheckNvEncodeApi(NV_ENC_ERR_INVALID_VERSION, "LoadNvEncApi: version");
		return false;
	}

	m_nvenc.version = NV_ENCODE_API_FUNCTION_LIST_VER;

	return CheckNvEncodeApi(NvEncodeAPICreateInstance(&m_nvenc), "NvEncodeAPICreateInstance");
}

bool D3D11NvEncoder_Impl::OpenEncodeSession()
{
	// D3D11 Texture 를 사용하므로
	// D3D11 Device 기반 Encoder Session 생성

	if (!m_nvenc.nvEncOpenEncodeSessionEx)
	{
		CheckHResult(E_UNEXPECTED, "OpenEncodeSession");
		return false;
	}

	NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sessionParams = {};
	sessionParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
	sessionParams.device = m_D3D11Device.Get();
	sessionParams.deviceType = NV_ENC_DEVICE_TYPE::NV_ENC_DEVICE_TYPE_DIRECTX;
	sessionParams.apiVersion = NVENCAPI_VERSION;
	void* hEncoder = nullptr;

	if (!CheckNvEncodeApi(m_nvenc.nvEncOpenEncodeSessionEx(&sessionParams, &hEncoder), "nvEncOpenEncodeSessionEx"))
	{
		return false;
	}

	m_encoderHandle = hEncoder;
	return true;
}

bool D3D11NvEncoder_Impl::CreateEncoderResources()
{
	const auto fail = [this](const char* operation)
		{
			return CheckHResult(E_FAIL, operation);
		};

	if (!LoadNvEncApi())
	{
		return fail("LoadNvEncApi");
	}

	if (!OpenEncodeSession())
	{
		return fail("OpenEncodeSession");
	}

	if (!InitializeEncoder())
	{
		return fail("InitializeEncoder");
	}

	if (!CreateEncodeSlots())
	{
		return fail("CreateEncodeSlots");
	}

	if (!CreateBGRAToNV12Converter())
	{
		return fail("CreateBGRAToNV12Converter");
	}

	if (!CreateCompletionEvents())
	{
		return fail("CreateCompletionEvents");
	}

	if (!CreateBitstreamBuffers())
	{
		return fail("CreateBitstreamBuffers");
	}

	if (!CreateInputTextures())
	{
		return fail("CreateInputTextures");
	}

	return true;
}

void D3D11NvEncoder_Impl::DestroyEncoderResources()
{
	// NVENC 자원은 세션이 살아 있을 때 해제한다.
	DestroyMappedInputBuffers();
	DestroyRegisteredResources();
	DestroyBitstreamBuffers();
	DestroyCompletionEvents();
	DestroyEncoder();

	// 세션 정리가 끝날 때까지 입력 텍스처의 COM 참조를 유지한다.
	DestroyBGRAToNV12Converter();
	DestroyInputTextures();
	DestroyEncodeSlots();

	UnregisterSharedInputPool();
}

void D3D11NvEncoder_Impl::ApplyInitOnlyConfig(const NvEncConfig& config)
{
	// 초기화 시 고정된 저지연 H.264 설정을 적용한다.

	m_initParameters.presetGUID = NV_ENC_PRESET_P3_GUID;
	m_initParameters.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
	m_nvencConfig.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;

	NV_ENC_CONFIG_H264& h264 = m_nvencConfig.encodeCodecConfig.h264Config;
	h264.chromaFormatIDC = 1;
	h264.repeatSPSPPS = 1U;

	// 스트림에 색공간을 명시한다. 없으면 수신측이 추측하고 색이 틀어진다.
	// 컨버터가 RGB full range 를 BT.709 로 변환하므로 그에 맞춘다.
	h264.h264VUIParameters.videoSignalTypePresentFlag = 1;
	h264.h264VUIParameters.videoFullRangeFlag = 1;
	h264.h264VUIParameters.colourDescriptionPresentFlag = 1;
	h264.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
	h264.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
	h264.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;

	// B 프레임은 쓰지 않는다. 슬롯 하나에 출력 하나를 가정한 링 구조이고,
	// B 프레임은 NEED_MORE_INPUT 을 유발해 그 가정을 깬다.
	m_nvencConfig.frameIntervalP = 1;

	// 주기적 IDR을 사용한다.
	m_nvencConfig.gopLength = config.gopLengthFrames;
	h264.idrPeriod = config.gopLengthFrames;
	h264.enableIntraRefresh = 0;
	h264.intraRefreshPeriod = 0;
	h264.intraRefreshCnt = 0;

	m_initParameters.encodeGUID = NV_ENC_CODEC_H264_GUID;
	m_initParameters.encodeWidth = config.width;
	m_initParameters.encodeHeight = config.height;
	m_initParameters.darWidth = config.width;
	m_initParameters.darHeight = config.height;
	m_initParameters.maxEncodeWidth = config.width;
	m_initParameters.maxEncodeHeight = config.height;
	m_initParameters.enablePTD = 1;
	m_initParameters.reportSliceOffsets = 0;
	m_initParameters.enableSubFrameWrite = 0;
	m_initParameters.enableMEOnlyMode = false;
	m_initParameters.enableOutputInVidmem = false;
	m_initParameters.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
}

void D3D11NvEncoder_Impl::ApplyRateControlConfig(const NvEncConfig& config)
{
	m_initParameters.frameRateNum = config.frameRateNumerator;
	m_initParameters.frameRateDen = config.frameRateDenominator;
	NV_ENC_RC_PARAMS& rc = m_nvencConfig.rcParams;
	rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
	rc.averageBitRate = config.averageBitrateBps;
	rc.maxBitRate = config.averageBitrateBps;
	// 비트레이트와 FPS로 한 프레임 분량의 VBV를 계산한다.
	const std::uint32_t bits = ComputeSingleFrameVbvBits(config.averageBitrateBps, config.frameRateNumerator, config.frameRateDenominator);
	rc.vbvBufferSize = bits > 0U ? bits : 1U;
	rc.vbvInitialDelay = rc.vbvBufferSize;
	rc.lowDelayKeyFrameScale = 1;
	// 프리셋의 선택 기능을 명시적으로 비활성화한다.
	rc.enableMinQP = 0;
	rc.enableMaxQP = 0;
	rc.minQP = {};
	rc.maxQP = {};
	rc.constQP = {};
	rc.targetQuality = 0;
	rc.targetQualityLSB = 0;
	rc.enableAQ = 0;
	rc.enableTemporalAQ = 0;
	rc.aqStrength = 0;
	rc.enableLookahead = 0;
	rc.lookaheadDepth = 0;
}

bool D3D11NvEncoder_Impl::InitializeEncoder()
{
	// 설정을 NVENC 파라메터로 옮기고 Encoder 를 생성한다.
	if (!m_encoderHandle)
	{
		CheckHResult(E_UNEXPECTED, "InitializeEncoder");
		return false;
	}

	std::memset(&m_initParameters, 0, sizeof(m_initParameters));
	std::memset(&m_nvencConfig, 0, sizeof(m_nvencConfig));

	// 프리셋 기본값을 먼저 깔고 그 위에 우리 설정을 덮는다.
	// 여기서 채워지는 값 중 우리가 건드리지 않는 것들(모션 추정, 엔트로피 코딩 등)은
	// 프리셋의 판단을 그대로 쓴다.
	NV_ENC_PRESET_CONFIG presetConfig = {};
	presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
	presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;

	if (!CheckNvEncodeApi(m_nvenc.nvEncGetEncodePresetConfigEx(
		m_encoderHandle,
		NV_ENC_CODEC_H264_GUID,
		NV_ENC_PRESET_P3_GUID,
		NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY,
		&presetConfig), "nvEncGetEncodePresetConfigEx"))
	{
		return false;
	}

	std::memcpy(&m_nvencConfig, &presetConfig.presetCfg, sizeof(NV_ENC_CONFIG));
	m_nvencConfig.version = NV_ENC_CONFIG_VER;

	m_initParameters.version = NV_ENC_INITIALIZE_PARAMS_VER;
	m_initParameters.encodeConfig = &m_nvencConfig;

	ApplyInitOnlyConfig(m_userConfig);
	ApplyRateControlConfig(m_userConfig);

	const std::int32_t asyncSupport = GetCapabilityValue(
		NV_ENC_CODEC_H264_GUID, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT);
	if (asyncSupport < 0)
	{
		return false;
	}
	m_initParameters.enableEncodeAsync = static_cast<std::uint32_t>(asyncSupport);

	return CheckNvEncodeApi(m_nvenc.nvEncInitializeEncoder(m_encoderHandle, &m_initParameters), "nvEncInitializeEncoder");
}

void D3D11NvEncoder_Impl::DestroyEncoder()
{
	// NVENC Encoder 리소스를 해제한다.
	if (!m_encoderHandle)
	{
		return;
	}

	CheckNvEncodeApi(m_nvenc.nvEncDestroyEncoder(m_encoderHandle), "nvEncDestroyEncoder");
	m_encoderHandle = nullptr;
}

bool D3D11NvEncoder_Impl::CreateEncodeSlots()
{
	m_slots = std::make_unique<NvEncSlot[]>(m_encodeSlotCount);

	return true;
}

void D3D11NvEncoder_Impl::DestroyEncodeSlots()
{
	m_slots.reset();
	m_packetBuffer = {};

	m_pendingFrameCount = 0;
	m_inputSequence = 0;
	m_outputSequence = 0;
}

bool D3D11NvEncoder_Impl::CreateCompletionEvents()
{
	// 비동기로 처리되는 NVENC Encode 완료 이벤트를 통지 받기 위한
	// 이벤트를 생성 후 NVENC 에 Register 한다.

	if (!m_encoderHandle || !m_slots)
	{
		CheckHResult(E_UNEXPECTED, "CreateCompletionEvents");
		return false;
	}

	if (m_initParameters.enableEncodeAsync == 0U)
	{
		return true;
	}

	// 슬롯마다 완료 이벤트를 만들어 NVENC 에 등록한다

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		// 이벤트 생성
		m_slots[i].completionEvent = ::CreateEvent(nullptr, FALSE, FALSE, nullptr);

		if (!m_slots[i].completionEvent)
		{
			const DWORD error = ::GetLastError();
			CheckHResult(error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL, "CreateEvent");
			DestroyCompletionEvents();
			return false;
		}

		// NVENC 등록
		NV_ENC_EVENT_PARAMS eventParams = { NV_ENC_EVENT_PARAMS_VER };
		eventParams.completionEvent = m_slots[i].completionEvent;

		if (!CheckNvEncodeApi(m_nvenc.nvEncRegisterAsyncEvent(m_encoderHandle, &eventParams), "nvEncRegisterAsyncEvent"))
		{
			::CloseHandle(m_slots[i].completionEvent);
			m_slots[i].completionEvent = nullptr;
			DestroyCompletionEvents();
			return false;
		}
	}

	m_eosCompletionEvent = ::CreateEvent(nullptr, FALSE, FALSE, nullptr);
	if (!m_eosCompletionEvent)
	{
		const DWORD error = ::GetLastError();
		CheckHResult(error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL, "CreateEvent");
		DestroyCompletionEvents();
		return false;
	}

	NV_ENC_EVENT_PARAMS eosEventParams = { NV_ENC_EVENT_PARAMS_VER };
	eosEventParams.completionEvent = m_eosCompletionEvent;
	if (!CheckNvEncodeApi(m_nvenc.nvEncRegisterAsyncEvent(m_encoderHandle, &eosEventParams), "nvEncRegisterAsyncEvent"))
	{
		::CloseHandle(m_eosCompletionEvent);
		m_eosCompletionEvent = nullptr;
		DestroyCompletionEvents();
		return false;
	}

	return true;
}

void D3D11NvEncoder_Impl::DestroyCompletionEvents()
{
	// 종료 시점에 등록 되어있던 이벤트를 Unregister 하고
	// 이벤트 핸들을 삭제한다.
	//
	// 엔코더 핸들이 이미 사라진 경우에도 통째로 return 하면 안 된다.
	// Unregister만 건너뛰고 커널 핸들은 반드시 해제해야 한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (m_slots)
	{
		for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
		{
			HANDLE& completionEvent = m_slots[i].completionEvent;
			if (completionEvent)
			{
				if (canCallNvEnc)
				{
					NV_ENC_EVENT_PARAMS eventParams = { NV_ENC_EVENT_PARAMS_VER };
					eventParams.completionEvent = completionEvent;
					CheckNvEncodeApi(m_nvenc.nvEncUnregisterAsyncEvent(m_encoderHandle, &eventParams), "nvEncUnregisterAsyncEvent");
				}

				::CloseHandle(completionEvent);
				completionEvent = nullptr;
			}
		}

	}

	if (m_eosCompletionEvent)
	{
		if (canCallNvEnc)
		{
			NV_ENC_EVENT_PARAMS eventParams = { NV_ENC_EVENT_PARAMS_VER };
			eventParams.completionEvent = m_eosCompletionEvent;
			CheckNvEncodeApi(m_nvenc.nvEncUnregisterAsyncEvent(m_encoderHandle, &eventParams), "nvEncUnregisterAsyncEvent");
		}
		::CloseHandle(m_eosCompletionEvent);
		m_eosCompletionEvent = nullptr;
	}
}

void D3D11NvEncoder_Impl::DestroyMappedInputBuffers()
{
	// Input Buffer 해제
	// Map 되어 있는 리소스가 있다면 해제 해준다.
	// 세션이 있으면 핸들을 반납한다. 슬롯 배열은 마지막에 별도로 해제한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (!m_slots)
	{
		return;
	}

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		NV_ENC_INPUT_PTR& mappedInputBuffer = m_slots[i].mappedInput;
		if (mappedInputBuffer)
		{
			if (canCallNvEnc)
			{
				CheckNvEncodeApi(m_nvenc.nvEncUnmapInputResource(m_encoderHandle, mappedInputBuffer), "nvEncUnmapInputResource", NvEncErrorCode::OutputUnmapFailed);
			}
			mappedInputBuffer = nullptr;
		}
	}

}

bool D3D11NvEncoder_Impl::CreateBitstreamBuffers()
{
	// NVENC Encode 결과를 저장하기 위한 Output Buffer 생성
	if (!m_encoderHandle || !m_slots)
	{
		CheckHResult(E_UNEXPECTED, "CreateBitstreamBuffers");
		return false;
	}

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		// Output Buffer 생성
		NV_ENC_CREATE_BITSTREAM_BUFFER bitstreamBufferParams = { NV_ENC_CREATE_BITSTREAM_BUFFER_VER };
		if (!CheckNvEncodeApi(m_nvenc.nvEncCreateBitstreamBuffer(m_encoderHandle, &bitstreamBufferParams), "nvEncCreateBitstreamBuffer"))
		{
			DestroyBitstreamBuffers();
			return false;
		}
		m_slots[i].bitstream = bitstreamBufferParams.bitstreamBuffer;
	}

	return true;
}

void D3D11NvEncoder_Impl::DestroyBitstreamBuffers()
{
	// Output Buffer 리소스 해제
	// 세션이 있으면 핸들을 반납한다. 슬롯 배열은 마지막에 별도로 해제한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (!m_slots)
	{
		return;
	}

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		NV_ENC_OUTPUT_PTR& bitstreamBuffer = m_slots[i].bitstream;
		if (bitstreamBuffer)
		{
			if (canCallNvEnc)
			{
				CheckNvEncodeApi(m_nvenc.nvEncDestroyBitstreamBuffer(m_encoderHandle, bitstreamBuffer), "nvEncDestroyBitstreamBuffer");
			}
			bitstreamBuffer = nullptr;
		}
	}

}

void D3D11NvEncoder_Impl::DestroyRegisteredResources()
{
	// NVENC 내부에서 관리하는 Registered 리소스 해제
	// 세션이 있으면 핸들을 반납한다. 슬롯 배열은 마지막에 별도로 해제한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (!m_slots)
	{
		return;
	}

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		NV_ENC_REGISTERED_PTR& registeredResource = m_slots[i].registeredResource;
		if (registeredResource)
		{
			if (canCallNvEnc)
			{
				CheckNvEncodeApi(m_nvenc.nvEncUnregisterResource(m_encoderHandle, registeredResource), "nvEncUnregisterResource");
			}
			registeredResource = nullptr;
		}
	}

}

bool D3D11NvEncoder_Impl::CreateInputTextures()
{
	// NVENC 는 NV12 와 같은 특수 타입의 데이터만 Input 으로 받을 수 있다.
	// 버퍼풀 수량 만큼의 BGRA, NV12 D3D11 Texture2D 를 생성 하고
	// BGRA 버퍼는 Encoding 전 BGRA -> NV12 변환을 위한 전처리 버퍼로 사용하기 위해 설정하고
	// NV12 버퍼는 BGRA -> NV12 변환이 끝난 결과를 저장하며 NVENC 에게
	// Input 으로 사용하겠다는 의도로 RegisterInputResources 한다.
	// 또한 BGRA -> NV12 변환은 D3D11VideoProcessorNV12 에서 수행되므로
	// D3D11VideoProcessorNV12 에 Input, Output Buffer 로 설정한다.
	// 이렇게 하여 BGRA -> NV12 변환된 텍스쳐를 그대로 Encode Input 으로 사용 가능하게 된다.

	if (!m_encoderHandle || !m_D3D11Device || !m_slots)
	{
		return CheckHResult(E_UNEXPECTED, "CreateInputTextures: resources");
	}

	HRESULT hr = S_OK;

	// BGRA 타입 D3D11Texture2D 생성
	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		D3D11_TEXTURE2D_DESC texDesc = {};
		texDesc.Width = GetMaxEncodeWidth();
		texDesc.Height = GetMaxEncodeHeight();
		texDesc.MipLevels = 1;
		texDesc.ArraySize = 1;
		texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		texDesc.SampleDesc.Count = 1;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

		hr = m_D3D11Device->CreateTexture2D(&texDesc, nullptr, m_slots[i].bgraTexture.ReleaseAndGetAddressOf());
		if (FAILED(hr))
		{
			CheckHResult(hr, "CreateInputTextures");
			DestroyInputTextures();
			return false;
		}
	}

	// NV12 타입 D3D11Texture2D 생성
	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = GetMaxEncodeWidth();
		desc.Height = GetMaxEncodeHeight();
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = GetD3D11Format(GetPixelFormat());
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		desc.CPUAccessFlags = 0;

		hr = m_D3D11Device->CreateTexture2D(&desc, NULL, m_slots[i].nv12Texture.ReleaseAndGetAddressOf());

		if (FAILED(hr))
		{
			CheckHResult(hr, "CreateInputTextures");
			DestroyInputTextures();
			return false;
		}
	}

	// NVENC API 는 void* 기반이라 캐스팅을 위한 임시 inputFrames 버퍼 생성
	auto inputFrames = std::make_unique<void* []>(m_encodeSlotCount);
	auto bgraViews = std::make_unique<ID3D11Texture2D * []>(m_encodeSlotCount);
	auto nv12Views = std::make_unique<ID3D11Texture2D * []>(m_encodeSlotCount);
	if (!inputFrames)
	{
		DestroyInputTextures();
		return false;
	}

	// D3D11Texture 의 주소만 void* 캐스팅 해서 저장
	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		inputFrames[i] = m_slots[i].nv12Texture.Get();
		bgraViews[i] = m_slots[i].bgraTexture.Get();
		nv12Views[i] = m_slots[i].nv12Texture.Get();
	}

	// NVENC InputResource 로 등록
	if (!RegisterInputResources(inputFrames.get(), m_encodeSlotCount, NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX,
		GetMaxEncodeWidth(), GetMaxEncodeHeight(), GetMaxEncodeWidth(), GetPixelFormat()))
	{

		DestroyRegisteredResources();
		return false;
	}

	// D3D11VideoProcessorNV12 에게 BGRA -> NV12 변환 입력을 저장하게될 버퍼로 설정
	if (!SetConverterInputTextures(bgraViews.get(), m_encodeSlotCount))
	{

		DestroyRegisteredResources();
		return false;
	}

	// D3D11VideoProcessorNV12 에게 BGRA -> NV12 변환 결과를 저장하게될 버퍼로 설정
	if (!SetConverterOutputTextures(nv12Views.get(), m_encodeSlotCount))
	{

		DestroyRegisteredResources();
		return false;
	}

	return true;
}

void D3D11NvEncoder_Impl::DestroyInputTextures()
{
    if (!m_slots)
    {
        return;
    }
    for (std::uint32_t i = 0; i < m_encodeSlotCount; ++i)
    {
        m_slots[i].bgraTexture.Reset();
        m_slots[i].nv12Texture.Reset();
    }
}

bool D3D11NvEncoder_Impl::CreateBGRAToNV12Converter()
{
	// BGRA -> NV12 변환 작업을 해주는 Converter 생성 및 초기화
	m_converter = std::make_unique<D3D11VideoProcessorNV12>();

	const HRESULT hr = m_converter->Initialize(
		m_D3D11Device.Get(),
		m_D3D11Context.Get(),
		m_width,
		m_height,
		m_contextGate);

	const bool succeeded = CheckHResult(hr, "VideoProcessor.Initialize");

	if (!succeeded)
	{
		m_converter.reset();
	}

	return succeeded;
}

void D3D11NvEncoder_Impl::DestroyBGRAToNV12Converter()
{
	// BGRA -> NV12 변환 작업을 해주는 Converter 해제
	if (m_converter)
	{
		m_converter->Destroy();
		m_converter.reset();
	}
}

bool D3D11NvEncoder_Impl::CreateEncodeCompletionThread()
{
    m_encodeCompletionThread = std::make_unique<EncodeCompletionThread>();

    if (!m_encodeCompletionThread->Initialize(this))
    {
        m_encodeCompletionThread.reset();

        return false;
    }

    return true;
}

void D3D11NvEncoder_Impl::DestroyEncodeCompletionThread()
{
	if (!m_encodeCompletionThread)
	{
		return;
	}

    m_encodeCompletionThread->Shutdown();
    m_encodeCompletionThread.reset();
}

bool D3D11NvEncoder_Impl::CreateInputQueue()
{
	DestroyInputQueue();

	m_inputQueue = std::make_unique<EncodeFrameQueue>();

	// 큐는 내부 전달 함수를 사용하고, 앱 반납 콜백은 세션 동안 고정한다.
	if (!m_inputQueue->Initialize(QueueFrameReleaseCallback, this))
	{
		DestroyInputQueue();
		return false;
	}

	return true;
}

void D3D11NvEncoder_Impl::DestroyInputQueue()
{
	if (!m_inputQueue)
	{
		return;
	}

	// Shutdown 이 대기 중인 프레임을 앱에 돌려준다. 그 전에 인코드 스레드가
	// 멈춰 있어야 HELD 슬롯이 남지 않는다 - Destroy 가 그 순서를 지킨다.
	m_inputQueue->Shutdown();
	m_inputQueue.reset();
}

void D3D11NvEncoder_Impl::QueueFrameReleaseCallback(const NvEncInputFrame& frame, void* userData)
{
	D3D11NvEncoder_Impl* self = static_cast<D3D11NvEncoder_Impl*>(userData);
	if (!self)
	{
		return;
	}

	const NvEncFrameReleaseCallback callback = self->m_frameReleaseCallback;
	void* const callbackUserData = self->m_frameReleaseUserData;

	if (callback)
	{
		callback(frame, callbackUserData);
	}
}

bool D3D11NvEncoder_Impl::MapInputResource(std::uint32_t slot)
{
	// EncodePicture 가 호출되기 전에 Input Resource Map 수행
	if (!m_slots || slot >= m_encodeSlotCount)
	{
		return CheckHResult(E_UNEXPECTED, "MapInputResource: resources");
	}

	NV_ENC_MAP_INPUT_RESOURCE mapInputResource = {};

	mapInputResource.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
	mapInputResource.registeredResource = m_slots[slot].registeredResource;

	bool mapSucceeded = false;
	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		mapSucceeded = CheckNvEncodeApi(m_nvenc.nvEncMapInputResource(m_encoderHandle, &mapInputResource), "nvEncMapInputResource");
	}

	if (!mapSucceeded)
	{
		return false;
	}

	m_slots[slot].mappedInput = mapInputResource.mappedResource;

	return true;
}

bool D3D11NvEncoder_Impl::UnmapInputResource(std::uint32_t slot)
{
	// EncodePicture 가 끝난 뒤 Input Resource Unmap 수행
	if (!m_slots || slot >= m_encodeSlotCount)
	{
		return CheckHResult(E_UNEXPECTED, "UnmapInputResource: resources");
	}

	if (m_slots[slot].mappedInput)
	{
		bool unmapSucceeded = false;
		{
			D3D11ImmediateContextGuard contextGuard(m_contextGate);
			unmapSucceeded = CheckNvEncodeApi(m_nvenc.nvEncUnmapInputResource(m_encoderHandle, m_slots[slot].mappedInput), "nvEncUnmapInputResource", NvEncErrorCode::OutputUnmapFailed);
		}

		if (!unmapSucceeded)
		{
			return false;
		}

		m_slots[slot].mappedInput = nullptr;
	}

	return true;
}

bool D3D11NvEncoder_Impl::EncodePicture(std::uint32_t slot)
{
	// 사전에 Registered 된 Input Resource 의 Texture 를 Encode 한다.
	// 여기서의 Input 은 NV12 타입일 것이고, Output 은 H264 로 Encode 된 Bitstream Buffer 이다.
	if (!m_encoderHandle || !m_slots || slot >= m_encodeSlotCount)
	{
		return CheckHResult(E_UNEXPECTED, "EncodePicture: resources");
	}

	// Input, Output 버퍼를 가져와서 Encode Request
	NV_ENC_INPUT_PTR inputBuffer = m_slots[slot].mappedInput;
	NV_ENC_OUTPUT_PTR outputBuffer = m_slots[slot].bitstream;

	if (!inputBuffer || !outputBuffer)
	{
		return false;
	}

	NV_ENC_PIC_PARAMS picParams = {};
	picParams.version = NV_ENC_PIC_PARAMS_VER;
	picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
	picParams.inputTimeStamp = m_timestamp++;
	picParams.inputBuffer = inputBuffer;
	picParams.bufferFmt = GetPixelFormat();
	picParams.inputWidth = GetEncodeWidth();
	picParams.inputHeight = GetEncodeHeight();
	picParams.frameIdx = m_inputSequence;
	picParams.outputBitstream = outputBuffer;
	picParams.completionEvent = GetCompletionEvent(slot);
	const bool forceKeyFrame = m_forceKeyFrame.exchange(false);

	if (forceKeyFrame)
	{
		picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
	}

	NVENCSTATUS nvStatus = NV_ENC_ERR_GENERIC;
	{
		// NVENC 가 제출 과정에서 등록된 D3D11 리소스와 immediate context 를
		// 내부적으로 만질 수 있다.
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		nvStatus = m_nvenc.nvEncEncodePicture(m_encoderHandle, &picParams);
	}

	if (nvStatus == NV_ENC_ERR_NEED_MORE_INPUT)
	{
		// 입력 하나당 출력 하나인 현재 파이프라인은 지연 출력을 지원하지 않는다.
		// 입력을 드라이버가 보유할 수 있으므로 오류 종료 전에는 슬롯을 재사용하지 않는다.
		CheckNvEncodeApi(nvStatus, "nvEncEncodePicture: NEED_MORE_INPUT");

		if (forceKeyFrame)
		{
			m_forceKeyFrame.store(true);
		}

		return false;
	}

	const bool encodeSucceeded = CheckNvEncodeApi(nvStatus, "nvEncEncodePicture");
	if (!encodeSucceeded && forceKeyFrame)
	{
		m_forceKeyFrame.store(true);
	}

	return encodeSucceeded;
}

HRESULT D3D11NvEncoder_Impl::WaitForEncodeCompletion(std::uint32_t slot, HANDLE stopEvent)
{
    if (IsFaulted() || m_completionStopping.load())
    {
        return S_FALSE;
    }

    if (m_initParameters.enableEncodeAsync == 0U)
    {
        return S_OK;
    }

    return WaitForDeviceEvent(GetCompletionEvent(slot), stopEvent, 5'000U);
}

HRESULT D3D11NvEncoder_Impl::WaitForDeviceEvent(HANDLE event, HANDLE stopEvent, std::uint32_t timeoutMilliseconds) const
{
    if (!event)
    {
        return E_HANDLE;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMilliseconds);
    
	for (;;)
    {
        if (IsFaulted() || m_completionStopping.load())
        {
            return S_FALSE;
        }

        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();

        if (remaining <= 0)
        {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }

        const DWORD slice = static_cast<DWORD>(remaining < 10 ? remaining : 10);
        HANDLE events[] = { stopEvent, event };
        const DWORD result = stopEvent
            ? ::WaitForMultipleObjects(2, events, FALSE, slice)
            : ::WaitForSingleObject(event, slice);

        if (result == WAIT_TIMEOUT)
        {
            continue;
        }

        if (result == WAIT_FAILED)
        {
            const DWORD error = ::GetLastError();

            return error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL;
        }

        if (stopEvent && result == WAIT_OBJECT_0)
        {
            return S_FALSE;
        }

        if (result == WAIT_OBJECT_0 + (stopEvent ? 1U : 0U))
        {
            return S_OK;
        }

        return E_UNEXPECTED;
    }
}

bool D3D11NvEncoder_Impl::ReadEncodedBitstream(std::uint32_t slot, NvEncPacket& packet)
{
    packet = {};
    if (!m_encoderHandle || !m_slots || slot >= m_encodeSlotCount)
    {
        return CheckHResult(E_UNEXPECTED, "ReadEncodedBitstream: resources", NvEncErrorCode::OutputReadFailed);
    }

    NV_ENC_LOCK_BITSTREAM output = {};
    output.version = NV_ENC_LOCK_BITSTREAM_VER;
    output.outputBitstream = m_slots[slot].bitstream;
    output.doNotWait = false;

    bool locked = false;
    {
        // 동기 모드에서는 드라이버 내부에서 대기할 수 있다.
        D3D11ImmediateContextGuard guard(m_contextGate);
        locked = CheckNvEncodeApi(m_nvenc.nvEncLockBitstream(m_encoderHandle, &output),
            "nvEncLockBitstream", NvEncErrorCode::OutputReadFailed);
    }
    if (!locked)
    {
        return false;
    }

    // Lock 성공 후 모든 반환 경로에서 호출한다.
    const auto unlock = [this, &output]()
    {
        D3D11ImmediateContextGuard guard(m_contextGate);
        return CheckNvEncodeApi(m_nvenc.nvEncUnlockBitstream(m_encoderHandle, output.outputBitstream),
            "nvEncUnlockBitstream", NvEncErrorCode::OutputReadFailed);
    };

    const std::uint32_t size = output.bitstreamSizeInBytes;
    if (size != 0 && !output.bitstreamBufferPtr)
    {
        CheckHResult(E_POINTER, "ReadEncodedBitstream: data", NvEncErrorCode::OutputReadFailed);
        unlock();
        return false;
    }

    try
    {
        if (m_packetBuffer.streamDataCapacity < size)
        {
            auto data = std::make_unique<std::uint8_t[]>(size);
            m_packetBuffer.streamData = std::move(data);
            m_packetBuffer.streamDataCapacity = size;
        }
    }
    catch (const std::bad_alloc&)
    {
        CheckHResult(E_OUTOFMEMORY, "ReadEncodedBitstream: allocation", NvEncErrorCode::OutputReadFailed);
        unlock();
        return false;
    }

    if (size != 0)
    {
        std::memcpy(m_packetBuffer.streamData.get(), output.bitstreamBufferPtr, size);
    }

    NvEncPacket completed = {};
    completed.data = m_packetBuffer.streamData.get();
    completed.size = size;
    completed.timestamp = output.outputTimeStamp;
    completed.frameType = static_cast<std::uint16_t>(output.pictureType);
    completed.isKeyFrame = output.pictureType == NV_ENC_PIC_TYPE_IDR;
    if (!unlock())
    {
        return false;
    }

    packet = completed;
    return true;
}

bool D3D11NvEncoder_Impl::Flush()
{
    if (!m_encoderHandle)
    {
        return true;
    }

    if (IsFaulted())
    {
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5'000);
    const auto remainingMilliseconds = [&]() -> std::uint32_t
    {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        return remaining > 0 ? static_cast<std::uint32_t>(remaining) : 0U;
    };

    NV_ENC_PIC_PARAMS picture = {};
    picture.version = NV_ENC_PIC_PARAMS_VER;
    picture.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
    picture.completionEvent = m_eosCompletionEvent;

    {
        D3D11ImmediateContextGuard guard(m_contextGate);
        if (!CheckNvEncodeApi(m_nvenc.nvEncEncodePicture(m_encoderHandle, &picture), "nvEncEncodePicture"))
        {
            return false;
        }
    }

    if (!WaitForPendingFrames(remainingMilliseconds()))
    {
        if (!IsFaulted())
        {
            CheckHResult(HRESULT_FROM_WIN32(ERROR_TIMEOUT), "Flush: pending", NvEncErrorCode::OutputTimeout);
        }
        return false;
    }

    if (m_initParameters.enableEncodeAsync == 0U)
    {
        return true;
    }

    const HRESULT hr = WaitForDeviceEvent(m_eosCompletionEvent, nullptr, remainingMilliseconds());
    
	if (hr != S_OK)
    {
        if (FAILED(hr))
        {
			CheckHResult(hr, "Flush: EOS");
        }

        return false;
    }

    return true;
}

bool D3D11NvEncoder_Impl::ProcessEncodeCompletion(HANDLE stopEvent)
{
    const std::uint32_t slot = GetOutputSlotIndex();

    std::uint64_t frameId = 0;
	bool valid = false;
    
	{
        std::lock_guard<std::mutex> lock(m_pendingMutex);

        if (IsFaulted() || m_completionStopping.load())
        {
            return false;
        }

        valid = m_slots && slot < m_encodeSlotCount
            && m_pendingFrameCount != 0 && m_slots[slot].pending.submitted;
        
		if (valid)
        {
            frameId = m_slots[slot].pending.frameId;
        }
    }

    if (!valid)
    {
        EnterFaultedState(NvEncErrorCode::SlotRingCorrupted);
        
		return false;
    }

    const HRESULT waitResult = WaitForEncodeCompletion(slot, stopEvent);
    if (waitResult == S_FALSE)
    {
        return false;
    }

    if (FAILED(waitResult))
    {
        const NvEncErrorCode code = waitResult == HRESULT_FROM_WIN32(ERROR_TIMEOUT)
            ? NvEncErrorCode::OutputTimeout : NvEncErrorCode::EncoderFaulted;
        CheckHResult(waitResult, "WaitForEncodeCompletion", code);
        EnterFaultedState(code, waitResult);
        return false;
    }

    if (IsFaulted())
    {
        return false;
    }

    NvEncPacket packet = {};
    if (!ReadEncodedBitstream(slot, packet))
    {
        EnterFaultedState(NvEncErrorCode::OutputReadFailed);
        
		return false;
    }

    if (!UnmapInputResource(slot))
    {
        EnterFaultedState(NvEncErrorCode::OutputUnmapFailed);
       
		return false;
    }

    packet.frameId = frameId;
    // GPU 슬롯은 먼저 반환하고 CPU 출력 저장소는 콜백 반환까지 유지한다.
    ClearPendingFrame(slot);
   
	// 결과 버퍼는 완료 워커만 쓰므로 콜백이 끝날 때까지 유효하다.
    if (!IsFaulted())
    {
        InvokeEncodedPacketCallback(packet);
    }

    return !IsFaulted();
}

bool D3D11NvEncoder_Impl::WaitForOutput()
{
    std::unique_lock<std::mutex> lock(m_pendingMutex);

    m_pendingCv.wait(
		lock,
		[this]
    {
        return m_pendingFrameCount != 0 || IsFaulted() || m_completionStopping.load();
    });

    return !IsFaulted() && !m_completionStopping.load();
}

void D3D11NvEncoder_Impl::RequestCompletionStop()
{
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_completionStopping.store(true);
    }

    m_pendingCv.notify_all();
}

void D3D11NvEncoder_Impl::ClearPendingFrame(std::uint32_t slot)
{
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        // 텍스처와 핸들은 유지하고 제출 정보만 반납한다.
        m_slots[slot].pending = {};
        ++m_outputSequence;
        --m_pendingFrameCount;
    }

    m_pendingCv.notify_all();
}

bool D3D11NvEncoder_Impl::RegisterResource(void* buffer, NV_ENC_INPUT_RESOURCE_TYPE resourceType, std::uint32_t width, std::uint32_t height, std::uint32_t pitch, NV_ENC_BUFFER_FORMAT bufferFormat, NV_ENC_BUFFER_USAGE bufferUsage, NV_ENC_REGISTERED_PTR& registeredResource)
{
	// NVENC 내부 리소스로 사용하기 위한 리소스 등록을 도와주는 래핑 함수

	NV_ENC_REGISTER_RESOURCE registerResource = { NV_ENC_REGISTER_RESOURCE_VER };
	registerResource.resourceType = resourceType;
	registerResource.resourceToRegister = buffer;
	registerResource.width = width;
	registerResource.pitch = pitch;
	registerResource.height = height;
	registerResource.bufferFormat = bufferFormat;
	registerResource.bufferUsage = bufferUsage;
	registerResource.pInputFencePoint = nullptr;

	if (!CheckNvEncodeApi(m_nvenc.nvEncRegisterResource(m_encoderHandle, &registerResource), "nvEncRegisterResource"))
	{
		return false;
	}

	registeredResource = registerResource.registeredResource;
	
	return true;
}

bool D3D11NvEncoder_Impl::RegisterInputResources(void** inputFrames, std::uint32_t inputFrameCount, NV_ENC_INPUT_RESOURCE_TYPE resourceType, std::uint32_t width, std::uint32_t height, std::uint32_t pitch, NV_ENC_BUFFER_FORMAT bufferFormat)
{
	// 외부의 D3D11 BGRA Texture 를 넘겨받아 NVENC 가 접근 가능하도록 리소스로 등록한다.
	// 등록한 텍스처는 Destroy 까지 살아 있어야 하고, 크기와 수량이 고정이어야 한다.
	// (inputFrames 배열 자체는 void* 캐스팅용 임시라 호출자가 바로 해제한다)

	if (!inputFrames || !m_slots)
	{
		return CheckHResult(E_UNEXPECTED, "RegisterInputResources: resources");
	}

	// 외부에서 받은 프레임(D3D11Texture2D NV12) 를 NVENC 의 Input 으로 Register 수행
	for (std::uint32_t i = 0; i < inputFrameCount; ++i)
	{
		NV_ENC_REGISTERED_PTR registeredPtr = nullptr;
		if (!RegisterResource(inputFrames[i], resourceType, width, height, pitch, bufferFormat, NV_ENC_INPUT_IMAGE, registeredPtr))
		{
			for (std::uint32_t cleanupSlot = 0; cleanupSlot < i; ++cleanupSlot)
			{
				if (m_slots[cleanupSlot].registeredResource)
				{
					CheckNvEncodeApi(m_nvenc.nvEncUnregisterResource(m_encoderHandle, m_slots[cleanupSlot].registeredResource), "nvEncUnregisterResource");
					m_slots[cleanupSlot].registeredResource = nullptr;
				}
			}
			return false;
		}

		m_slots[i].registeredResource = registeredPtr;
	}

	return true;
}

bool D3D11NvEncoder_Impl::SetConverterOutputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount)
{
	// 외부의 NV12 D3D11 Texture 를 받아서 컨버터 Output 으로 설정
	if (!m_converter)
	{
		return CheckHResult(E_UNEXPECTED, "SetConverterOutputTextures: resources");
	}

	return CheckHResult(m_converter->SetOutputTextures(textures, bufferCount), "VideoProcessor.SetOutputTextures");
}

bool D3D11NvEncoder_Impl::SetConverterInputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount)
{
	// 외부의 BGRA D3D11 Texture 를 받아서 컨버터 Input 으로 설정
	if (!m_converter)
	{
		return CheckHResult(E_UNEXPECTED, "SetConverterInputTextures: resources");
	}

	return CheckHResult(m_converter->SetInputTextures(textures, bufferCount), "VideoProcessor.SetInputTextures");
}

void D3D11NvEncoder_Impl::EnterFaultedState(NvEncErrorCode errorCode, HRESULT detail)
{
	NvEncErrorCode reportedCode;

	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);

		if (m_faulted.load())
		{
			return;
		}

		// 원래 오류를 기록하지 않은 경우에만 보충
		if (m_lastErrorInfo.code == NvEncErrorCode::None)
		{
			m_lastErrorInfo = {
				errorCode,
				static_cast<std::int32_t>(detail),
				0,
				"EnterFaultedState"
			};

			m_lastError.store(errorCode);
		}

		reportedCode = m_lastErrorInfo.code;
		m_acceptingFrames.store(false);
		m_faulted.store(true);
	}

	m_pendingCv.notify_all();

	if (m_inputQueue)
	{
		m_inputQueue->Shutdown();
	}

	// 콜백은 잠금 밖에서 호출
	InvokeErrorCallback(reportedCode);
}

void D3D11NvEncoder_Impl::InvokeEncodedPacketCallback(const NvEncPacket& packet)
{
    if (m_encodedPacketCallback)
    {
        m_encodedPacketCallback(packet, m_encodedPacketCallbackUserData);
    }
}

void D3D11NvEncoder_Impl::InvokeErrorCallback(NvEncErrorCode errorCode)
{
    if (m_errorCallback)
    {
        m_errorCallback(errorCode, m_errorCallbackUserData);
    }
}

std::uint32_t D3D11NvEncoder_Impl::GetInputSlotIndex() const noexcept
{
	return WrapRingIndex(m_inputSequence, m_encodeSlotCount);
}

std::uint32_t D3D11NvEncoder_Impl::GetOutputSlotIndex() const noexcept
{
	return WrapRingIndex(m_outputSequence, m_encodeSlotCount);
}

HANDLE D3D11NvEncoder_Impl::GetCompletionEvent(std::uint32_t slot) const noexcept
{
	return m_slots && slot < m_encodeSlotCount ? m_slots[slot].completionEvent : nullptr;
}

std::int32_t D3D11NvEncoder_Impl::GetCapabilityValue(GUID guidCodec, NV_ENC_CAPS capsToQuery)
{
	if (!m_encoderHandle)
	{
		return 0;
	}

	NV_ENC_CAPS_PARAM capsParam = { NV_ENC_CAPS_PARAM_VER };
	capsParam.capsToQuery = capsToQuery;
	std::int32_t value = 0;
	if (!CheckNvEncodeApi(m_nvenc.nvEncGetEncodeCaps(m_encoderHandle, guidCodec, &capsParam, &value), "nvEncGetEncodeCaps"))
	{
		return -1;
	}

	return value;
}

std::uint32_t D3D11NvEncoder_Impl::GetEncodeWidth() const noexcept
{
	return m_initParameters.encodeWidth;
}

std::uint32_t D3D11NvEncoder_Impl::GetEncodeHeight() const noexcept
{
	return  m_initParameters.encodeHeight;
}

std::uint32_t D3D11NvEncoder_Impl::GetMaxEncodeWidth() const noexcept
{
	return m_initParameters.maxEncodeWidth;
}

std::uint32_t D3D11NvEncoder_Impl::GetMaxEncodeHeight() const noexcept
{
	return m_initParameters.maxEncodeHeight;
}

NV_ENC_BUFFER_FORMAT D3D11NvEncoder_Impl::GetPixelFormat() const noexcept
{
	return m_initParameters.bufferFormat;
}

DXGI_FORMAT D3D11NvEncoder_Impl::GetD3D11Format(NV_ENC_BUFFER_FORMAT bufferFormat) const noexcept
{
	switch (bufferFormat)
	{
	case NV_ENC_BUFFER_FORMAT_NV12:
		return DXGI_FORMAT_NV12;
	case NV_ENC_BUFFER_FORMAT_ARGB:
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	default:
		return DXGI_FORMAT_UNKNOWN;
	}
}

void D3D11NvEncoder_Impl::ClearError()
{
	std::lock_guard<std::mutex> lock(m_pendingMutex);

	m_lastErrorInfo = {};
	m_lastError.store(NvEncErrorCode::None);
}

void D3D11NvEncoder_Impl::RecordError(const NvEncErrorInfo& error)
{
	if (error.code == NvEncErrorCode::None)
	{
		return;
	}

	std::lock_guard<std::mutex> lock(m_pendingMutex);

	// 후속 오류가 최초 실패 원인을 덮어쓰지 않도록 한다.
	if (m_lastErrorInfo.code != NvEncErrorCode::None)
	{
		return;
	}

	m_lastErrorInfo = error;
	m_lastError.store(error.code);
}

bool D3D11NvEncoder_Impl::CheckHResult(
	HRESULT result,
	const char* operation,
	NvEncErrorCode code)
{
	if (SUCCEEDED(result))
	{
		return true;
	}

	RecordError({
		code,
		static_cast<std::int32_t>(result),
		0,
		operation
		});

	return false;
}

bool D3D11NvEncoder_Impl::CheckNvEncodeApi(
	NVENCSTATUS result,
	const char* operation,
	NvEncErrorCode code)
{
	if (result == NV_ENC_SUCCESS)
	{
		return true;
	}

	RecordError({
		code,
		0,
		static_cast<std::uint32_t>(result),
		operation
		});

	return false;
}

bool D3D11NvEncoder_Impl::ValidateInitializeArguments(ID3D11Device* device, const NvEncConfig& config)
{
	if (!device)
	{
		return CheckHResult(E_POINTER, "Initialize: device");
	}

	// 변환기에서 사용하는 std::int32_t 범위까지 허용한다.
	constexpr auto maxDimension = static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)());

	if (config.width == 0 ||
		config.height == 0 ||
		config.width > maxDimension ||
		config.height > maxDimension ||
		(config.width % 2U) != 0U ||
		(config.height % 2U) != 0U)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: dimensions");
	}

	if (config.encodeSlotCount < kMinEncodeBufferCount || !std::has_single_bit(config.encodeSlotCount))
	{
		return CheckHResult(E_INVALIDARG, "Initialize: slot count");
	}

	if (config.averageBitrateBps == 0 ||
		config.frameRateNumerator == 0 ||
		config.frameRateDenominator == 0 ||
		config.gopLengthFrames == 0)
	{
		return CheckHResult(E_INVALIDARG, "Initialize: encoding config");
	}

	return true;
}
