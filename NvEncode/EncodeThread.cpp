#include "pch.h"

#include <cstdint> // for std::uint32_t, std::uint64_t

#include "EncodeThread.h"
#include "D3D11NvEncoder_Impl.h"
#include "EncodeFrameMailbox.h"

EncodeThread::EncodeThread()
	: Core::Concurrency::ThreadBase(L"EncodeThread")
{
}

EncodeThread::~EncodeThread()
{
	Shutdown();
}

bool EncodeThread::Initialize(EncodeFrameMailbox* mailbox, D3D11NvEncoder_Impl* encoder)
{
	if (!mailbox || !encoder)
	{
		return false;
	}

	Shutdown();

	m_inputMailbox = mailbox;
	m_encoder = encoder;

	if (!Start())
	{
		m_inputMailbox = nullptr;
		m_encoder = nullptr;
		return false;
	}

	return true;
}

void EncodeThread::Shutdown()
{
	// 입력 메일박스부터 닫아 대기 중인 리더를 깨운다
	if (m_inputMailbox)
	{
		m_inputMailbox->Shutdown();
	}

	// 스레드 종료
	Stop();

	m_inputMailbox = nullptr;
	m_encoder = nullptr;
}

void EncodeThread::Run()
{
    while (!IsStopRequested())
    {
        // 슬롯이 없는 동안 입력은 메일박스에 남겨 최신 프레임으로 교체되게 한다.
        if (!m_encoder->WaitForInputSlot())
        {
            break;
        }

        const EncodeFrameMailbox::InputFrame* frame = m_inputMailbox->AcquireReadFrame();

        if (!frame)
        {
            if (m_inputMailbox->IsRunning())
            {
                // 단일 소비자가 이전 held 프레임을 반납하지 않은 경우다.
                m_encoder->EnterFaultedState(
                    NvEncErrorCode::EncoderFaulted);
            }

            break;
        }

        const std::uint64_t frameId = frame->frameId;
        const std::uint32_t sourceSlot = static_cast<std::uint32_t>(frame->sourceSlotId);

        const std::uint32_t encodeSlot = m_encoder->GetInputSlotIndex();
        const HRESULT prepareResult = m_encoder->StageFrameFromSharedSlot(sourceSlot, encodeSlot);

        // 성공·건너뛰기·실패 모두 획득한 입력을 이 지점에서 반납한다.
        m_inputMailbox->ReleaseReadFrame();

        if (FAILED(prepareResult))
        {
            m_encoder->HandleSharedInputFailure(prepareResult);
            break;
        }

        if (prepareResult == S_FALSE)
        {
            continue;
        }

        if (!m_encoder->SubmitFrame(encodeSlot, frameId))
        {
            if (m_encoder->IsFaulted())
            {
                break;
            }

            continue;
        }
    }
}
