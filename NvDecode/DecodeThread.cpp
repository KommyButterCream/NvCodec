#include "pch.h"
#include "DecodeThread.h"

#include "D3D11NvDecoder_Impl.h"
#include "DecodePacketQueue.h"

#include <cstdint> // for std::uint32_t

DecodeThread::DecodeThread()
	: Core::Concurrency::ThreadBase(L"DecodeThread")
{
}

DecodeThread::~DecodeThread()
{
	Shutdown();
}

bool DecodeThread::Initialize(DecodePacketQueue* queue, D3D11NvDecoder_Impl* decoder)
{
	if (!queue || !decoder)
	{
		return false;
	}

	Shutdown();

	m_inputQueue = queue;
	m_decoder = decoder;

	if (!Start())
	{
		m_inputQueue = nullptr;
		m_decoder = nullptr;
		return false;
	}

	return true;
}

void DecodeThread::Shutdown()
{
	// 유입 큐부터 닫아 대기 중인 리더를 깨운다
	if (m_inputQueue)
	{
		m_inputQueue->Shutdown();
	}

	// 스레드 종료
	Stop();

	m_inputQueue = nullptr;
	m_decoder = nullptr;
}

void DecodeThread::Run()
{
	// 입력 획득 → 파싱 → 출력 전달 → 입력 반납 순서로 처리한다.
	while (!IsStopRequested() && !m_decoder->IsFaulted())
	{
		const auto* packet = m_inputQueue->AcquireReadPacket();
		if (!packet)
		{
			if (m_inputQueue->IsRunning())
			{
				m_decoder->EnterFaultedState(NvDecErrorCode::DecoderFaulted, E_UNEXPECTED, "DecodeThread: held packet");
				m_decoder->DispatchPendingErrorNotifications();
			}

			break;
		}

		// 큐가 크기 0 입력과 uint32_t 범위를 넘는 패킷을 차단한다.
		const bool parsed = m_decoder->Parse(
			packet->data.data(),
			static_cast<std::uint32_t>(packet->size),
			packet->timestamp,
			true, 
			false,
			false);

		if (parsed)
		{
			while (auto* frame = m_decoder->AcquireFrame())
			{
				m_decoder->InvokeFrameCallback(*frame);
				m_decoder->ReleaseFrame(frame);
			}
		}

		m_inputQueue->ReleaseReadPacket();

		if (!parsed)
		{
			break;
		}
	}
}
