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
		// 큐에서 디코딩할 비트스트림 데이터를 하나 받아온다.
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

		// 디코딩 처리 요청
		const bool parsed = m_decoder->Parse(
			packet->data.data(),
			static_cast<std::uint32_t>(packet->size),
			packet->timestamp,
			true, 
			false,
			false);

		if (parsed)
		{
			// 출력이 여러 프레임일 수 있으므로
			// 모든 프레임 디코딩 결과를 가져와 콜백에 넘겨 처리하고
			// 디코더 출력 슬롯을 초기화, 반납한다.
			while (auto* frame = m_decoder->AcquireFrame())
			{
				m_decoder->InvokeFrameCallback(*frame);
				m_decoder->ReleaseFrame(frame);
			}
		}

		// 디코딩 완료 되었으므로 슬롯을 비우고 다음 작업 위치를 가르키도록 한다.
		m_inputQueue->ReleaseReadPacket();

		if (!parsed)
		{
			break;
		}
	}
}
