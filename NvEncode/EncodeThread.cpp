#include "EncodeThread.h"

#include "D3D11NvEncoder_Impl.h"
#include "EncodeFrameMailbox.h"

#include <cstdint> // for std::uint32_t, std::uint64_t
#include <stop_token> // for std::stop_token

EncodeThread::EncodeThread(EncodeFrameMailbox& mailbox, D3D11NvEncoder_Impl& encoder)
    : m_thread(
          [&mailbox, &encoder](std::stop_token stopToken)
          {
	          Run(stopToken, mailbox, encoder);
          })
{
}

void EncodeThread::Run(std::stop_token stopToken, EncodeFrameMailbox& mailbox, D3D11NvEncoder_Impl& encoder)
{
	while (!stopToken.stop_requested())
	{
		// 슬롯이 없는 동안 입력은 메일박스에 남겨 최신 프레임으로 교체되게 한다.
		if (!encoder.WaitForInputSlot())
		{
			break;
		}

		const EncodeFrameMailbox::InputFrame* frame = mailbox.AcquireReadFrame();

		if (!frame)
		{
			if (mailbox.IsRunning())
			{
				// 단일 소비자가 이전 held 프레임을 반납하지 않은 경우다.
				encoder.EnterFaultedState(NvEncErrorCode::EncoderFaulted);
			}

			break;
		}

		// 반납 이후에는 메일박스의 프레임 정보를 참조할 수 없다.
		const std::uint64_t frameId = frame->frameId;
		const auto sourceSlot = static_cast<std::uint32_t>(frame->sourceSlotId);
		const std::uint32_t encodeSlot = encoder.GetInputSlotIndex();
		const HRESULT prepareResult = encoder.StageFrameFromSharedSlot(sourceSlot, encodeSlot);
		mailbox.ReleaseReadFrame();

		if (FAILED(prepareResult))
		{
			encoder.HandleSharedInputFailure(prepareResult);
			break;
		}

		if (prepareResult == S_FALSE)
		{
			continue;
		}

		if (!encoder.SubmitFrame(encodeSlot, frameId) && encoder.IsFaulted())
		{
			break;
		}
	}
}
