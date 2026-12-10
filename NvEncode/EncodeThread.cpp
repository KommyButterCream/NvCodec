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

        // Shared Pool 에서 Latest Input Frame 을 가져온다.
        // pending -> held 처리 된 프레임을 반환한다.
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

        // 생산자 쪽에서 설정된 framdid 를 읽어온다.
        const std::uint64_t frameId = frame->frameId;

        // Shared Pool 에 접근할 SlotID
        const std::uint32_t sourceSlot = static_cast<std::uint32_t>(frame->sourceSlotId);

        // Shared Pool 의 Texture 를 Encoder Pool 로 복사할 SlotID
        const std::uint32_t encodeSlot = m_encoder->GetInputSlotIndex();

        // Shared Pool -> Encoder Pool Texture 복사
        const HRESULT prepareResult = m_encoder->StageFrameFromSharedSlot(sourceSlot, encodeSlot);

        // 복사 작업이 완료되었으므로 Shared Pool 의 held frame 초기화한다.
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

        // 복사가 완료되었으므로 Encoder Pool 의 encodeSlot 에 인코딩 요청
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
