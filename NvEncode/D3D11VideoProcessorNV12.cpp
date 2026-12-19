#include "D3D11VideoProcessorNV12.h"

#include "../../D3D11Engine/Device/ID3D11ImmediateContextGate.h"

#include <cstdint> // for std::int32_t, std::uint32_t
#include <memory> // for std::make_unique
#include <utility> // for std::move

D3D11VideoProcessorNV12::D3D11VideoProcessorNV12() = default;

D3D11VideoProcessorNV12::~D3D11VideoProcessorNV12()
{
	Destroy();
}

HRESULT D3D11VideoProcessorNV12::Initialize(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    std::int32_t width,
    std::int32_t height,
    std::uint32_t slotCount,
    ID3D11ImmediateContextGate* contextGate)
{
	// D3D11Texture BGRA 를 NV12 로 변환하는 D3D11VideoProcessor 를 초기화 한다.
	if (!device || !context || width <= 0 || height <= 0 || slotCount == 0)
	{
		return E_INVALIDARG;
	}

	Destroy();

	// 외부에서 받은 D3D11Device 와 D3D11DeviceContext 를 사용한다.
	// ComPtr 대입으로 COM 참조를 보유한다.
	m_d3d11Device = device;
	m_d3d11Context = context;
	m_contextGate = contextGate;

	HRESULT hr = S_OK;

	// D3D11 Video Device 획득
	hr = m_d3d11Device->QueryInterface(IID_PPV_ARGS(m_videoDevice.ReleaseAndGetAddressOf()));
	if (FAILED(hr))
	{
		Destroy();

		return hr;
	}

	// D3D11 Video Context 획득
	hr = m_d3d11Context->QueryInterface(IID_PPV_ARGS(m_videoContext.ReleaseAndGetAddressOf()));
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
	hr = m_videoDevice->CreateVideoProcessorEnumerator(&desc, m_videoProcessorEnum.ReleaseAndGetAddressOf());
	if (FAILED(hr))
	{
		Destroy();

		return hr;
	}

	// Video Processor 생성
	hr = m_videoDevice->CreateVideoProcessor(m_videoProcessorEnum.Get(), 0, m_processor.ReleaseAndGetAddressOf());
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

	m_videoContext->VideoProcessorSetStreamColorSpace(m_processor.Get(), 0, &colorSpace);
	m_videoContext->VideoProcessorSetOutputColorSpace(m_processor.Get(), &colorSpace);

	// Input, Output 에서 처리될 프레임의 ROI 를 설정
	RECT rect = { 0, 0, (LONG)width, (LONG)height };
	m_videoContext->VideoProcessorSetStreamSourceRect(m_processor.Get(), 0, TRUE, &rect);
	m_videoContext->VideoProcessorSetStreamDestRect(m_processor.Get(), 0, TRUE, &rect);
	m_videoContext->VideoProcessorSetOutputTargetRect(m_processor.Get(), TRUE, &rect);

	m_views = std::make_unique<NV12ConvertSlotViews[]>(slotCount);
	m_slotCount = slotCount;

	return S_OK;
}

HRESULT D3D11VideoProcessorNV12::CreateTextureViews(
    std::uint32_t slot,
    ID3D11Texture2D* inputBGRA,
    ID3D11Texture2D* outputNV12)
{
	// 외부의 BGRA, NV12 D3D11 Texture2D 를 입력받아
	// BGRA -> NV12 변환을 하기 위한 View 를 생성한다.
	if (!m_videoDevice || !m_videoProcessorEnum || !m_views)
	{
		return E_UNEXPECTED;
	}

	if (slot >= m_slotCount || !inputBGRA || !outputNV12)
	{
		return E_INVALIDARG;
	}

	NV12ConvertSlotViews views;

	// Input View 생성
	D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
	inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
	inputDesc.Texture2D.MipSlice = 0;
	inputDesc.Texture2D.ArraySlice = 0;

	HRESULT hr = m_videoDevice->CreateVideoProcessorInputView(
	    inputBGRA,
	    m_videoProcessorEnum.Get(),
	    &inputDesc,
	    views.m_input.GetAddressOf());

	if (FAILED(hr))
	{
		return hr;
	}

	// Output View 생성
	D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
	outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
	outputDesc.Texture2D.MipSlice = 0;

	hr = m_videoDevice->CreateVideoProcessorOutputView(
	    outputNV12,
	    m_videoProcessorEnum.Get(),
	    &outputDesc,
	    views.m_output.GetAddressOf());

	if (FAILED(hr))
	{
		return hr;
	}

	m_views[slot] = std::move(views);

	return S_OK;
}

HRESULT D3D11VideoProcessorNV12::ConvertBGRAtoNV12(std::uint32_t slot)
{
	// BGRA -> NV12 변환 수행
	// 사용자로 부터 입력받은 Index 의 Input View 를 Output View 로 변환 한다.
	if (!m_videoContext || !m_processor || !m_views)
	{
		return E_UNEXPECTED;
	}

	if (slot >= m_slotCount)
	{
		return E_INVALIDARG;
	}

	const NV12ConvertSlotViews& views = m_views[slot];

	if (!views.m_input || !views.m_output)
	{
		return E_UNEXPECTED;
	}

	D3D11_VIDEO_PROCESSOR_STREAM stream = {};
	stream.Enable = TRUE;
	stream.pInputSurface = views.m_input.Get();

	D3D11ImmediateContextGuard contextGuard(m_contextGate);

	// BGRA -> NV12 텍스처 변환
	return m_videoContext->VideoProcessorBlt(m_processor.Get(), views.m_output.Get(), 0, 1, &stream);
}

void D3D11VideoProcessorNV12::Destroy()
{
	m_views.reset();
	m_slotCount = 0;

	m_processor.Reset();
	m_videoProcessorEnum.Reset();
	m_videoContext.Reset();
	m_videoDevice.Reset();
	m_d3d11Context.Reset();
	m_d3d11Device.Reset();
	m_contextGate = nullptr;
}
