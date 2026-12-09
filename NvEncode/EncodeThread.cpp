#include "pch.h"

#include <cstdint> // for std::uint32_t, std::uint64_t
#include "EncodeThread.h"

#include "D3D11NvEncoder_Impl.h"
#include "EncodeFrameQueue.h"

#include <stdio.h> // for printf_s

EncodeThread::EncodeThread()
	: Core::Concurrency::ThreadBase(L"EncodeThread")
{
}

EncodeThread::~EncodeThread()
{
	Shutdown();
}

bool EncodeThread::Initialize(EncodeFrameQueue* queue, D3D11NvEncoder_Impl* encoder)
{
	if (!queue || !encoder)
		return false;

	Shutdown();

	m_inputQueue = queue;
	m_encoder = encoder;

	if (!Start())
	{
		m_inputQueue = nullptr;
		m_encoder = nullptr;
		return false;
	}

	return true;
}

void EncodeThread::Shutdown()
{
	// 유입 큐부터 닫아 대기 중인 리더를 깨운다
	if (m_inputQueue)
	{
		m_inputQueue->Shutdown();
	}

	// 스레드 종료
	Stop();

	if (m_encoder)
	{
		// 아직 pending 인 프레임이 남아 있으면 그 패킷은 앱에 도달하지 못한다.
		// 콜백을 여기서 떼지는 않는다 — 그건 앱이 엔코더에 등록한 것이고
		// 이 스레드가 관여할 소유물이 아니다.
		if (!m_encoder->WaitForPendingFrames(20'000U))
		{
			printf_s("[NVENC WARNING] Shutting down with %u frames still pending."
				" (faulted=%d) Their packets are dropped.\n",
				m_encoder->GetPendingFrameCount(),
				m_encoder->IsFaulted() ? 1 : 0);
		}
	}

	m_inputQueue = nullptr;
	m_encoder = nullptr;
}

void EncodeThread::Run()
{
	while (!IsStopRequested())
	{
		EncodeFrameQueue::EncodeFrameItem* frameItem = m_inputQueue->AcquireReadFrame();
		if (!frameItem)
		{
			// 큐가 닫혔으면 정상 종료다.
			// 그렇지 않다면 HELD 프레임이 남아있다는 뜻이고, 이는 프로그래밍 오류다.
			if (m_inputQueue->IsRunning())
			{
				printf_s("[NVENC ERROR] Encode thread stopping: the queue still holds a frame."
					" ReleaseReadFrame was not called.\n");
			}
			break;
		}

		const std::uint64_t frameId = frameItem->inputFrame.frameId;

		if (!m_encoder->CanSubmitFrame())
		{
			// 인코더 슬롯이 없어 이 프레임을 버린다.
			m_inputQueue->ReleaseReadFrame();
			if (m_encoder->IsFaulted())
			{
				m_inputQueue->Shutdown();
				break;
			}
			continue;
		}

		const HRESULT prepareResult =
			m_encoder->StageFrameFromSharedSlot(
				static_cast<std::uint32_t>(frameItem->inputFrame.sourceSlotId));

		m_inputQueue->ReleaseReadFrame();

		if (FAILED(prepareResult))
		{
			m_encoder->HandleSharedInputFailure(prepareResult);
			break;
		}

		if (prepareResult == S_FALSE)
		{
			continue;
		}

		if (!m_encoder->SubmitFrame(frameId))
		{
			continue;
		}
	}
}
