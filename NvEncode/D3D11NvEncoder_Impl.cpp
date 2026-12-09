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


namespace
{
	// async 파이프라인이 성립하는 최소 버퍼 수량.
	constexpr std::uint32_t kMinEncodeBufferCount = 2U;

	inline bool IsPowerOfTwo(std::uint32_t value)
	{
		return value != 0 && (value & (value - 1)) == 0;
	}

	inline std::uint32_t WrapRingIndex(std::uint32_t sequence, std::uint32_t bufferCount)
	{
		return sequence & (bufferCount - 1);
	}

	// 저지연 기본값: VBV 를 1 프레임 분량으로 잡는다.
	// 이보다 크면 복잡한 장면에서 프레임 하나가 부풀어 전송이 늦어지고,
	// 작으면 화질이 과하게 떨어진다.
	std::uint32_t ComputeSingleFrameVbvBits(std::uint32_t bitrateBps, std::uint32_t fpsNum, std::uint32_t fpsDen)
	{
		if (bitrateBps == 0 || fpsNum == 0 || fpsDen == 0)
			return 0;

		const std::uint64_t bits =
			(static_cast<std::uint64_t>(bitrateBps) * static_cast<std::uint64_t>(fpsDen))
			/ static_cast<std::uint64_t>(fpsNum);

		return static_cast<std::uint32_t>(bits);
	}
}
// =============================================================================
// 생성 / 소멸
// =============================================================================

D3D11NvEncoder_Impl::D3D11NvEncoder_Impl() = default;

D3D11NvEncoder_Impl::~D3D11NvEncoder_Impl()
{
	Destroy();
}

// =============================================================================
// 초기화 / 종료
// =============================================================================

bool D3D11NvEncoder_Impl::Initialize(
	ID3D11Device* device,
	const NvEncConfig& config,
	ID3D11ImmediateContextGate* contextGate)
{
	if (m_inputSessionStarted) return false;
	ClearError();

	try
	{
		// encodeSlotCount 가 1 이면 제출 -> 대기 -> 완료가 완전히 직렬화되어
		// async 파이프라인의 의미가 사라진다. 최소 2 를 요구한다.
		if (!device || config.width == 0 || config.height == 0 ||
			config.encodeSlotCount < kMinEncodeBufferCount || !IsPowerOfTwo(config.encodeSlotCount))
		{
			CheckHResult(E_INVALIDARG, "Initialize");
			return false;
		}

		if (config.averageBitrateBps == 0
			|| config.frameRateNumerator == 0
			|| config.frameRateDenominator == 0)
		{
			CheckHResult(E_INVALIDARG, "Initialize");
			return false;
		}

		// NV12 크기와 주기적 IDR 설정을 확인한다.
		if ((config.width % 2U) != 0U || (config.height % 2U) != 0U || config.gopLengthFrames == 0)
		{
			CheckHResult(E_INVALIDARG, "Initialize");
			return false;
		}

		Destroy();
		ClearError();
		m_faulted.store(false);

		// ComPtr가 device와 context의 COM 참조를 보유한다.
		m_D3D11Device = device;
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

		// NVENC 리소스 등록/세션 생성은 D3D11 디바이스와 컨텍스트를 내부에서 만진다.
		// 초기화 시퀀스 전체를 한 번의 게이트 획득으로 원자적으로 처리한다.
		{
			D3D11ImmediateContextGuard contextGuard(m_contextGate);
			if (!CreateEncoderResources())
			{

				m_D3D11Context.Reset();
				m_D3D11Device.Reset();
				m_contextGate = nullptr;
				return false;
			}
		}

		// 유입 큐. 소비자가 인코드 스레드 하나뿐이라 여기서 만들어 소유한다.
		if (!CreateInputQueue())
		{
			CheckHResult(E_FAIL, "CreateInputQueue");
			Destroy();
			return false;
		}

		m_acceptingFrames.store(false);
		return true;
	}
	catch (const std::bad_alloc&)
	{
		CheckHResult(E_OUTOFMEMORY, "Initialize");
		Destroy();
		return false;
	}
}

bool D3D11NvEncoder_Impl::LoadNvEncApi()
{
	// NVENC API Function Table 을 로드한다.
	std::uint32_t version = 0;
	std::uint32_t currentVersion = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
	if (!CheckNvEncodeApi(NvEncodeAPIGetMaxSupportedVersion(&version), "NvEncodeAPIGetMaxSupportedVersion"))
		return false;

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
		return false;

	m_encoderHandle = hEncoder;
	return true;
}

// 게이트를 획득한 상태에서 호출된다. 내부에서 게이트를 다시 잡아서는 안 된다.
bool D3D11NvEncoder_Impl::CreateEncoderResources()
{
	// 단계별 초기화 진행
	// 실패 시 goto 로 정리 순서 보장

	if (!LoadNvEncApi())
	{
		CheckHResult(E_FAIL, "LoadNvEncApi");
		goto fail;
	}

	if (!OpenEncodeSession())
	{
		CheckHResult(E_FAIL, "OpenEncodeSession");
		goto fail;
	}

	if (!InitializeEncoder())
	{
		CheckHResult(E_FAIL, "InitializeEncoder");
		goto fail;
	}

	if (!CreateBGRAToNV12Converter())
	{
		CheckHResult(E_FAIL, "CreateBGRAToNV12Converter");
		goto fail;
	}

	if (!CreateCompletionEvents())
	{
		CheckHResult(E_FAIL, "CreateCompletionEvents");
		goto fail;
	}

	if (!CreateBitstreamBuffers())
	{
		CheckHResult(E_FAIL, "CreateBitstreamBuffers");
		goto fail;
	}

	if (!CreateRegisteredResources())
	{
		CheckHResult(E_FAIL, "CreateRegisteredResources");
		goto fail;
	}

	if (!CreateInputTextures())
	{
		CheckHResult(E_FAIL, "CreateInputTextures");
		goto fail;
	}

	if (!CreateMappedInputBuffers())
	{
		CheckHResult(E_FAIL, "CreateMappedInputBuffers");
		goto fail;
	}

	if (!CreatePacketBuffers())
	{
		CheckHResult(E_FAIL, "CreatePacketBuffers");
		goto fail;
	}

	if (!CreatePendingFrames())
	{
		CheckHResult(E_FAIL, "CreatePendingFrames");
		goto fail;
	}

	// 완료 스레드는 호출자가 게이트를 해제한 뒤에 시작한다.
	return true;

fail:
	DestroyPendingFrames();
	DestroyPacketBuffers();
	DestroyMappedInputBuffers();
	DestroyRegisteredResources();
	DestroyBitstreamBuffers();
	DestroyCompletionEvents();
	DestroyEncoder();
	DestroyBGRAToNV12Converter();
	DestroyInputTextures();
	return false;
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

	memset(&m_initParameters, 0, sizeof(m_initParameters));
	memset(&m_nvencConfig, 0, sizeof(m_nvencConfig));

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

	memcpy(&m_nvencConfig, &presetConfig.presetCfg, sizeof(NV_ENC_CONFIG));
	m_nvencConfig.version = NV_ENC_CONFIG_VER;

	m_initParameters.version = NV_ENC_INITIALIZE_PARAMS_VER;
	m_initParameters.encodeConfig = &m_nvencConfig;

	ApplyInitOnlyConfig(m_userConfig);
	ApplyRateControlConfig(m_userConfig);

	const std::int32_t asyncSupport = GetCapabilityValue(
		NV_ENC_CODEC_H264_GUID, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT);
	if (asyncSupport < 0) return false;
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

bool D3D11NvEncoder_Impl::CreateCompletionEvents()
{
	// 비동기로 처리되는 NVENC Encode 완료 이벤트를 통지 받기 위한
	// 이벤트를 생성 후 NVENC 에 Register 한다.

	if (!m_encoderHandle)
	{
		CheckHResult(E_UNEXPECTED, "CreateCompletionEvents");
		return false;
	}

	if (m_initParameters.enableEncodeAsync == 0U)
		return true;

	// 슬롯마다 완료 이벤트를 만들어 NVENC 에 등록한다
	m_slotCompletionEvents = std::make_unique<HANDLE[]>(m_encodeSlotCount);

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		// 이벤트 생성
		m_slotCompletionEvents[i] = ::CreateEvent(nullptr, FALSE, FALSE, nullptr);
		if (!m_slotCompletionEvents[i])
		{
			const DWORD error = ::GetLastError();
			CheckHResult(error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL, "CreateEvent");
			DestroyCompletionEvents();
			return false;
		}

		// NVENC 등록
		NV_ENC_EVENT_PARAMS eventParams = { NV_ENC_EVENT_PARAMS_VER };
		eventParams.completionEvent = m_slotCompletionEvents[i];
		if (!CheckNvEncodeApi(m_nvenc.nvEncRegisterAsyncEvent(m_encoderHandle, &eventParams), "nvEncRegisterAsyncEvent"))
		{
			::CloseHandle(m_slotCompletionEvents[i]);
			m_slotCompletionEvents[i] = nullptr;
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
	// Unregister 만 건너뛰고 커널 핸들과 배열은 반드시 해제해야 한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (m_slotCompletionEvents)
	{
		for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
		{
			HANDLE& completionEvent = m_slotCompletionEvents[i];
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

		m_slotCompletionEvents.reset();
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

bool D3D11NvEncoder_Impl::CreateMappedInputBuffers()
{
	// NVENC Encoding 을 위한 Input Buffer 를 미리 생성한다.
	// Encode 수행 함수를 호출할때 NV_ENC_INPUT_PTR 타입 필요.
	m_mappedInputBuffers = std::make_unique<NV_ENC_INPUT_PTR[]>(m_encodeSlotCount);
	return (m_mappedInputBuffers != nullptr);
}

void D3D11NvEncoder_Impl::DestroyMappedInputBuffers()
{
	// Input Buffer 해제
	// Map 되어 있는 리소스가 있다면 해제 해준다.
	// 엔코더 핸들이 없어도 배열은 해제한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (!m_mappedInputBuffers)
	{
		return;
	}

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		NV_ENC_INPUT_PTR& mappedInputBuffer = m_mappedInputBuffers[i];
		if (mappedInputBuffer)
		{
			if (canCallNvEnc)
				CheckNvEncodeApi(m_nvenc.nvEncUnmapInputResource(m_encoderHandle, mappedInputBuffer), "nvEncUnmapInputResource", NvEncErrorCode::OutputUnmapFailed);
			mappedInputBuffer = nullptr;
		}
	}

	m_mappedInputBuffers.reset();
}

bool D3D11NvEncoder_Impl::CreateBitstreamBuffers()
{
	// NVENC Encode 결과를 저장하기 위한 Output Buffer 생성
	if (!m_encoderHandle)
	{
		CheckHResult(E_UNEXPECTED, "CreateBitstreamBuffers");
		return false;
	}

	m_bitstreamBuffers = std::make_unique<NV_ENC_OUTPUT_PTR[]>(m_encodeSlotCount);

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		// Output Buffer 생성
		NV_ENC_CREATE_BITSTREAM_BUFFER bitstreamBufferParams = { NV_ENC_CREATE_BITSTREAM_BUFFER_VER };
		if (!CheckNvEncodeApi(m_nvenc.nvEncCreateBitstreamBuffer(m_encoderHandle, &bitstreamBufferParams), "nvEncCreateBitstreamBuffer"))
		{
			DestroyBitstreamBuffers();
			return false;
		}
		m_bitstreamBuffers[i] = bitstreamBufferParams.bitstreamBuffer;
	}

	return true;
}

void D3D11NvEncoder_Impl::DestroyBitstreamBuffers()
{
	// Output Buffer 리소스 해제
	// 엔코더 핸들이 없어도 배열은 해제한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (!m_bitstreamBuffers)
	{
		return;
	}

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		NV_ENC_OUTPUT_PTR& bitstreamBuffer = m_bitstreamBuffers[i];
		if (bitstreamBuffer)
		{
			if (canCallNvEnc)
				CheckNvEncodeApi(m_nvenc.nvEncDestroyBitstreamBuffer(m_encoderHandle, bitstreamBuffer), "nvEncDestroyBitstreamBuffer");
			bitstreamBuffer = nullptr;
		}
	}

	m_bitstreamBuffers.reset();
}

bool D3D11NvEncoder_Impl::CreateRegisteredResources()
{
	// NVENC 내부에서 관리하는 Registered 리소스 핸들을 저장할 공간을 만든다.
	// NVENC 가 접근하기 위해서는 Encode 호출 전 사전에 미리 Registered 되어야 한다.
	m_registeredResources = std::make_unique<NV_ENC_REGISTERED_PTR[]>(m_encodeSlotCount);
	return (m_registeredResources != nullptr);
}

void D3D11NvEncoder_Impl::DestroyRegisteredResources()
{
	// NVENC 내부에서 관리하는 Registered 리소스 해제
	// 엔코더 핸들이 없어도 배열은 해제한다.
	const bool canCallNvEnc = (m_encoderHandle != nullptr);

	if (!m_registeredResources)
	{
		return;
	}

	for (std::uint32_t i = 0; i < m_encodeSlotCount; i++)
	{
		NV_ENC_REGISTERED_PTR& registeredResource = m_registeredResources[i];
		if (registeredResource)
		{
			if (canCallNvEnc)
				CheckNvEncodeApi(m_nvenc.nvEncUnregisterResource(m_encoderHandle, registeredResource), "nvEncUnregisterResource");
			registeredResource = nullptr;
		}
	}

	m_registeredResources.reset();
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

	if (!m_encoderHandle || !m_D3D11Device)
	{
		return CheckHResult(E_UNEXPECTED, "CreateInputTextures: resources");
	}

	// BGRA->NV12 변환을 수행 하기 위한 Input BGRA 버퍼
	m_bgraTextures = std::make_unique<Microsoft::WRL::ComPtr<ID3D11Texture2D>[]>(m_encodeSlotCount);

	// BGRA->NV12 변환 결과를 저장하기 위한 Output NV12 버퍼
	m_nv12Textures = std::make_unique<Microsoft::WRL::ComPtr<ID3D11Texture2D>[]>(m_encodeSlotCount);
	if (!m_nv12Textures)
	{
		// 앞서 할당한 BGRA 배열을 해제하지 않으면 누수한다.
		DestroyInputTextures();
		return false;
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

		hr = m_D3D11Device->CreateTexture2D(&texDesc, nullptr, m_bgraTextures[i].ReleaseAndGetAddressOf());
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

		hr = m_D3D11Device->CreateTexture2D(&desc, NULL, m_nv12Textures[i].ReleaseAndGetAddressOf());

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
		inputFrames[i] = m_nv12Textures[i].Get();
		bgraViews[i] = m_bgraTextures[i].Get();
		nv12Views[i] = m_nv12Textures[i].Get();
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
	m_bgraTextures.reset();
	m_nv12Textures.reset();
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
	if (!succeeded) m_converter.reset();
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

bool D3D11NvEncoder_Impl::CreatePacketBuffers()
{
	// Encode 결과를 담아 둘 슬롯별 패킷 버퍼 생성
	// 버퍼 수량 만큼의 공간만 할당하고 실제 Encode Result 저장할 공간은
	// Bitstream 을 읽어올 때 설정한다.
	m_packetBuffers = std::make_unique<NvEncPacketBuffer[]>(m_encodeSlotCount);

	return m_packetBuffers != nullptr;
}

void D3D11NvEncoder_Impl::DestroyPacketBuffers()
{
	m_packetBuffers.reset();
}


bool D3D11NvEncoder_Impl::CreatePendingFrames()
{
	m_pendingFrames = std::make_unique<NvEncPendingFrame[]>(m_encodeSlotCount);

	return m_pendingFrames != nullptr;
}

void D3D11NvEncoder_Impl::DestroyPendingFrames()
{
	m_pendingFrames.reset();

	m_pendingFrameCount = 0;
	m_inputSequence = 0;
	m_outputSequence = 0;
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
    if (!m_encodeCompletionThread) return;
    if (!IsFaulted() && !Flush())
        EnterFaultedState(NvEncErrorCode::EncoderFaulted);
    m_encodeCompletionThread->Shutdown();
    m_encodeCompletionThread.reset();
}

void D3D11NvEncoder_Impl::Destroy()
{
	// 큐 펌프를 먼저 멈춘다. 이게 사라져야 새 프레임이 들어오지 않는다.
	// 예전에는 앱이 EncodeThread::Shutdown 을 Destroy 보다 먼저 부를 책임을 졌고,
	// 순서를 틀리면 스레드가 해제된 엔코더를 만졌다.
	StopEncodeThread();

	// 소비자가 멈춘 뒤에 큐를 닫는다. Shutdown 이 대기 중이던 프레임을
	// 앱에 돌려주므로 캡처 슬롯이 묶인 채 남지 않는다.
	DestroyInputQueue();

	m_acceptingFrames.store(false);

	m_encodedPacketCallback = nullptr;
	m_encodedPacketCallbackUserData = nullptr;
	m_errorCallback = nullptr;
	m_errorCallbackUserData = nullptr;

	// Unregister / Unmap / DestroyEncoder 는 D3D11 리소스를 만진다.
	// 같은 immediate context 를 쓰는 다른 주체가 돌고 있을 수 있으므로
	// 게이트 안에서 처리한다.
	// 완료 스레드는 위에서 이미 정지했다(게이트 밖에서 정지시켜야 한다.
	// Flush 와 완료 스레드가 내부에서 게이트를 잡기 때문).
	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);

		DestroyPendingFrames();
		DestroyPacketBuffers();
		DestroyMappedInputBuffers();
		DestroyRegisteredResources();
		DestroyBitstreamBuffers();
		DestroyCompletionEvents();
		DestroyEncoder();
		// 세션 정리가 끝날 때까지 입력 텍스처의 COM 참조를 유지한다.
		DestroyBGRAToNV12Converter();
		DestroyInputTextures();

		// 공유 입력도 이 디바이스의 COM 참조를 소유한다. 모든 GPU 소비자를
		// 정리한 뒤 텍스처와 keyed mutex 를 함께 놓아야 디바이스도 해제된다.
		UnregisterSharedInputPool();
	}

	m_D3D11Context.Reset();
	m_D3D11Device.Reset();
	m_contextGate = nullptr;
	m_inputSessionStarted = false;
	m_frameReleaseCallback = nullptr;
	m_frameReleaseUserData = nullptr;
}

// =============================================================================
// 공유 입력 풀 (생산자 디바이스 연결)
// =============================================================================

// 생산자가 준 NT 핸들들을 이 디바이스에서 한 번만 연다.
//
// 매 프레임 여는 것이 아니라 여기서 끝내는 것이 요점이다.
// OpenSharedResource1 도 IDXGIKeyedMutex 조회도 드라이버를 타는 호출이라
// 프레임마다 하면 이 구조를 도입한 이유가 사라진다.
bool D3D11NvEncoder_Impl::RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count)
{
	if (m_inputSessionStarted || m_encodeThread || IsFaulted()) return false;
	ClearError();
	try
	{
		if (!sharedHandles || count == 0 ||
			!m_encoderHandle ||
			!m_D3D11Device ||
			!m_bgraTextures || !m_bgraTextures[0])
			return CheckHResult(E_INVALIDARG, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);

		Microsoft::WRL::ComPtr<ID3D11Device1> device1;

		HRESULT hr = m_D3D11Device->QueryInterface(IID_PPV_ARGS(device1.GetAddressOf()));
		if (!CheckHResult(hr, "QueryInterface: ID3D11Device1", NvEncErrorCode::SharedInputFailed))
			return false;

		auto textures = std::make_unique<Microsoft::WRL::ComPtr<ID3D11Texture2D>[]>(count);
		auto mutexes = std::make_unique<Microsoft::WRL::ComPtr<IDXGIKeyedMutex>[]>(count);

		D3D11_TEXTURE2D_DESC expected = {};
		m_bgraTextures[0]->GetDesc(&expected);

		for (std::uint32_t i = 0; i < count; ++i)
		{
			if (!sharedHandles[i] || sharedHandles[i] == INVALID_HANDLE_VALUE)
			{
				return CheckHResult(E_INVALIDARG, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
			}

			hr = device1->OpenSharedResource1(sharedHandles[i], IID_PPV_ARGS(textures[i].GetAddressOf()));
			if (!CheckHResult(hr, "OpenSharedResource1", NvEncErrorCode::SharedInputFailed))
			{
				return false;
			}

			D3D11_TEXTURE2D_DESC actual = {};
			textures[i]->GetDesc(&actual);
			const bool compatible = actual.Width == expected.Width && actual.Height == expected.Height
				&& actual.Format == expected.Format && actual.MipLevels == 1 && actual.ArraySize == 1
				&& actual.SampleDesc.Count == expected.SampleDesc.Count
				&& actual.SampleDesc.Quality == expected.SampleDesc.Quality
				&& (actual.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0;

			if (!compatible)
			{
				return CheckHResult(E_INVALIDARG, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
			}

			hr = textures[i]->QueryInterface(IID_PPV_ARGS(mutexes[i].GetAddressOf()));
			if (!CheckHResult(hr, "QueryInterface: IDXGIKeyedMutex", NvEncErrorCode::SharedInputFailed))
			{
				return false;
			}
		}

		UnregisterSharedInputPool();
		m_sharedInputTextures = std::move(textures);
		m_sharedInputMutexes = std::move(mutexes);
		m_sharedInputCount = count;

		return true;
	}
	catch (const std::bad_alloc&)
	{
		return CheckHResult(E_OUTOFMEMORY, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
	}
}

void D3D11NvEncoder_Impl::UnregisterSharedInputPool()
{
	m_sharedInputMutexes.reset();
	m_sharedInputTextures.reset();
	m_sharedInputCount = 0;
}

// =============================================================================
// 인코드 스레드 제어
// =============================================================================

bool D3D11NvEncoder_Impl::StartEncodeThread()
{
    if (IsFaulted() || m_inputSessionStarted) return false;
    ClearError();
    if (!m_encoderHandle || !m_inputQueue || !m_inputQueue->IsRunning()
        || !m_frameReleaseCallback || m_sharedInputCount == 0)
        return CheckHResult(E_UNEXPECTED, "StartEncodeThread: prerequisites");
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
    // 호스트는 이 호출 전에 외부 EnqueueFrame 호출을 모두 종료한다.
    m_acceptingFrames.store(false);
    if (m_inputQueue) m_inputQueue->Shutdown();
    if (m_encodeThread)
    {
        m_encodeThread->Shutdown();
        m_encodeThread.reset();
    }
    // 입력 워커가 끝난 후에만 EOS를 제출하고 완료 워커를 합류한다.
    DestroyEncodeCompletionThread();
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
		return;

	// Shutdown 이 대기 중인 프레임을 앱에 돌려준다. 그 전에 인코드 스레드가
	// 멈춰 있어야 HELD 슬롯이 남지 않는다 - Destroy 가 그 순서를 지킨다.
	m_inputQueue->Shutdown();
	m_inputQueue.reset();
}

void D3D11NvEncoder_Impl::QueueFrameReleaseCallback(const NvEncInputFrame& frame, void* userData)
{
	D3D11NvEncoder_Impl* self = static_cast<D3D11NvEncoder_Impl*>(userData);
	if (!self)
		return;

	const NvEncFrameReleaseCallback callback = self->m_frameReleaseCallback;
	void* const callbackUserData = self->m_frameReleaseUserData;

	if (callback)
		callback(frame, callbackUserData);
}

void D3D11NvEncoder_Impl::SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData)
{
    if (m_inputSessionStarted) return;
    m_frameReleaseCallback = callback;
    m_frameReleaseUserData = userData;
}

bool D3D11NvEncoder_Impl::EnqueueFrame(const NvEncInputFrame& frame)
{
	if (!m_encoderHandle || !m_inputQueue || !m_inputSessionStarted || !m_encodeThread
		|| !m_frameReleaseCallback || frame.inputToken == 0 || frame.sourceSlotId < 0
		|| !m_acceptingFrames.load() || IsFaulted())
		return false;

	if (static_cast<std::uint64_t>(frame.sourceSlotId) >= m_sharedInputCount)
		return false;

	return m_inputQueue->EnqueueFrame(frame);
}

// =============================================================================
// 콜백 등록
// =============================================================================

void D3D11NvEncoder_Impl::SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData)
{
    if (m_inputSessionStarted) return;
    m_encodedPacketCallback = callback;
    m_encodedPacketCallbackUserData = userData;
}

void D3D11NvEncoder_Impl::SetErrorCallback(ErrorCallback callback, void* userData)
{
    if (m_inputSessionStarted) return;
    m_errorCallback = callback;
    m_errorCallbackUserData = userData;
}

// 공유 원본 접근은 keyed mutex로 보호하고, 이후 변환은 인코더 사본을 사용한다.
HRESULT D3D11NvEncoder_Impl::StageFrameFromSharedSlot(std::uint32_t slot)
{
	if (!m_encoderHandle) return E_UNEXPECTED;

	if (!m_D3D11Device ||
		!m_D3D11Context ||
		!m_sharedInputTextures ||
		!m_sharedInputMutexes ||
		!m_bgraTextures)
		return E_POINTER;

	if (slot >= m_sharedInputCount)
		return E_INVALIDARG;

	if (!CanSubmitFrame())
		return S_FALSE;

	const std::uint32_t inputSlot = GetInputSlotIndex();

	if (inputSlot >= m_encodeSlotCount)
		return E_UNEXPECTED;

	ID3D11Texture2D* source = m_sharedInputTextures[slot].Get();
	ID3D11Texture2D* destination = m_bgraTextures[inputSlot].Get();
	IDXGIKeyedMutex* mutex = m_sharedInputMutexes[slot].Get();

	if (!source || !destination || !mutex)
		return E_POINTER;

    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(NVENC_SHARED_INPUT_MUTEX_TIMEOUT_MS);
    for (;;)
    {
        if (!m_acceptingFrames.load() || IsFaulted()) return S_FALSE;
        const HRESULT acquired = mutex->AcquireSync(NVENC_SHARED_INPUT_MUTEX_KEY, 1);
        if (acquired == S_OK) break;
        if (acquired == WAIT_ABANDONED) return HRESULT_FROM_WIN32(WAIT_ABANDONED);
        if (acquired != WAIT_TIMEOUT) return FAILED(acquired) ? acquired : E_FAIL;
        if (std::chrono::steady_clock::now() >= deadline) return S_FALSE;
    }

	{
		D3D11ImmediateContextGuard guard(m_contextGate);
		m_D3D11Context->CopyResource(destination, source);
		// GPU 명령 제출이다. CPU에서 복사 완료를 기다리는 것은 아니다.
		m_D3D11Context->Flush();
	}

	const HRESULT released = mutex->ReleaseSync(NVENC_SHARED_INPUT_MUTEX_KEY);

	if (released != S_OK)
		return FAILED(released) ? released : E_FAIL;

	return m_D3D11Device->GetDeviceRemovedReason();
}

void D3D11NvEncoder_Impl::HandleSharedInputFailure(HRESULT hr)
{
    CheckHResult(hr, "StageFrameFromSharedSlot", NvEncErrorCode::SharedInputFailed);
    EnterFaultedState(NvEncErrorCode::SharedInputFailed, hr);
}

void D3D11NvEncoder_Impl::RequestKeyFrame() noexcept
{
	m_forceKeyFrame.store(true);
}

bool D3D11NvEncoder_Impl::SubmitFrame(std::uint64_t frameId)
{
    if (!CanSubmitFrame()) return false;
    const std::uint32_t slot = GetInputSlotIndex();
    bool occupied;
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        occupied = m_pendingFrames[slot].submitted;
    }
    if (occupied)
    {
        EnterFaultedState(NvEncErrorCode::SlotRingCorrupted);
        return false;
    }
    if (!CheckHResult(m_converter ? m_converter->Convert(slot) : E_UNEXPECTED,
        "VideoProcessor.Convert") || !MapInputResource(slot))
    {
        EnterFaultedState(NvEncErrorCode::EncoderFaulted);
        return false;
    }
    if (!EncodePicture(slot))
    {
        // 드라이버가 입력을 보유할 수 있으므로 여기서 Unmap/재사용하지 않는다.
        EnterFaultedState(NvEncErrorCode::EncoderFaulted);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        // 제출 중 오류가 발생해도 수락된 입력은 종료 시 정리할 수 있게 기록한다.
        m_pendingFrames[slot] = { frameId, true };
        ++m_inputSequence;
        ++m_pendingFrameCount;
    }
    m_pendingCv.notify_all();
    return true;
}

bool D3D11NvEncoder_Impl::WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const
{
    std::unique_lock<std::mutex> lock(m_pendingMutex);
    const bool signaled = m_pendingCv.wait_for(lock,
        std::chrono::milliseconds(timeoutMilliseconds),
        [this] { return m_pendingFrameCount == 0 || IsFaulted(); });
    return signaled && !IsFaulted() && m_pendingFrameCount == 0;
}

bool D3D11NvEncoder_Impl::WaitForOutput()
{
    std::unique_lock<std::mutex> lock(m_pendingMutex);
    m_pendingCv.wait(lock, [this]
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

// =============================================================================
// 인코드 파이프라인 (내부)
// =============================================================================

bool D3D11NvEncoder_Impl::MapInputResource(std::uint32_t slot)
{
	// EncodePicture 가 호출되기 전에 Input Resource Map 수행
	if (!m_registeredResources || !m_mappedInputBuffers || slot >= m_encodeSlotCount)
		return CheckHResult(E_UNEXPECTED, "MapInputResource: resources");

	NV_ENC_MAP_INPUT_RESOURCE mapInputResource = {};

	mapInputResource.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
	mapInputResource.registeredResource = m_registeredResources[slot];

	bool mapSucceeded = false;
	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		mapSucceeded = CheckNvEncodeApi(m_nvenc.nvEncMapInputResource(m_encoderHandle, &mapInputResource), "nvEncMapInputResource");
	}

	if (!mapSucceeded)
		return false;

	m_mappedInputBuffers[slot] = mapInputResource.mappedResource;

	return true;
}

bool D3D11NvEncoder_Impl::UnmapInputResource(std::uint32_t slot)
{
	// EncodePicture 가 끝난 뒤 Input Resource Unmap 수행
	if (!m_mappedInputBuffers || slot >= m_encodeSlotCount)
		return CheckHResult(E_UNEXPECTED, "UnmapInputResource: resources");

	if (m_mappedInputBuffers[slot])
	{
		bool unmapSucceeded = false;
		{
			D3D11ImmediateContextGuard contextGuard(m_contextGate);
			unmapSucceeded = CheckNvEncodeApi(m_nvenc.nvEncUnmapInputResource(m_encoderHandle, m_mappedInputBuffers[slot]), "nvEncUnmapInputResource", NvEncErrorCode::OutputUnmapFailed);
		}

		if (!unmapSucceeded)
			return false;

		m_mappedInputBuffers[slot] = nullptr;
	}

	return true;
}

bool D3D11NvEncoder_Impl::EncodePicture(std::uint32_t slot)
{
	// 사전에 Registered 된 Input Resource 의 Texture 를 Encode 한다.
	// 여기서의 Input 은 NV12 타입일 것이고, Output 은 H264 로 Encode 된 Bitstream Buffer 이다.
	if (!m_encoderHandle || !m_mappedInputBuffers || !m_bitstreamBuffers || slot >= m_encodeSlotCount)
	{
		return CheckHResult(E_UNEXPECTED, "EncodePicture: resources");
	}

	// Input, Output 버퍼를 가져와서 Encode Request
	NV_ENC_INPUT_PTR inputBuffer = m_mappedInputBuffers[slot];
	NV_ENC_OUTPUT_PTR outputBuffer = m_bitstreamBuffers[slot];
	if (!inputBuffer || !outputBuffer)
		return false;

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
			m_forceKeyFrame.store(true);

		return false;
	}

	const bool encodeSucceeded = CheckNvEncodeApi(nvStatus, "nvEncEncodePicture");
	if (!encodeSucceeded && forceKeyFrame)
	{
		m_forceKeyFrame.store(true);
	}

	return encodeSucceeded;
}

HRESULT D3D11NvEncoder_Impl::WaitForDeviceEvent(
    HANDLE event, HANDLE stopEvent, std::uint32_t timeoutMilliseconds) const
{
    if (!event) return E_HANDLE;
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeoutMilliseconds);
    for (;;)
    {
        if (IsFaulted() || m_completionStopping.load()) return S_FALSE;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        const DWORD slice = static_cast<DWORD>(remaining < 10 ? remaining : 10);
        HANDLE events[] = { stopEvent, event };
        const DWORD result = stopEvent
            ? ::WaitForMultipleObjects(2, events, FALSE, slice)
            : ::WaitForSingleObject(event, slice);
        if (result == WAIT_TIMEOUT) continue;
        if (result == WAIT_FAILED)
        {
            const DWORD error = ::GetLastError();
            return error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL;
        }
        if (stopEvent && result == WAIT_OBJECT_0) return S_FALSE;
        if (result == WAIT_OBJECT_0 + (stopEvent ? 1U : 0U)) return S_OK;
        return E_UNEXPECTED;
    }
}

HRESULT D3D11NvEncoder_Impl::WaitForEncodeCompletion(std::uint32_t slot, HANDLE stopEvent)
{
    if (IsFaulted() || m_completionStopping.load()) return S_FALSE;
    if (m_initParameters.enableEncodeAsync == 0U) return S_OK;
    return WaitForDeviceEvent(GetCompletionEvent(slot), stopEvent, 5'000U);
}

bool D3D11NvEncoder_Impl::ReadEncodedBitstream(std::uint32_t slot, NvEncPacket& packet)
{
	// Encode 완료를 기다리고 H264 로 Encode 된 Bitstream Buffer 를 읽어온다.
	if (!m_bitstreamBuffers || !m_packetBuffers || slot >= m_encodeSlotCount)
		return CheckHResult(E_UNEXPECTED, "ReadEncodedBitstream: resources");

	// 드라이버가 immediate context를 사용할 수 있으므로 Lock/Unlock도 게이트로 보호한다.
	// 메모리 할당과 복사는 게이트 밖에서 수행한다.
	// 동기 모드의 Lock은 드라이버에서 대기하므로 이벤트 타임아웃으로 중단할 수 없다.

	NV_ENC_LOCK_BITSTREAM lockBitstreamData = {};
	lockBitstreamData.version = NV_ENC_LOCK_BITSTREAM_VER;
	lockBitstreamData.outputBitstream = m_bitstreamBuffers[slot];
	lockBitstreamData.doNotWait = false;

	bool locked = false;
	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		locked = CheckNvEncodeApi(m_nvenc.nvEncLockBitstream(m_encoderHandle, &lockBitstreamData), "nvEncLockBitstream", NvEncErrorCode::OutputReadFailed);
	}

	if (!locked)
		return false;

	// Bitstream Result 를 저장할 슬롯 버퍼 획득
	NvEncPacketBuffer& packetBuffer = m_packetBuffers[slot];

	// 새 버퍼 할당에 성공한 뒤 교체한다. 실패하면 기존 버퍼를 유지한다.
	if (packetBuffer.streamDataCapacity < lockBitstreamData.bitstreamSizeInBytes)
	{
		try
		{
			auto newData = std::make_unique<std::uint8_t[]>(lockBitstreamData.bitstreamSizeInBytes);
			packetBuffer.streamData = std::move(newData);
			packetBuffer.streamDataCapacity = lockBitstreamData.bitstreamSizeInBytes;
		}
		catch (const std::bad_alloc&)
		{
			// 최초 할당 오류를 기록한 뒤 잠근 비트스트림을 반납한다.
			CheckHResult(E_OUTOFMEMORY, "ReadEncodedBitstream: allocation", NvEncErrorCode::OutputReadFailed);
			packetBuffer.streamDataSize = 0;
			D3D11ImmediateContextGuard guard(m_contextGate);
			CheckNvEncodeApi(m_nvenc.nvEncUnlockBitstream(m_encoderHandle, lockBitstreamData.outputBitstream), "nvEncUnlockBitstream", NvEncErrorCode::OutputReadFailed);
			return false;
		}
	}

	// NVENC 내부 Bitstream Buffer 로부터 Encode 결과를 Copy 한다.
	memcpy(packetBuffer.streamData.get(), lockBitstreamData.bitstreamBufferPtr, lockBitstreamData.bitstreamSizeInBytes);

	// 데이터 외 기타 정보 복사
	packetBuffer.streamDataSize = lockBitstreamData.bitstreamSizeInBytes;
	packetBuffer.pictureType = lockBitstreamData.pictureType;
	packetBuffer.timestamp = lockBitstreamData.outputTimeStamp;
	packetBuffer.isKeyFrame = (lockBitstreamData.pictureType == NV_ENC_PIC_TYPE_IDR);

	packet.data = packetBuffer.streamData.get();
	packet.size = packetBuffer.streamDataSize;
	packet.timestamp = packetBuffer.timestamp;
	packet.frameType = static_cast<std::uint16_t>(packetBuffer.pictureType);
	packet.isKeyFrame = packetBuffer.isKeyFrame;

	// Bitstream Buffer Unlock (Lock 과 같은 이유로 게이트 안에서)
	D3D11ImmediateContextGuard contextGuard(m_contextGate);
	return CheckNvEncodeApi(m_nvenc.nvEncUnlockBitstream(m_encoderHandle, lockBitstreamData.outputBitstream), "nvEncUnlockBitstream", NvEncErrorCode::OutputReadFailed);
}

bool D3D11NvEncoder_Impl::Flush()
{
    if (!m_encoderHandle) return true;
    if (IsFaulted()) return false;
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
            return false;
    }
    if (!WaitForPendingFrames(remainingMilliseconds()))
    {
        if (!IsFaulted())
            CheckHResult(HRESULT_FROM_WIN32(ERROR_TIMEOUT), "Flush: pending", NvEncErrorCode::OutputTimeout);
        return false;
    }
    if (m_initParameters.enableEncodeAsync == 0U) return true;
    const HRESULT hr = WaitForDeviceEvent(m_eosCompletionEvent, nullptr, remainingMilliseconds());
    if (hr != S_OK)
    {
        if (FAILED(hr))
        {
            CheckHResult(hr, "Flush: EOS");
            EnterFaultedState(NvEncErrorCode::EncoderFaulted, hr);
        }
        return false;
    }
    return true;
}

bool D3D11NvEncoder_Impl::ProcessEncodeCompletion(HANDLE stopEvent)
{
    const std::uint32_t slot = GetOutputSlotIndex();
    std::uint64_t frameId = 0;
    bool valid;
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        if (IsFaulted() || m_completionStopping.load()) return false;
        valid = m_pendingFrameCount != 0 && m_pendingFrames[slot].submitted;
        if (valid) frameId = m_pendingFrames[slot].frameId;
    }
    if (!valid)
    {
        EnterFaultedState(NvEncErrorCode::SlotRingCorrupted);
        return false;
    }
    const HRESULT waitResult = WaitForEncodeCompletion(slot, stopEvent);
    if (waitResult == S_FALSE) return false;
    if (FAILED(waitResult))
    {
        const NvEncErrorCode code = waitResult == HRESULT_FROM_WIN32(ERROR_TIMEOUT)
            ? NvEncErrorCode::OutputTimeout : NvEncErrorCode::EncoderFaulted;
        CheckHResult(waitResult, "WaitForEncodeCompletion", code);
        EnterFaultedState(code, waitResult);
        return false;
    }
    if (IsFaulted()) return false;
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
    ClearPendingFrame(slot);
    // 결과 버퍼는 완료 워커만 쓰므로 콜백이 끝날 때까지 유효하다.
    if (!IsFaulted()) InvokeEncodedPacketCallback(packet);
    return !IsFaulted();
}

void D3D11NvEncoder_Impl::ClearPendingFrame(std::uint32_t slot)
{
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_pendingFrames[slot] = {};
        ++m_outputSequence;
        --m_pendingFrameCount;
    }
    m_pendingCv.notify_all();
}

// =============================================================================
// 입력 리소스 등록
// =============================================================================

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
		return false;

	registeredResource = registerResource.registeredResource;
	return true;
}

bool D3D11NvEncoder_Impl::RegisterInputResources(void** inputFrames, std::uint32_t inputFrameCount, NV_ENC_INPUT_RESOURCE_TYPE resourceType, std::uint32_t width, std::uint32_t height, std::uint32_t pitch, NV_ENC_BUFFER_FORMAT bufferFormat)
{
	// 외부의 D3D11 BGRA Texture 를 넘겨받아 NVENC 가 접근 가능하도록 리소스로 등록한다.
	// 등록한 텍스처는 Destroy 까지 살아 있어야 하고, 크기와 수량이 고정이어야 한다.
	// (inputFrames 배열 자체는 void* 캐스팅용 임시라 호출자가 바로 해제한다)

	if (!inputFrames || !m_registeredResources)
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
				if (m_registeredResources[cleanupSlot])
				{
					CheckNvEncodeApi(m_nvenc.nvEncUnregisterResource(m_encoderHandle, m_registeredResources[cleanupSlot]), "nvEncUnregisterResource");
					m_registeredResources[cleanupSlot] = nullptr;
				}
			}
			return false;
		}

		m_registeredResources[i] = registeredPtr;
	}

	return true;
}

bool D3D11NvEncoder_Impl::SetConverterInputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount)
{
	// 외부의 BGRA D3D11 Texture 를 받아서 컨버터 Input 으로 설정
	if (!m_converter)
		return CheckHResult(E_UNEXPECTED, "SetConverterInputTextures: resources");

	return CheckHResult(m_converter->SetInputTextures(textures, bufferCount), "VideoProcessor.SetInputTextures");
}

bool D3D11NvEncoder_Impl::SetConverterOutputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount)
{
	// 외부의 NV12 D3D11 Texture 를 받아서 컨버터 Output 으로 설정
	if (!m_converter)
		return CheckHResult(E_UNEXPECTED, "SetConverterOutputTextures: resources");

	return CheckHResult(m_converter->SetOutputTextures(textures, bufferCount), "VideoProcessor.SetOutputTextures");
}

// =============================================================================
// 오류 / 콜백 통지
// =============================================================================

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
        m_encodedPacketCallback(packet, m_encodedPacketCallbackUserData);
}

void D3D11NvEncoder_Impl::InvokeErrorCallback(NvEncErrorCode errorCode)
{
    if (m_errorCallback)
        m_errorCallback(errorCode, m_errorCallbackUserData);
}

// =============================================================================
// getter / setter
// =============================================================================

void D3D11NvEncoder_Impl::GetConfig(NvEncConfig& config) const noexcept
{
	config = m_userConfig;
}

bool D3D11NvEncoder_Impl::CanSubmitFrame() const
{
    return m_encoderHandle && m_pendingFrames && m_acceptingFrames.load()
        && !IsFaulted() && GetPendingFrameCount() < m_encodeSlotCount;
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

std::uint32_t D3D11NvEncoder_Impl::GetInputSlotIndex() const
{
	return WrapRingIndex(m_inputSequence, m_encodeSlotCount);
}

std::uint32_t D3D11NvEncoder_Impl::GetOutputSlotIndex() const
{
	return WrapRingIndex(m_outputSequence, m_encodeSlotCount);
}

HANDLE D3D11NvEncoder_Impl::GetCompletionEvent(std::uint32_t slot)
{
	return m_slotCompletionEvents && slot < m_encodeSlotCount ? m_slotCompletionEvents[slot] : nullptr;
}

inline std::uint32_t D3D11NvEncoder_Impl::GetEncodeWidth() const
{
	return m_initParameters.encodeWidth;
}

inline std::uint32_t D3D11NvEncoder_Impl::GetEncodeHeight() const
{
	return  m_initParameters.encodeHeight;
}

std::uint32_t D3D11NvEncoder_Impl::GetMaxEncodeWidth() const
{
	return m_initParameters.maxEncodeWidth;
}

std::uint32_t D3D11NvEncoder_Impl::GetMaxEncodeHeight() const
{
	return m_initParameters.maxEncodeHeight;
}

NV_ENC_BUFFER_FORMAT D3D11NvEncoder_Impl::GetPixelFormat() const
{
	return m_initParameters.bufferFormat;
}

DXGI_FORMAT D3D11NvEncoder_Impl::GetD3D11Format(NV_ENC_BUFFER_FORMAT bufferFormat) const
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
		return -1;

	return value;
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

NvEncErrorInfo D3D11NvEncoder_Impl::GetLastErrorInfo() const
{
	std::lock_guard<std::mutex> lock(m_pendingMutex);

	return m_lastErrorInfo;
}