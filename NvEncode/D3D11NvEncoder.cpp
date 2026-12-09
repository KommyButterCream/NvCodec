#include "pch.h"
#include "D3D11NvEncoder.h"

#include <new> // for std::nothrow

#include "D3D11NvEncoder_Impl.h"

// =============================================================================
// 생성 / 소멸
// =============================================================================

D3D11NvEncoder::D3D11NvEncoder()
	: m_impl(new (std::nothrow) D3D11NvEncoder_Impl())
{
	// m_impl 은 이 시점 이후로 절대 null 이 아니다. 그게 클래스 불변식이고,
	// 그래서 아래 전달 메서드들이 매번 확인하지 않는다.
	//
	// 수백 바이트 할당이 실패했다면 프로세스는 이미 복구 불가능이다.
	// 조용히 넘어가고 모든 호출을 no-op 로 만들면 원인은 사라지고
	// "아무 일도 일어나지 않는" 증상만 남는다. 여기서 즉시 죽는 편이 낫다.
	if (!m_impl)
	{
		::RaiseFailFastException(nullptr, nullptr, 0);
	}
}

D3D11NvEncoder::~D3D11NvEncoder()
{
	delete m_impl;
	m_impl = nullptr;
}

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

bool D3D11NvEncoder::RegisterSharedInputPool(const HANDLE* sharedHandles, uint32_t count)
{
	return m_impl->RegisterSharedInputPool(sharedHandles, count);
}

// =============================================================================
// 인코드 스레드 제어
// =============================================================================

bool D3D11NvEncoder::StartEncodeThread()
{
	return m_impl ? m_impl->StartEncodeThread() : false;
}

void D3D11NvEncoder::StopEncodeThread()
{
	m_impl->StopEncodeThread();
}

bool D3D11NvEncoder::EnqueueFrame(const NvEncInputFrame& frame)
{
	return m_impl ? m_impl->EnqueueFrame(frame) : false;
}

void D3D11NvEncoder::SetFrameReleaseCallback(NvEncFrameReleaseCallback callback, void* userData)
{
	if (m_impl)
	{
		m_impl->SetFrameReleaseCallback(callback, userData);
	}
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

void D3D11NvEncoder::RequestKeyFrame()
{
	m_impl->RequestKeyFrame();
}

bool D3D11NvEncoder::WaitForPendingFrames(uint32_t timeoutMilliseconds) const
{
	return m_impl->WaitForPendingFrames(timeoutMilliseconds);
}

// =============================================================================
// 상태 / 설정 조회
// =============================================================================

void D3D11NvEncoder::GetConfig(NvEncConfig& config) const
{
	m_impl->GetConfig(config);
}

uint32_t D3D11NvEncoder::GetPendingFrameCount() const
{
	return m_impl->GetPendingFrameCount();
}

bool D3D11NvEncoder::IsFaulted() const
{
	return m_impl->IsFaulted();
}
