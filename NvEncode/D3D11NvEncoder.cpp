#include "D3D11NvEncoder.h"

#include "D3D11NvEncoder_Impl.h"

#include <cstdint> // for std::uint32_t
#include <memory> // for std::make_unique

D3D11NvEncoder::D3D11NvEncoder()
    : m_impl(std::make_unique<D3D11NvEncoder_Impl>())
{
}

D3D11NvEncoder::~D3D11NvEncoder() = default;

bool D3D11NvEncoder::Initialize(
    ID3D11Device* device,
    const NvEncConfig& config,
    ID3D11ImmediateContextGate* contextGate)
{
	return m_impl->Initialize(device, config, contextGate);
}

void D3D11NvEncoder::Destroy()
{
	m_impl->Destroy();
}

bool D3D11NvEncoder::RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count)
{
	return m_impl->RegisterSharedInputPool(sharedHandles, count);
}

bool D3D11NvEncoder::StartEncodeThread()
{
	return m_impl->StartEncodeThread();
}

void D3D11NvEncoder::StopEncodeThread()
{
	m_impl->StopEncodeThread();
}

NvEncEnqueueResult D3D11NvEncoder::TryEnqueueFrame(const NvEncInputFrame& frame)
{
	return m_impl->EnqueueFrame(frame);
}

bool D3D11NvEncoder::EnqueueFrame(const NvEncInputFrame& frame)
{
	return TryEnqueueFrame(frame) == NvEncEnqueueResult::Success;
}

void D3D11NvEncoder::SetEncodedPacketCallback(EncodedPacketCallback callback, void* userData)
{
	m_impl->SetEncodedPacketCallback(callback, userData);
}

void D3D11NvEncoder::SetErrorCallback(ErrorCallback callback, void* userData)
{
	m_impl->SetErrorCallback(callback, userData);
}

void D3D11NvEncoder::SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData)
{
	m_impl->SetFrameReleaseCallback(callback, userData);
}

void D3D11NvEncoder::RequestKeyFrame() noexcept
{
	m_impl->RequestKeyFrame();
}

bool D3D11NvEncoder::WaitForPendingFrames(std::uint32_t timeoutMilliseconds) const
{
	return m_impl->WaitForPendingFrames(timeoutMilliseconds);
}

void D3D11NvEncoder::GetConfig(NvEncConfig& config) const noexcept
{
	m_impl->GetConfig(config);
}

std::uint32_t D3D11NvEncoder::GetPendingFrameCount() const
{
	return m_impl->GetPendingFrameCount();
}

bool D3D11NvEncoder::IsFaulted() const noexcept
{
	return m_impl->IsFaulted();
}

NvEncErrorCode D3D11NvEncoder::GetLastError() const noexcept
{
	return m_impl->GetLastError();
}

NvEncErrorInfo D3D11NvEncoder::GetLastErrorInfo() const
{
	return m_impl->GetLastErrorInfo();
}
