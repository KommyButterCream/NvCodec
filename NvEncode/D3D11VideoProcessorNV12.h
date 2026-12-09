#pragma once

#include <cstdint> // for std::int32_t, std::uint32_t
#include <memory> // for std::unique_ptr

#include <d3d11.h>
#include <wrl/client.h>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11VideoDevice;
struct ID3D11VideoContext;
struct ID3D11VideoProcessorEnumerator;
struct ID3D11VideoProcessor;
struct ID3D11VideoProcessorInputView;
struct ID3D11VideoProcessorOutputView;
class ID3D11ImmediateContextGate;

class D3D11VideoProcessorNV12
{
public:
	D3D11VideoProcessorNV12();
	~D3D11VideoProcessorNV12();
    D3D11VideoProcessorNV12(const D3D11VideoProcessorNV12&) = delete;
    D3D11VideoProcessorNV12& operator=(const D3D11VideoProcessorNV12&) = delete;
    D3D11VideoProcessorNV12(D3D11VideoProcessorNV12&&) = delete;
    D3D11VideoProcessorNV12& operator=(D3D11VideoProcessorNV12&&) = delete;

	// 주의: 호출자가 contextGate 를 이미 획득한 상태로 호출해야 한다.
	// (게이트는 재귀 획득이 불가능하므로 여기서 다시 잡지 않는다.)
	// 전달받은 게이트는 Convert 등 이후 호출에서 사용한다.
	HRESULT Initialize(
		ID3D11Device* device,
		ID3D11DeviceContext* context,
		std::int32_t width,
		std::int32_t height,
		ID3D11ImmediateContextGate* contextGate);

	HRESULT SetInputTextures(
		ID3D11Texture2D** textures,
		std::uint32_t bufferCount);

	HRESULT SetOutputTextures(
		ID3D11Texture2D** textures,
		std::uint32_t bufferCount);

	HRESULT Convert(std::uint32_t slot);
	void Destroy();

private:
	void ReleaseInputViews();
	void ReleaseOutputViews();
	void UpdateBufferCount();

private:
	Microsoft::WRL::ComPtr<ID3D11Device> m_D3D11Device;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_D3D11Context;
	ID3D11ImmediateContextGate* m_contextGate = nullptr;

	Microsoft::WRL::ComPtr<ID3D11VideoDevice> m_videoDevice;
	Microsoft::WRL::ComPtr<ID3D11VideoContext> m_videoContext;

	Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> m_enum;
	Microsoft::WRL::ComPtr<ID3D11VideoProcessor> m_processor;

	std::unique_ptr<Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView>[]> m_inputViews;
	std::unique_ptr<Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView>[]> m_outputViews;

	std::uint32_t m_inputViewCount = 0;
	std::uint32_t m_outputViewCount = 0;

	std::uint32_t m_bufferCount = 0;
};

