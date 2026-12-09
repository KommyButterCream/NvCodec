#include "pch.h"

#include <cstdint> // for std::uint32_t
#include "D3D11NvEncoder.h"

#include <memory> // for std::make_unique

#include "D3D11NvEncoder_Impl.h"

// =============================================================================
// 생성 / 소멸
// =============================================================================

D3D11NvEncoder::D3D11NvEncoder()
    : m_impl(std::make_unique<D3D11NvEncoder_Impl>())
{
}

D3D11NvEncoder::~D3D11NvEncoder() = default;

// =============================================================================
// 초기화 / 종료
// =============================================================================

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

// =============================================================================
// 공유 입력 풀 (생산자 디바이스 연결)
// =============================================================================

bool D3D11NvEncoder::RegisterSharedInputPool(const HANDLE* sharedHandles, std::uint32_t count)
{
	return m_impl->RegisterSharedInputPool(sharedHandles, count);
}

// =============================================================================
// 인코드 스레드 제어
// =============================================================================

bool D3D11NvEncoder::StartEncodeThread()
{
	return m_impl->StartEncodeThread();
}

void D3D11NvEncoder::StopEncodeThread()
{
	m_impl->StopEncodeThread();
}

bool D3D11NvEncoder::EnqueueFrame(const NvEncInputFrame& frame)
{
	return m_impl->EnqueueFrame(frame);
}

// =============================================================================
// 콜백 등록
// =============================================================================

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

// =============================================================================
// 상태 / 설정 조회
// =============================================================================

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