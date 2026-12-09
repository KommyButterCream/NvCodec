#include "pch.h"

#include <cstdint> // for std::uint32_t, std::uint64_t
#include "EncodeThread.h"

#include "D3D11NvEncoder_Impl.h"
#include "EncodeFrameQueue.h"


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
	{
		return false;
	}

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

	m_inputQueue = nullptr;
	m_encoder = nullptr;
}

void EncodeThread::Run()
{
    while (!IsStopRequested())
    {
        // 슬롯이 없는 동안 입력은 큐에 남겨 최신 프레임으로 교체되게 한다.
        if (!m_encoder->WaitForInputSlot())
        {
            break;
        }

        const EncodeFrameQueue::InputFrame* frame = m_inputQueue->AcquireReadFrame();

        if (!frame)
        {
            if (m_inputQueue->IsRunning())
            {
                // 단일 소비자가 이전 held 프레임을 반납하지 않은 경우다.
                m_encoder->EnterFaultedState(
                    NvEncErrorCode::EncoderFaulted);
            }

            break;
        }

        // 반납 이후에는 frame이 가리키는 내용을 사용하지 않는다.
        const std::uint64_t frameId = frame->frameId;
        const std::uint32_t sourceSlot = static_cast<std::uint32_t>(frame->sourceSlotId);

        const std::uint32_t encodeSlot = m_encoder->GetInputSlotIndex();
        const HRESULT prepareResult = m_encoder->StageFrameFromSharedSlot(sourceSlot, encodeSlot);

        // 성공·건너뛰기·실패 모두 획득한 입력을 이 지점에서 반납한다.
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
