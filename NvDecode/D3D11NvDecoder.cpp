#include "pch.h"
#include "D3D11NvDecoder.h"
#include "D3D11NvDecoder_Impl.h"

#include <cstdint> // for std::uint8_t, std::uint32_t, std::uint64_t
#include <memory> // for std::make_unique

D3D11NvDecoder::D3D11NvDecoder()
	: m_impl(std::make_unique<D3D11NvDecoder_Impl>())
{
}

D3D11NvDecoder::~D3D11NvDecoder() = default;

bool D3D11NvDecoder::Initialize(
	ID3D11Device* device, 
	const NvDecConfig& config,
	ID3D11ImmediateContextGate* contextGate)
{
	return m_impl->Initialize(device, config, contextGate);
}

bool D3D11NvDecoder::Initialize(
	ID3D11Device* device,
	ID3D11ImmediateContextGate* contextGate, 
	bool sharedOutputTextureMode)
{
	NvDecConfig config = {};
	config.sharedOutputTextureMode = sharedOutputTextureMode;

	return Initialize(device, config, contextGate);
}

void D3D11NvDecoder::Destroy()
{
	m_impl->Destroy();
}

bool D3D11NvDecoder::StartDecodeThread()
{
	return m_impl->StartDecodeThread();
}

void D3D11NvDecoder::StopDecodeThread()
{
	m_impl->StopDecodeThread();
}

bool D3D11NvDecoder::EnqueuePacket(const NvDecPacket& packet)
{
	return m_impl->EnqueuePacket(packet);
}

void D3D11NvDecoder::SetFrameCallback(FrameCallback callback, void* userData)
{
	m_impl->SetFrameCallback(callback, userData);
}

void D3D11NvDecoder::SetErrorCallback(ErrorCallback callback, void* userData)
{
	m_impl->SetErrorCallback(callback, userData);
}

bool D3D11NvDecoder::Parse(
	const std::uint8_t* data,
	std::uint32_t size,
	std::uint64_t timestamp, 
	bool endOfPicture, 
	bool endOfStream, 
	bool discontinuity)
{
	return m_impl->Parse(data, size, timestamp, endOfPicture, endOfStream, discontinuity);
}

D3D11NvDecoder::Frame* D3D11NvDecoder::AcquireFrame()
{
	return m_impl->AcquireFrame();
}

void D3D11NvDecoder::ReleaseFrame(Frame* frame)
{
	m_impl->ReleaseFrame(frame);
}

bool D3D11NvDecoder::RetainFrame(const Frame& frame)
{
	return m_impl->RetainFrame(frame);
}

bool D3D11NvDecoder::GetSharedOutputPool(SharedOutputPool& pool) const
{
	return m_impl->GetSharedOutputPool(pool);
}

bool D3D11NvDecoder::IsFaulted() const noexcept
{
	return m_impl->IsFaulted();
}

NvDecErrorCode D3D11NvDecoder::GetLastError() const
{
	return m_impl->GetLastError();
}

NvDecErrorInfo D3D11NvDecoder::GetLastErrorInfo() const
{
	return m_impl->GetLastErrorInfo();
}
