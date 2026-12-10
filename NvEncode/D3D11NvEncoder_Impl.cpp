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
#include "EncodeFrameMailbox.h"

#include <new> // for std::bad_alloc
#include <memory> // for std::make_unique, std::unique_ptr
#include <stdexcept> // for std::length_error
#include <vector> // for std::vector
#include <utility> // for std::move
#include <mutex> // for std::lock_guard, std::unique_lock, std::mutex
#include <chrono> // for std::chrono::steady_clock, std::chrono::milliseconds, std::chrono::duration_cast
#include <cstring> // for std::memcpy, std::memset
#include <limits> // for std::numeric_limits
#include <bit> // for std::has_single_bit

namespace
{
	// 현재 인코더가 요구하는 최소 슬롯 수다. NVENC 하드웨어의 최소 요구량을 뜻하지 않는다.
	constexpr std::uint32_t kMinEncodeBufferCount = 2U;

	inline std::uint32_t WrapRingIndex(std::uint32_t sequence, std::uint32_t bufferCount) noexcept
	{
		return sequence & (bufferCount - 1);
	}

	// 평균 비트레이트와 프레임률로 한 프레임 분량의 VBV 비트 수를 계산한다.
	// 프레임별 출력 크기 변동을 줄이기 위한 저지연 설정이다.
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
	// 워커를 종료하고 소유한 인코더 자원을 정리한다.
	Destroy();
}

bool D3D11NvEncoder_Impl::Initialize(
	ID3D11Device* device,
	const NvEncConfig& config,
	ID3D11ImmediateContextGate* contextGate)
{
	// 설정을 검증하고 인코딩 자원과 입력 메일박스를 준비한다. 시작한 세션은 먼저 Destroy해야 한다.
	if (m_inputSessionStarted)
	{
		return false;
	}

	ClearError();

	if (!ValidateInitializeArguments(device, config))
	{
		return false;
	}

	// 기존 자원 정리 중에도 전달받은 디바이스가 살아 있도록 COM 참조를 확보한다.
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

		// 콜백 연결과 입력 활성화는 StartEncodeThread에서 수행한다.
		m_inputMailbox = std::make_unique<EncodeFrameMailbox>();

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
	// 워커 합류 후 모든 자원과 콜백을 정리한다. 기록된 최초 오류는 유지한다.
	StopEncodeThread();

	// 워커 종료 후 메일박스를 파괴하며, 반납 콜백 등록은 아직 유지한다.
	m_inputMailbox.reset();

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
	// 공유 텍스처를 열고 규격을 검사한 뒤 입력 목록을 교체한다. 실패하면 기존 목록을 유지한다.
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

		auto inputs = std::make_unique<SharedInput[]>(count);

		D3D11_TEXTURE2D_DESC expected = {};
		m_slots[0].bgraTexture->GetDesc(&expected);

		for (std::uint32_t i = 0; i < count; ++i)
		{
			if (!sharedHandles[i] || sharedHandles[i] == INVALID_HANDLE_VALUE)
			{
				return CheckHResult(E_INVALIDARG, "RegisterSharedInputPool", NvEncErrorCode::SharedInputFailed);
			}

			// 생산자가 만든 공유 텍스처를 인코더 디바이스에서 연다. 새 텍스처를 복제하지 않는다.
			hr = device1->OpenSharedResource1(sharedHandles[i], IID_PPV_ARGS(inputs[i].texture.GetAddressOf()));
			if (!CheckHResult(hr, "OpenSharedResource1", NvEncErrorCode::SharedInputFailed))
			{
				return false;
			}

			// 공유 입력의 크기·포맷·샘플 설정과 keyed mutex 지원이 복사 조건에 맞는지 확인한다.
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

			// 생산자와 공유 텍스처 접근을 동기화할 keyed mutex를 얻는다.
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
	// 반납 콜백을 연결하고 완료·제출 워커를 시작하여 입력을 받는다.
	if (IsFaulted() || m_inputSessionStarted)
	{
		return false;
	}

	ClearError();

	if (!IsInitialized() || !m_frameReleaseCallback || m_sharedInputCount == 0)
	{
		return CheckHResult(E_UNEXPECTED, "StartEncodeThread: prerequisites");
	}

	// 스레드를 만들기 전에 콜백 등록을 닫는다. 실패한 시작도 재초기화가 필요하다.
	m_inputSessionStarted = true;
	try
	{
		// 워커 시작 전에 사용자 반납 콜백을 메일박스에 직접 연결한다.
		if (!m_inputMailbox->Initialize(m_frameReleaseCallback, m_frameReleaseUserData))
		{
			CheckHResult(E_FAIL, "EncodeFrameMailbox.Initialize");
			EnterFaultedState(NvEncErrorCode::EncoderFaulted);
			StopEncodeThread();

			return false;
		}

		if (!CreateEncodeCompletionThread())
		{
			CheckHResult(E_FAIL, "CreateEncodeCompletionThread");
			EnterFaultedState(NvEncErrorCode::EncoderFaulted);
			StopEncodeThread();

			return false;
		}

		m_encodeThread = std::make_unique<EncodeThread>();
		m_acceptingFrames.store(true);

		if (!m_encodeThread->Initialize(m_inputMailbox.get(), this))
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
	// 입력을 닫고 제출 워커 합류, 출력 회수, 완료 워커 합류 순으로 종료한다. 호스트의 입력 호출은 먼저 끝나야 한다.
	CloseInput();

	// 워커 소멸자가 Shutdown을 수행하고 합류한 뒤 객체를 해제한다.
	m_encodeThread.reset();

	// 제출이 끝나도 출력 회수를 위해 완료 워커는 유지한다.
	if (m_encodeCompletionThread && !IsFaulted())
	{
		if (!DrainEncoder())
		{
			EnterFaultedState(NvEncErrorCode::EncoderFaulted);
		}
	}

	DestroyEncodeCompletionThread();
}

bool D3D11NvEncoder_Impl::EnqueueFrame(const NvEncInputFrame& frame)
{
	// 입력 식별자와 실행 상태를 검사하여 최신 입력 메일박스에 접수한다.
	if (!m_encoderHandle || !m_inputMailbox || !m_inputSessionStarted || !m_encodeThread
		|| !m_frameReleaseCallback || frame.inputToken == 0 || frame.sourceSlotId < 0
		|| !m_acceptingFrames.load() || IsFaulted())
	{
		return false;
	}

	if (static_cast<std::uint64_t>(frame.sourceSlotId) >= m_sharedInputCount)
	{
		return false;
	}

	return m_inputMailbox->PostFrame(frame);
}

void D3D11NvEncoder_Impl::SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData)
{
	// 세션 시작 시도 전에 인코딩 결과 콜백과 사용자 데이터를 등록한다.
	if (m_inputSessionStarted)
	{
		return;
	}

	m_encodedPacketCallback = callback;
	m_encodedPacketCallbackUserData = userData;
}

void D3D11NvEncoder_Impl::SetErrorCallback(ErrorCallback callback, void* userData)
{
	// 세션 시작 시도 전에 오류 상태 전환 콜백과 사용자 데이터를 등록한다.
	if (m_inputSessionStarted)
	{
		return;
	}

	m_errorCallback = callback;
	m_errorCallbackUserData = userData;
}

void D3D11NvEncoder_Impl::SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData)
{
	// 세션 시작 시도 전에 공유 입력 사용권의 반납 콜백을 등록한다.
	if (m_inputSessionStarted)
	{
		return;
	}

	m_frameReleaseCallback = callback;
	m_frameReleaseUserData = userData;
}

void D3D11NvEncoder_Impl::RequestKeyFrame() noexcept
{
	// 다음 인코딩 제출에서 IDR과 SPS/PPS를 요청하도록 표시한다.
	m_forceKeyFrame.store(true);
}

bool D3D11NvEncoder_Impl::WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const
{
	// 제출된 슬롯의 출력 회수가 끝날 때까지 기다린다. 메일박스 입력과 출력 콜백 완료는 대기 대상이 아니다.
	std::unique_lock<std::mutex> lock(m_pendingMutex);

	const bool signaled = m_pendingCondition.wait_for(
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
	// 초기화에 사용한 설정을 호출자의 구조체에 복사한다.
	config = m_userConfig;
}

std::uint32_t D3D11NvEncoder_Impl::GetPendingFrameCount() const
{
	// 제출 후 아직 회수되지 않은 인코딩 슬롯 수를 조회한다.
	std::lock_guard<std::mutex> lock(m_pendingMutex);
	return m_pendingFrameCount;
}

bool D3D11NvEncoder_Impl::IsFaulted() const noexcept
{
	// 현재 세션이 복구 불가능한 오류 상태로 전환되었는지 조회한다.
	return m_faulted.load();
}

NvEncErrorCode D3D11NvEncoder_Impl::GetLastError() const noexcept
{
	// 보존 중인 최초 오류의 분류를 조회한다.
	return m_lastError.load();
}

NvEncErrorInfo D3D11NvEncoder_Impl::GetLastErrorInfo() const
{
	// 보존 중인 최초 오류의 원인과 발생 위치를 잠금으로 보호하여 복사한다.
	std::lock_guard<std::mutex> lock(m_pendingMutex);

	return m_lastErrorInfo;
}

bool D3D11NvEncoder_Impl::ValidateInitializeArguments(ID3D11Device* device, const NvEncConfig& config)
{
	// 디바이스, NV12 해상도 조건, 슬롯 수와 인코딩 설정의 기본 유효성을 검사한다.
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

bool D3D11NvEncoder_Impl::CreateEncoderResources()
{
	// 호출자가 context gate를 보유한 상태에서 NVENC 세션, 변환기, 슬롯과 EOS 이벤트를 준비한다.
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

	if (!CreateBGRAToNV12Converter())
	{
		return fail("CreateBGRAToNV12Converter");
	}

	if (!CreateEncodeTextureSlots())
	{
		return fail("CreateEncodeSlots");
	}

	if (!CreateCompletionEvent(m_eosCompletionEvent))
	{
		return fail("CreateCompletionEvent: EOS");
	}

	return true;
}

bool D3D11NvEncoder_Impl::LoadNvEncApi()
{
	// 드라이버의 API 버전 호환성을 확인하고 NVENC 함수 테이블을 채운다.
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
	// D3D11 디바이스를 사용하는 DirectX 방식의 NVENC 세션을 연다.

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

bool D3D11NvEncoder_Impl::InitializeEncoder()
{
	// 프리셋과 사용자 설정을 적용하고 비동기 지원 여부에 맞춰 NVENC 인코더를 초기화한다.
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

	// 비동기 파이프라인 지원 확인
	const std::int32_t asyncSupport = GetCapabilityValue(NV_ENC_CODEC_H264_GUID, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT);
	if (asyncSupport < 0)
	{
		return false;
	}

	m_initParameters.enableEncodeAsync = static_cast<std::uint32_t>(asyncSupport);

	return CheckNvEncodeApi(m_nvenc.nvEncInitializeEncoder(m_encoderHandle, &m_initParameters), "nvEncInitializeEncoder");
}

void D3D11NvEncoder_Impl::ApplyInitOnlyConfig(const NvEncConfig& config)
{
	// H.264 프로파일, 해상도, 색공간과 GOP 등 세션의 고정 설정을 채운다.
	m_initParameters.presetGUID = NV_ENC_PRESET_P3_GUID;
	m_initParameters.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
	m_nvencConfig.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;

	NV_ENC_CONFIG_H264& h264 = m_nvencConfig.encodeCodecConfig.h264Config;
	h264.chromaFormatIDC = 1;
	h264.repeatSPSPPS = 1U;

	// 스트림에 색공간을 명시한다. 없으면 수신측이 추측하고 색이 틀어진다.
	// 변환기의 BT.709 전체 범위 NV12 출력과 일치시킨다.
	h264.h264VUIParameters.videoSignalTypePresentFlag = 1;
	h264.h264VUIParameters.videoFullRangeFlag = 1;
	h264.h264VUIParameters.colourDescriptionPresentFlag = 1;
	h264.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
	h264.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
	h264.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;

	// 출력 재정렬과 추가 입력 대기를 피하도록 B 프레임을 사용하지 않는다.
	// 현재 회수 경로는 제출 순서대로 슬롯 하나의 출력을 처리한다.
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
	// 프레임률과 CBR 비트레이트, 한 프레임 분량의 VBV를 설정하고 추가 품질 기능을 끈다.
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

std::int32_t D3D11NvEncoder_Impl::GetCapabilityValue(GUID guidCodec, NV_ENC_CAPS capsToQuery)
{
	// 지정 코덱의 기능 값을 조회한다. 세션이 없으면 0, API 조회 실패 시 -1을 반환한다.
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

bool D3D11NvEncoder_Impl::CreateBGRAToNV12Converter()
{
	// D3D11 Video Processor 기반 BGRA→NV12 변환기를 생성하고 초기화한다.
	m_converter = std::make_unique<D3D11VideoProcessorNV12>();

	const HRESULT hr = m_converter->Initialize(
		m_D3D11Device.Get(),
		m_D3D11Context.Get(),
		static_cast<std::int32_t>(m_userConfig.width),
		static_cast<std::int32_t>(m_userConfig.height),
		m_encodeSlotCount,
		m_contextGate);

	if (!CheckHResult(hr, "VideoProcessor.Initialize"))
	{
		m_converter.reset();
		return false;
	}

	return true;
}

bool D3D11NvEncoder_Impl::CreateEncodeTextureSlots()
{
	// 각 슬롯의 텍스처와 NVENC 자원을 만들고 변환기에 입력·출력 뷰를 준비한다.
	if (!m_encoderHandle || !m_D3D11Device || !m_converter)
	{
		return CheckHResult(
			E_UNEXPECTED,
			"CreateEncodeSlots: resources");
	}

	// 공유 입력 개수와 독립적으로 인코더 슬롯을 만든다. 각 슬롯이 BGRA/NV12 텍스처를 소유한다.
	m_slots = std::make_unique<EncodeSlot[]>(m_encodeSlotCount);

	for (std::uint32_t i = 0; i < m_encodeSlotCount; ++i)
	{
		EncodeSlot& slot = m_slots[i];

		// Encode Slot 생성
		if (!CreateSlotResources(slot))
		{
			return false;
		}

		// Nv12 변환 컨버터에 슬롯의 텍스처를 미리 등록하여 view 생성
		if (!CheckHResult(
			m_converter->CreateTextureViews(
				i,
				slot.bgraTexture.Get(),
				slot.nv12Texture.Get()),
			"VideoProcessor.SetSlotTextures"))
		{
			return false;
		}
	}

	return true;
}

bool D3D11NvEncoder_Impl::CreateSlotResources(EncodeSlot& slot)
{
	// 슬롯의 BGRA/NV12 텍스처, NVENC 입력 등록, 출력 버퍼와 완료 이벤트를 준비한다.
	// BGRA8 텍스처 생성
	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = m_userConfig.width;
	desc.Height = m_userConfig.height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;

	HRESULT hr = m_D3D11Device->CreateTexture2D(
		&desc,
		nullptr,
		slot.bgraTexture.GetAddressOf());

	if (!CheckHResult(hr, "CreateTexture2D: BGRA"))
	{
		return false;
	}

	// NV12 텍스처 생성
	desc.Format = DXGI_FORMAT_NV12;

	hr = m_D3D11Device->CreateTexture2D(
		&desc,
		nullptr,
		slot.nv12Texture.GetAddressOf());

	if (!CheckHResult(hr, "CreateTexture2D: NV12"))
	{
		return false;
	}

	// D3D11 NV12 텍스처를 NVENC 입력 자원으로 한 번 등록하여 재사용한다.
	NV_ENC_REGISTER_RESOURCE resource = {};
	resource.version = NV_ENC_REGISTER_RESOURCE_VER;
	resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
	resource.resourceToRegister = slot.nv12Texture.Get();
	resource.width = m_userConfig.width;
	resource.height = m_userConfig.height;
	resource.pitch = m_userConfig.width;
	resource.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
	resource.bufferUsage = NV_ENC_INPUT_IMAGE;

	if (!CheckNvEncodeApi(
		m_nvenc.nvEncRegisterResource(
			m_encoderHandle, &resource),
		"nvEncRegisterResource"))
	{
		return false;
	}

	slot.registeredResource = resource.registeredResource;

	// NVENC 출력 버퍼를 생성해 핸들을 보관한다. CPU 주소는 출력 회수 시 잠금으로 얻는다.
	NV_ENC_CREATE_BITSTREAM_BUFFER bitstream = {};
	bitstream.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;

	if (!CheckNvEncodeApi(
		m_nvenc.nvEncCreateBitstreamBuffer(
			m_encoderHandle, &bitstream),
		"nvEncCreateBitstreamBuffer"))
	{
		return false;
	}

	slot.bitstream = bitstream.bitstreamBuffer;

	// 인코딩 완료 이벤트를 생성한다.
	return CreateCompletionEvent(slot.completionEvent);
}

bool D3D11NvEncoder_Impl::CreateCompletionEvent(HANDLE& event)
{
	// 비동기 모드에서 완료 이벤트를 생성해 NVENC에 등록한다. 동기 모드에서는 생성하지 않는다.
	if (m_initParameters.enableEncodeAsync == 0U)
	{
		return true;
	}

	// 이벤트 생성
	HANDLE created = ::CreateEvent(nullptr, FALSE, FALSE, nullptr);

	if (!created)
	{
		const DWORD error = ::GetLastError();
		const HRESULT hr = error != ERROR_SUCCESS
			? HRESULT_FROM_WIN32(error)
			: E_FAIL;

		return CheckHResult(hr, "CreateEvent");
	}

	// NvENC 에 완료 이벤트 등록
	NV_ENC_EVENT_PARAMS parameters = {};
	parameters.version = NV_ENC_EVENT_PARAMS_VER;
	parameters.completionEvent = created;

	if (!CheckNvEncodeApi(
		m_nvenc.nvEncRegisterAsyncEvent(
			m_encoderHandle, &parameters),
		"nvEncRegisterAsyncEvent"))
	{
		::CloseHandle(created);
		return false;
	}

	// 등록에 성공한 이벤트만 호출자가 전달한 핸들에 저장한다.
	event = created;

	return true;
}

bool D3D11NvEncoder_Impl::CreateEncodeCompletionThread()
{
	// 출력 완료 대기와 비트스트림 회수를 담당할 워커를 생성하고 시작한다.
	m_encodeCompletionThread = std::make_unique<EncodeCompletionThread>();

	if (!m_encodeCompletionThread->Initialize(this))
	{
		m_encodeCompletionThread.reset();

		return false;
	}

	return true;
}

bool D3D11NvEncoder_Impl::IsInitialized() const noexcept
{
	// 마지막으로 생성하는 입력 메일박스와 세션으로 초기화 완료를 판단한다. 실행·정지 이력과는 별개다.
	// Initialize·Destroy와 동시에 호출하지 않는다.
	return m_encoderHandle != nullptr && m_inputMailbox != nullptr;
}

bool D3D11NvEncoder_Impl::CanSubmitFrame() const
{
	// 자원과 실행 상태가 유효하고 다음 입력을 제출할 빈 슬롯이 있는지 확인한다.
	return m_encoderHandle &&
		   m_slots &&
		   m_acceptingFrames.load() &&
		   !IsFaulted() &&
		   GetPendingFrameCount() < m_encodeSlotCount;
}

bool D3D11NvEncoder_Impl::WaitForInputSlot()
{
	// 인코딩 슬롯에 빈자리가 생길 때까지 기다린다. 입력 차단이나 오류 발생 시 대기를 끝낸다.
	std::unique_lock<std::mutex> lock(m_pendingMutex);

	m_pendingCondition.wait(lock, [this]
		{
			return !m_acceptingFrames.load()
				|| IsFaulted()
				|| m_pendingFrameCount < m_encodeSlotCount;
		});

	return m_acceptingFrames.load() && !IsFaulted();
}

HRESULT D3D11NvEncoder_Impl::StageFrameFromSharedSlot(std::uint32_t sourceSlot, std::uint32_t encodeSlot)
{
	// 공유 텍스처 접근권을 얻어 슬롯의 BGRA 텍스처로 복사 명령을 제출한다. 건너뛰면 S_FALSE를 반환한다.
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

	ID3D11Texture2D* source = m_sharedInputs[sourceSlot].texture.Get();		// 생산자 풀의 공유 자원 참조
	ID3D11Texture2D* destination = m_slots[encodeSlot].bgraTexture.Get();	// 인코더 전용 슬롯의 복사 대상
	IDXGIKeyedMutex* mutex = m_sharedInputs[sourceSlot].mutex.Get();		// 생산자 풀의 공유 자원 참조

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

		// 공유 텍스처의 keyed mutex를 획득한다. 인코더 context gate와는 별개다.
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
		m_D3D11Context->Flush();
	}

	// 공유 텍스처 접근권을 반납한다. 캡처 사용권 반납 콜백과는 별개다.
	const HRESULT released = mutex->ReleaseSync(NVENC_SHARED_INPUT_MUTEX_KEY);

	if (released != S_OK)
	{
		return FAILED(released) ? released : E_FAIL;
	}

	return m_D3D11Device->GetDeviceRemovedReason();
}

bool D3D11NvEncoder_Impl::SubmitFrame(std::uint32_t encodeSlot, std::uint64_t frameId)
{
	// 슬롯의 BGRA를 NV12로 변환하고 매핑·인코딩 요청 후 출력 회수에 필요한 제출 정보를 기록한다.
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

	// BGRA -> NV12 변환
	const HRESULT converted = m_converter ? m_converter->ConvertBGRAtoNV12(encodeSlot) : E_UNEXPECTED;
	if (!CheckHResult(converted, "VideoProcessor.Convert"))
	{
		EnterFaultedState(NvEncErrorCode::EncoderFaulted);
		return false;
	}

	// NV12 텍스처를 NVENC 입력으로 매핑한다. CPU 읽기용 D3D11 Map이 아니다.
	// 출력 회수를 마친 뒤 완료 워커가 매핑을 해제한다.
	if (!MapInputResource(encodeSlot))
	{
		EnterFaultedState(NvEncErrorCode::EncoderFaulted);
		return false;
	}

	// NVENC에 인코딩을 제출한다. 이 호출의 반환이 출력 회수 완료를 뜻하지 않는다.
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

	m_pendingCondition.notify_all();

	return true;
}

bool D3D11NvEncoder_Impl::MapInputResource(std::uint32_t slot)
{
	// 등록한 NV12 텍스처를 NVENC 입력으로 매핑하고 제출용 핸들을 저장한다.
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
		mapSucceeded = CheckNvEncodeApi(m_nvenc.nvEncMapInputResource(
			m_encoderHandle, &mapInputResource),
			"nvEncMapInputResource");
	}

	if (!mapSucceeded)
	{
		return false;
	}

	m_slots[slot].mappedInput = mapInputResource.mappedResource;

	return true;
}

bool D3D11NvEncoder_Impl::EncodePicture(std::uint32_t slot)
{
	// 매핑된 NV12 입력과 출력 버퍼로 H.264 인코딩을 요청한다. 비트스트림 회수는 완료 워커가 수행한다.
	if (!m_encoderHandle || !m_slots || slot >= m_encodeSlotCount)
	{
		return CheckHResult(E_UNEXPECTED, "EncodePicture: resources");
	}

	// 이 슬롯의 매핑된 입력 핸들과 출력 버퍼 핸들을 사용한다.
	NV_ENC_INPUT_PTR inputBuffer = m_slots[slot].mappedInput;
	NV_ENC_OUTPUT_PTR outputBuffer = m_slots[slot].bitstream;

	if (!inputBuffer || !outputBuffer)
	{
		return false;
	}

	// 프레임 제출 정보를 채운다. 완료 이벤트는 비동기 모드에서만 존재한다.
	NV_ENC_PIC_PARAMS picParams = {};
	picParams.version = NV_ENC_PIC_PARAMS_VER;
	picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
	picParams.inputTimeStamp = m_timestamp++;
	picParams.inputBuffer = inputBuffer;
	picParams.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
	picParams.inputWidth = m_userConfig.width;
	picParams.inputHeight = m_userConfig.height;
	picParams.frameIdx = m_inputSequence;
	picParams.outputBitstream = outputBuffer;
	picParams.completionEvent = GetCompletionEvent(slot);
	const bool forceKeyFrame = m_forceKeyFrame.exchange(false);

	if (forceKeyFrame)
	{
		// 키프레임 강제 시 IDR, SPS/PPS 요청
		picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
	}

	// 실제 인코딩 수행 요청
	NVENCSTATUS nvStatus = NV_ENC_ERR_GENERIC;
	{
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

std::uint32_t D3D11NvEncoder_Impl::GetInputSlotIndex() const noexcept
{
	// 제출 순번을 다음 입력에 사용할 링 슬롯 인덱스로 변환한다.
	return WrapRingIndex(m_inputSequence, m_encodeSlotCount);
}

bool D3D11NvEncoder_Impl::WaitForOutput()
{
	// 회수할 제출 슬롯이 생길 때까지 기다린다. GPU 완료 자체는 여기서 기다리지 않는다.
	std::unique_lock<std::mutex> lock(m_pendingMutex);

	m_pendingCondition.wait(
		lock,
		[this]
	{
		return m_pendingFrameCount != 0 || IsFaulted() || m_completionStopping.load();
	});

	return !IsFaulted() && !m_completionStopping.load();
}

bool D3D11NvEncoder_Impl::ProcessEncodeCompletion(HANDLE stopEvent)
{
	// 다음 슬롯의 완료를 기다려 비트스트림을 회수하고 슬롯을 반납한 뒤 결과 콜백을 호출한다.
	// 인코딩 결과를 가져올 슬롯 인덱스 획득
	const std::uint32_t slot = GetOutputSlotIndex();

	std::uint64_t frameId = 0;
	bool valid = false;

	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);

		if (IsFaulted() || m_completionStopping.load())
		{
			return false;
		}

		valid = m_slots && slot < m_encodeSlotCount && m_pendingFrameCount != 0 && m_slots[slot].pending.submitted;

		if (valid)
		{
			// 출력 패킷을 원본 입력과 연결할 프레임 식별자를 보관한다.
			frameId = m_slots[slot].pending.frameId;
		}
	}

	if (!valid)
	{
		EnterFaultedState(NvEncErrorCode::SlotRingCorrupted);

		return false;
	}

	// 인코딩 완료 이벤트를 대기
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

	// 인코딩 결과 비트스트림을 복사해온다.
	// NVENC 출력 잠금을 해제한 뒤에도 콜백에 전달할 수 있도록 CPU 저장소에 복사한다.
	NvEncPacket packet = {};
	if (!ReadEncodedBitstream(slot, packet))
	{
		EnterFaultedState(NvEncErrorCode::OutputReadFailed);

		return false;
	}

	// 인코딩 및 결과 복사까지 완료했으므로 해당 슬롯 리소스 unmap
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

HRESULT D3D11NvEncoder_Impl::WaitForEncodeCompletion(std::uint32_t slot, HANDLE stopEvent)
{
	// 비동기 모드에서 슬롯 완료 이벤트를 기다린다. 동기 모드의 완료 대기는 비트스트림 잠금에서 수행한다.
	// 인코딩 완료 이벤트를 대기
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
	// 제한 시간 안에서 완료 이벤트를 기다리며 정지·오류를 확인한다. 대기 중단은 S_FALSE로 구분한다.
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

		const auto remaining =
			std::chrono::duration_cast<std::chrono::milliseconds>(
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
			// 타임 아웃이면 반복 체크 한다.
			continue;
		}

		if (result == WAIT_FAILED)
		{
			const DWORD error = ::GetLastError();

			return error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL;
		}

		if (stopEvent && result == WAIT_OBJECT_0)
		{
			// 중지 요청 처리
			return S_FALSE;
		}

		if (result == WAIT_OBJECT_0 + (stopEvent ? 1U : 0U))
		{
			// 인코딩 완료 이벤트 수신 성공
			return S_OK;
		}

		return E_UNEXPECTED;
	}
}

bool D3D11NvEncoder_Impl::ReadEncodedBitstream(std::uint32_t slot, NvEncPacket& packet)
{
	// NVENC 출력을 잠가 CPU 저장소에 복사하고 잠금을 해제한다. 결과 패킷은 이 저장소를 빌려 본다.
	packet = {};

	if (!m_encoderHandle || !m_slots || slot >= m_encodeSlotCount)
	{
		return CheckHResult(
			E_UNEXPECTED,
			"ReadEncodedBitstream: resources",
			NvEncErrorCode::OutputReadFailed);
	}

	NV_ENC_LOCK_BITSTREAM output = {};
	output.version = NV_ENC_LOCK_BITSTREAM_VER;
	output.outputBitstream = m_slots[slot].bitstream;
	output.doNotWait = false;

	bool locked = false;

	{
		D3D11ImmediateContextGuard guard(m_contextGate);

		// 인코딩 결과 비트스트림을 가져온다.
		locked = CheckNvEncodeApi(
			m_nvenc.nvEncLockBitstream(m_encoderHandle, &output),
			"nvEncLockBitstream",
			NvEncErrorCode::OutputReadFailed);
	}

	if (!locked)
	{
		return false;
	}

	// 자동 Unlock 을 위한 Deleter
	const auto bitstreamDeleter = [this](NV_ENC_OUTPUT_PTR bitstream)
		{
			D3D11ImmediateContextGuard guard(m_contextGate);

			return CheckNvEncodeApi(
				m_nvenc.nvEncUnlockBitstream(m_encoderHandle, bitstream),
				"nvEncUnlockBitstream",
				NvEncErrorCode::OutputReadFailed);
		};

	// 버퍼 자체가 아니라, 이번 Lock에 대한 Unlock 책임을 보유한다.
	std::unique_ptr<void, decltype(bitstreamDeleter)> bitstreamLock(output.outputBitstream, bitstreamDeleter);

	// 인코딩 결과 비트스트림 크기
	const std::uint32_t size = output.bitstreamSizeInBytes;

	if (size != 0 && !output.bitstreamBufferPtr)
	{
		return CheckHResult(
			E_POINTER,
			"ReadEncodedBitstream: data",
			NvEncErrorCode::OutputReadFailed);
	}

	try
	{
		// 출력 크기에 맞춰 CPU 저장소의 크기를 조정하고 필요하면 용량을 늘린다.
		m_outputBytes.resize(size);
	}
	catch (const std::bad_alloc&)
	{
		return CheckHResult(
			E_OUTOFMEMORY,
			"ReadEncodedBitstream: allocation",
			NvEncErrorCode::OutputReadFailed);
	}
	catch (const std::length_error&)
	{
		return CheckHResult(
			E_INVALIDARG,
			"ReadEncodedBitstream: size",
			NvEncErrorCode::OutputReadFailed);
	}

	if (size != 0)
	{
		// 내부 인코딩 결과를 복사하여 저장 및 처리한다.
		std::memcpy(m_outputBytes.data(), output.bitstreamBufferPtr, size);
	}

	NvEncPacket completed = {};
	completed.data = m_outputBytes.data();
	completed.size = size;
	completed.timestamp = output.outputTimeStamp;
	completed.frameType = static_cast<std::uint16_t>(output.pictureType);
	completed.isKeyFrame = output.pictureType == NV_ENC_PIC_TYPE_IDR;

	// 정상 경로에서는 결과를 확인하고, 소멸자의 중복 Unlock을 막는다.
	if (!bitstreamDeleter(bitstreamLock.release()))
	{
		return false;
	}

	packet = completed;

	return true;
}

bool D3D11NvEncoder_Impl::UnmapInputResource(std::uint32_t slot)
{
	// 출력 회수를 마친 슬롯의 NVENC 입력 매핑을 해제한다. 실패하면 핸들을 유지한다.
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

void D3D11NvEncoder_Impl::ClearPendingFrame(std::uint32_t slot)
{
	// 슬롯의 제출 상태를 비우고 회수 순번과 대기 개수를 갱신한 뒤 대기자를 깨운다.
	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);

		// 텍스처와 핸들은 유지하고 제출 정보만 반납한다.
		m_slots[slot].pending = {};
		++m_outputSequence;
		--m_pendingFrameCount;
	}

	m_pendingCondition.notify_all();
}

std::uint32_t D3D11NvEncoder_Impl::GetOutputSlotIndex() const noexcept
{
	// 회수 순번을 다음 출력에 사용할 링 슬롯 인덱스로 변환한다.
	return WrapRingIndex(m_outputSequence, m_encodeSlotCount);
}

HANDLE D3D11NvEncoder_Impl::GetCompletionEvent(std::uint32_t slot) const noexcept
{
	// 유효한 슬롯의 완료 이벤트를 조회한다. 동기 모드 또는 잘못된 슬롯은 nullptr이다.
	return m_slots && slot < m_encodeSlotCount ? m_slots[slot].completionEvent : nullptr;
}

void D3D11NvEncoder_Impl::CloseInput()
{
	// 새 입력을 차단하고 슬롯 대기자와 메일박스 대기자를 깨운다. 워커 합류는 하지 않는다.
	{
		// 슬롯 대기 조건 변경과 대기 진입을 같은 mutex로 보호한다.
		std::lock_guard<std::mutex> lock(m_pendingMutex);
		m_acceptingFrames.store(false);
	}

	m_pendingCondition.notify_all();

	if (m_inputMailbox)
	{
		m_inputMailbox->Shutdown();
	}
}

bool D3D11NvEncoder_Impl::DrainEncoder()
{
	// EOS를 제출하고 남은 슬롯 회수와 비동기 EOS 완료를 하나의 제한 시간 안에 기다린다.
	if (!m_encoderHandle)
	{
		return true;
	}

	if (IsFaulted())
	{
		return false;
	}

	// 출력 회수와 EOS 대기에 하나의 제한 시간을 사용한다.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5'000);

	const auto remainingMilliseconds = [&]() -> std::uint32_t
		{
			const auto remaining =
				std::chrono::duration_cast<std::chrono::milliseconds>(
					deadline - std::chrono::steady_clock::now()).count();

			return remaining > 0
				? static_cast<std::uint32_t>(remaining)
				: 0U;
		};

	// EOS로 입력의 끝을 알린다. 남은 출력은 완료 워커가 회수한다.
	NV_ENC_PIC_PARAMS picture = {};
	picture.version = NV_ENC_PIC_PARAMS_VER;
	picture.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
	picture.completionEvent = m_eosCompletionEvent;

	{
		D3D11ImmediateContextGuard guard(m_contextGate);

		if (!CheckNvEncodeApi(
			m_nvenc.nvEncEncodePicture(m_encoderHandle, &picture),
			"nvEncEncodePicture: EOS"))
		{
			return false;
		}
	}

	// 완료 워커가 제출된 프레임을 회수하도록 기다린다.
	if (!WaitForPendingFrames(remainingMilliseconds()))
	{
		if (!IsFaulted())
		{
			CheckHResult(
				HRESULT_FROM_WIN32(ERROR_TIMEOUT),
				"DrainEncoder: pending",
				NvEncErrorCode::OutputTimeout);
		}

		return false;
	}

	if (m_initParameters.enableEncodeAsync == 0U)
	{
		// 비동기 인코딩을 사용하지 않는 경우 이벤트 대기를 할 필요가 없다.
		return true;
	}

	const HRESULT hr = WaitForDeviceEvent(
		m_eosCompletionEvent,
		nullptr,
		remainingMilliseconds());

	if (hr == S_OK)
	{
		return true;
	}

	// S_FALSE는 오류 상태나 정지 요청에 따른 대기 중단이다.
	if (FAILED(hr))
	{
		const NvEncErrorCode code =
			hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)
			? NvEncErrorCode::OutputTimeout
			: NvEncErrorCode::EncoderFaulted;

		CheckHResult(hr, "DrainEncoder: EOS", code);
	}

	return false;
}

void D3D11NvEncoder_Impl::RequestCompletionStop()
{
	// 완료 워커의 정지 상태를 설정하고 출력 대기자를 깨운다.
	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);
		m_completionStopping.store(true);
	}

	m_pendingCondition.notify_all();
}

void D3D11NvEncoder_Impl::DestroyEncodeCompletionThread()
{
	// 완료 워커를 파괴한다. 소멸자가 대기를 깨우고 스레드 합류를 수행한다.
	m_encodeCompletionThread.reset();
}

void D3D11NvEncoder_Impl::DestroyEncoderResources()
{
	// 워커 합류 후 NVENC 자원과 세션을 먼저 해제하고 변환기·텍스처·공유 입력 참조를 정리한다.
	// NVENC 자원은 세션이 살아 있을 때 해제한다.
	if (m_slots)
	{
		for (std::uint32_t i = 0; i < m_encodeSlotCount; ++i)
		{
			ReleaseSlotNvEncResources(m_slots[i]);
		}
	}

	DestroyCompletionEvent(m_eosCompletionEvent);
	DestroyEncoder();

	// 세션 정리가 끝날 때까지 입력 텍스처의 COM 참조를 유지한다.
	DestroyBGRAToNV12Converter();
	DestroyEncodeSlots();
	UnregisterSharedInputPool();
}

void D3D11NvEncoder_Impl::ReleaseSlotNvEncResources(EncodeSlot& slot)
{
	// 세션이 유효한 동안 슬롯의 입력 매핑, 자원 등록, 출력 버퍼와 완료 이벤트를 해제한다.
	if (slot.mappedInput)
	{
		if (m_encoderHandle)
		{
			CheckNvEncodeApi(
				m_nvenc.nvEncUnmapInputResource(
					m_encoderHandle, slot.mappedInput),
				"nvEncUnmapInputResource",
				NvEncErrorCode::OutputUnmapFailed);
		}

		slot.mappedInput = nullptr;
	}

	if (slot.registeredResource)
	{
		if (m_encoderHandle)
		{
			CheckNvEncodeApi(
				m_nvenc.nvEncUnregisterResource(
					m_encoderHandle, slot.registeredResource),
				"nvEncUnregisterResource");
		}

		slot.registeredResource = nullptr;
	}

	if (slot.bitstream)
	{
		if (m_encoderHandle)
		{
			CheckNvEncodeApi(
				m_nvenc.nvEncDestroyBitstreamBuffer(
					m_encoderHandle, slot.bitstream),
				"nvEncDestroyBitstreamBuffer");
		}

		slot.bitstream = nullptr;
	}

	DestroyCompletionEvent(slot.completionEvent);
}

void D3D11NvEncoder_Impl::DestroyCompletionEvent(HANDLE& event)
{
	// 완료 이벤트의 NVENC 등록을 해제하고 Windows 핸들을 닫는다.
	if (!event)
	{
		return;
	}

	if (m_encoderHandle)
	{
		NV_ENC_EVENT_PARAMS parameters = {};
		parameters.version = NV_ENC_EVENT_PARAMS_VER;
		parameters.completionEvent = event;

		CheckNvEncodeApi(
			m_nvenc.nvEncUnregisterAsyncEvent(
				m_encoderHandle, &parameters),
			"nvEncUnregisterAsyncEvent");
	}

	::CloseHandle(event);

	event = nullptr;
}

void D3D11NvEncoder_Impl::DestroyEncoder()
{
	// NVENC 세션을 종료하고 세션 핸들을 비운다.
	if (!m_encoderHandle)
	{
		return;
	}

	CheckNvEncodeApi(m_nvenc.nvEncDestroyEncoder(m_encoderHandle), "nvEncDestroyEncoder");
	m_encoderHandle = nullptr;
}

void D3D11NvEncoder_Impl::DestroyBGRAToNV12Converter()
{
	// 변환기와 변환기가 보유한 Video Processor 자원·텍스처 뷰를 해제한다.
	m_converter.reset();
}

void D3D11NvEncoder_Impl::DestroyEncodeSlots()
{
	// NVENC 세션 정리 후 슬롯 텍스처와 CPU 출력 저장소를 해제하고 링 상태를 초기화한다.
	m_slots.reset();

	std::vector<std::uint8_t>{}.swap(m_outputBytes);

	m_pendingFrameCount = 0;
	m_inputSequence = 0;
	m_outputSequence = 0;
}

void D3D11NvEncoder_Impl::UnregisterSharedInputPool()
{
	// 인코더가 열어 둔 공유 텍스처와 keyed mutex 참조를 해제한다. 생산자의 원본 핸들은 닫지 않는다.
	m_sharedInputs.reset();
	m_sharedInputCount = 0;
}

void D3D11NvEncoder_Impl::HandleSharedInputFailure(HRESULT hr)
{
	// 공유 입력 접근 오류를 기록하고 세션을 오류 상태로 전환한다.
	CheckHResult(hr, "StageFrameFromSharedSlot", NvEncErrorCode::SharedInputFailed);

	EnterFaultedState(NvEncErrorCode::SharedInputFailed, hr);
}

void D3D11NvEncoder_Impl::ClearError()
{
	// 보존된 오류 분류와 상세를 초기화한다. 세션의 Faulted 상태는 변경하지 않는다.
	std::lock_guard<std::mutex> lock(m_pendingMutex);

	m_lastErrorInfo = {};
	m_lastError.store(NvEncErrorCode::None);
}

void D3D11NvEncoder_Impl::RecordError(const NvEncErrorInfo& error)
{
	// 최초 오류만 저장하여 정리 과정이나 후속 작업의 오류가 원인을 덮어쓰지 않게 한다.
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
	// HRESULT의 성공 여부를 반환하고 실패하면 원본 값과 작업 이름을 기록한다.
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
	// NVENC 호출의 성공 여부를 반환하고 실패하면 원본 상태 값과 작업 이름을 기록한다.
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

void D3D11NvEncoder_Impl::EnterFaultedState(NvEncErrorCode errorCode, HRESULT detail)
{
	// 세션을 한 번만 오류 상태로 전환하고 입력을 차단한 뒤 최초 오류를 콜백으로 알린다.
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
		m_faulted.store(true);
	}

	// 워커에서도 호출되므로 입력 차단만 하고 합류는 하지 않는다.
	CloseInput();

	// 콜백은 잠금 밖에서 호출
	InvokeErrorCallback(reportedCode);
}

void D3D11NvEncoder_Impl::InvokeEncodedPacketCallback(const NvEncPacket& packet)
{
	// 내부 출력 저장소를 빌려 보는 패킷을 등록된 콜백에 전달한다.
	if (m_encodedPacketCallback)
	{
		m_encodedPacketCallback(packet, m_encodedPacketCallbackUserData);
	}
}

void D3D11NvEncoder_Impl::InvokeErrorCallback(NvEncErrorCode errorCode)
{
	// 등록된 오류 콜백에 오류 분류와 사용자 데이터를 전달한다.
	if (m_errorCallback)
	{
		m_errorCallback(errorCode, m_errorCallbackUserData);
	}
}
