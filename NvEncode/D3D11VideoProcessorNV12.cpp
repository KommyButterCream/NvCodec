#include "pch.h"

#include <cstdint> // for std::int32_t, std::uint32_t
#include "D3D11VideoProcessorNV12.h"
#include <memory> // for std::make_unique
#include "../../D3D11EngineInterface/ID3D11ImmediateContextGate.h"

D3D11VideoProcessorNV12::D3D11VideoProcessorNV12()
{
}

D3D11VideoProcessorNV12::~D3D11VideoProcessorNV12()
{
	Destroy();
}

HRESULT D3D11VideoProcessorNV12::Initialize(
	ID3D11Device* device,
	ID3D11DeviceContext* context,
	std::int32_t width,
	std::int32_t height,
	ID3D11ImmediateContextGate* contextGate)
{
	// D3D11Texture BGRA 를 NV12 로 변환하는 D3D11VideoProcessor 를 초기화 한다.

	if (!device || !context || width <= 0 || height <= 0)
	{
		return E_INVALIDARG;
	}

	Destroy();

	// 외부에서 받은 D3D11Device 와 D3D11DeviceContext 를 사용한다.
	// ComPtr 대입으로 COM 참조를 보유한다.
	m_D3D11Device = device;
	m_D3D11Context = context;
	m_contextGate = contextGate;

	HRESULT hr = S_OK;

	// D3D11 Video Device 획득
	hr = m_D3D11Device->QueryInterface(IID_PPV_ARGS(m_videoDevice.ReleaseAndGetAddressOf()));
	if (FAILED(hr))
	{
		Destroy();
		return hr;
	}

	// D3D11 Video Context 획득
	hr = m_D3D11Context->QueryInterface(IID_PPV_ARGS(m_videoContext.ReleaseAndGetAddressOf()));
	if (FAILED(hr))
	{
		Destroy();
		return hr;
	}

	// 변환을 위한 Processor Context Desc 를 설정
	D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
	desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
	desc.InputFrameRate = { 1, 1 };
	desc.InputWidth = width;
	desc.InputHeight = height;
	desc.OutputFrameRate = { 1, 1 };
	desc.OutputWidth = width;
	desc.OutputHeight = height;
	desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

	// Video Processor 에 대한 열거형 포인터를 생성
	hr = m_videoDevice->CreateVideoProcessorEnumerator(&desc, m_enum.ReleaseAndGetAddressOf());
	if (FAILED(hr))
	{
		Destroy();
		return hr;
	}

	// Video Processor 생성
	hr = m_videoDevice->CreateVideoProcessor(m_enum.Get(), 0, m_processor.ReleaseAndGetAddressOf());
	if (FAILED(hr))
	{
		Destroy();
		return hr;
	}

	// 색공간 설정
	D3D11_VIDEO_PROCESSOR_COLOR_SPACE colorSpace = {};
	colorSpace.Usage = 1;          // 0 : 재생, 1 : 비디오 처리
	colorSpace.RGB_Range = 0;      // 0 : 전체 범위(0~255), 1 : 제한된 범위(16-235)
	colorSpace.YCbCr_Matrix = 1;   // 0 : ITU-R BT.601, 1 : ITU-R BT.709
	colorSpace.YCbCr_xvYCC = 0;    // 0 : 기존 YCbCr, 1 : 확장된 YCbCr(xvYCC)
	colorSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;

	// 게이트는 호출자(D3D11NvEncoder_Impl::Initialize)가 이미 잡고 있다.
	// 여기서 다시 잡으면 게이트가 재귀 불가라 데드락이다.
	m_videoContext->VideoProcessorSetStreamColorSpace(m_processor.Get(), 0, &colorSpace);
	m_videoContext->VideoProcessorSetOutputColorSpace(m_processor.Get(), &colorSpace);

	// Input, Output 에서 처리될 프레임의 ROI 를 설정
	RECT rect = { 0, 0, (LONG)width, (LONG)height };
	m_videoContext->VideoProcessorSetStreamSourceRect(m_processor.Get(), 0, TRUE, &rect);
	m_videoContext->VideoProcessorSetStreamDestRect(m_processor.Get(), 0, TRUE, &rect);
	m_videoContext->VideoProcessorSetOutputTargetRect(m_processor.Get(), TRUE, &rect);

	return S_OK;
}

HRESULT D3D11VideoProcessorNV12::SetInputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount)
{
	// B8G8R8A8 타입의 D3D11Texture 를 받아서 VideoProcessor 의 Input 으로 설정한다.
	// BGRA->NV12 변환 전에 사용할 버퍼를 미리 설정 후 재사용 한다.

	if (!m_videoDevice || !m_enum)
	{
		return E_UNEXPECTED;
	}

	ReleaseInputViews();

	if (!textures || bufferCount == 0)
	{
		UpdateBufferCount();
		return E_INVALIDARG;
	}

	// D3D11Texture 버퍼에 대응하는 InputView 생성
	m_inputViews = std::make_unique<Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView>[]>(bufferCount);
	m_inputViewCount = bufferCount;

	for (std::uint32_t i = 0; i < bufferCount; i++)
	{
		D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inDesc = {};
		inDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
		inDesc.Texture2D.MipSlice = 0;
		inDesc.Texture2D.ArraySlice = 0;

		HRESULT hr = m_videoDevice->CreateVideoProcessorInputView(
			textures[i],
			m_enum.Get(),
			&inDesc,
			m_inputViews[i].ReleaseAndGetAddressOf());

		if (FAILED(hr))
		{
			ReleaseInputViews();
			UpdateBufferCount();
			return hr;
		}
	}

	UpdateBufferCount();

	return S_OK;
}

HRESULT D3D11VideoProcessorNV12::SetOutputTextures(ID3D11Texture2D** textures, std::uint32_t bufferCount)
{
	// NV12 타입의 D3D11Texture 를 받아서 VideoProcessor 의 Output 으로 설정한다.
	// BGRA->NV12 변환 전에 사용할 버퍼를 미리 설정 후 재사용 한다.

	if (!m_videoDevice || !m_enum)
	{
		return E_UNEXPECTED;
	}

	ReleaseOutputViews();

	if (!textures || bufferCount == 0)
	{
		UpdateBufferCount();
		return E_INVALIDARG;
	}

	// D3D11Texture 버퍼에 대응하는 OutputView 생성
	m_outputViews = std::make_unique<Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView>[]>(bufferCount);
	m_outputViewCount = bufferCount;

	for (std::uint32_t i = 0; i < bufferCount; i++)
	{
		D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outDesc = {};
		outDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
		outDesc.Texture2D.MipSlice = 0;

		HRESULT hr = m_videoDevice->CreateVideoProcessorOutputView(
			textures[i],
			m_enum.Get(),
			&outDesc,
			m_outputViews[i].ReleaseAndGetAddressOf());

		if (FAILED(hr))
		{
			ReleaseOutputViews();
			UpdateBufferCount();
			return hr;
		}
	}

	UpdateBufferCount();

	return S_OK;
}

HRESULT D3D11VideoProcessorNV12::Convert(std::uint32_t slot)
{
	// BGRA -> NV12 변환 수행
	// 사용자로 부터 입력받은 Index 의 Input View 를 Output View 에 변환 한다.

	if (!m_videoContext || !m_processor || !m_inputViews || !m_outputViews)
	{
		return E_UNEXPECTED;
	}

	const std::uint32_t availableBufferCount =
		(m_inputViewCount < m_outputViewCount) ? m_inputViewCount : m_outputViewCount;

	if (availableBufferCount == 0 || slot >= availableBufferCount)
	{
		return E_INVALIDARG;
	}

	if (!m_inputViews[slot] || !m_outputViews[slot])
	{
		return E_UNEXPECTED;
	}

	D3D11_VIDEO_PROCESSOR_STREAM stream = {};
	stream.Enable = TRUE;
	stream.pInputSurface = m_inputViews[slot].Get();

	HRESULT hr = E_FAIL;
	{
		D3D11ImmediateContextGuard contextGuard(m_contextGate);
		hr = m_videoContext->VideoProcessorBlt(
			m_processor.Get(),
			m_outputViews[slot].Get(),
			0,
			1,
			&stream
		);
	}

	return hr;
}

void D3D11VideoProcessorNV12::Destroy()
{
	// Video Processor 에서 사용된 리소스 해제

	ReleaseInputViews();
	ReleaseOutputViews();
	m_bufferCount = 0;

	m_processor.Reset();
	m_enum.Reset();
	m_videoContext.Reset();
	m_videoDevice.Reset();
	m_D3D11Context.Reset();
	m_D3D11Device.Reset();
	m_contextGate = nullptr;
}

void D3D11VideoProcessorNV12::ReleaseInputViews()
{
    m_inputViews.reset();
    m_inputViewCount = 0;
}

void D3D11VideoProcessorNV12::ReleaseOutputViews()
{
    m_outputViews.reset();
    m_outputViewCount = 0;
}

void D3D11VideoProcessorNV12::UpdateBufferCount()
{
	if (m_inputViewCount == 0 || m_outputViewCount == 0)
	{
		m_bufferCount = 0;
		return;
	}

	m_bufferCount = (m_inputViewCount < m_outputViewCount) ? m_inputViewCount : m_outputViewCount;
}