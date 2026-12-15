#include "pch.h"
#include "DecodeThread.h"

#include "D3D11NvDecoder_Impl.h"
#include "DecodePacketQueue.h"

#include <cstdint>    // for std::uint32_t
#include <mutex>      // for std::lock_guard, std::mutex, std::unique_lock
#include <stop_token> // for std::stop_token

DecodeThread::DecodeThread(D3D11NvDecoder_Impl& decoder)
    : m_decoder(decoder)
    , m_thread([this](std::stop_token token) { Run(token); })
{
}

DecodeThread::~DecodeThread()
{
    // 큐 대기를 먼저 해제한다. 이후 jthread 소멸자가 중지 요청과 합류를 수행한다.
    StopSession();
}

bool DecodeThread::StartSession(DecodePacketQueue& queue)
{
    // 시작과 중지 호출은 호스트가 직렬화한다.
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (m_inputQueue != nullptr)
        {
            return false;
        }

        m_inputQueue = &queue;
    }

    m_sessionChanged.notify_all();

    return true;
}

void DecodeThread::StopSession()
{
    // 큐가 닫혀도 현재 패킷과 사용자 콜백은 끝까지 처리한다.
    std::unique_lock<std::mutex> lock(m_mutex);

    if (!m_inputQueue)
    {
        return;
    }

    m_inputQueue->Shutdown();

    m_sessionChanged.wait(lock, [this]
        {
            return m_inputQueue == nullptr;
        });
}

void DecodeThread::Run(std::stop_token stopToken)
{
    // 같은 OS 스레드에서 여러 연결의 디코딩 작업을 순서대로 실행한다.
    std::unique_lock<std::mutex> lock(m_mutex);

    while (m_sessionChanged.wait(
        lock,
        stopToken,
        [this]
        {
            return m_inputQueue != nullptr;
        }))
    {
        auto& queue = *m_inputQueue;

        // 디코딩 작업 중에도 제어 스레드가 StopSession 을 호출할 수 있도록
        // 락을 잠시 풀었다가 디코딩 및 디코딩 결과 패킷 처리 후 락을 다시 건다.
        lock.unlock();

        DecodeFrames(queue);

        // 작업이 끝나고 inputQueue 를 변경하기 위해 lock 다시 획득
        lock.lock();

        m_inputQueue = nullptr;
        m_sessionChanged.notify_all();
    }
}

void DecodeThread::DecodeFrames(DecodePacketQueue& queue)
{
    // 세션 잠금 없이 입력을 읽고 한 패킷에서 나온 모든 프레임을 전달한다.
    while (!m_decoder.IsFaulted())
    {
        const auto* packet = queue.AcquireReadPacket();

        if (!packet)
        {
            if (queue.IsRunning())
            {
                m_decoder.EnterFaultedState(
                    NvDecErrorCode::DecoderFaulted,
                    E_UNEXPECTED,
                    "DecodeThread: held packet");

                m_decoder.DispatchPendingErrorNotifications();
            }

            break;
        }

        // 디코딩 요청
        const bool parsed = m_decoder.Parse(
            packet->data.data(),
            static_cast<std::uint32_t>(packet->size),
            packet->timestamp,
            true,
            false,
            false);

        if (parsed)
        {
            // 디코딩 결과를 획득하여 완료 콜백을 호출한다.
            while (auto* frame = m_decoder.AcquireFrame())
            {
                // 가지고 있던 콜백을 호출하여 디코딩 완료 프레임을 전달한다.
                m_decoder.InvokeFrameCallback(*frame);

                // 콜백이 종료되면 프레임을 다시 반납한다.
                m_decoder.ReleaseFrame(frame);
            }
        }

        queue.ReleaseReadPacket();

        if (!parsed)
        {
            break;
        }
    }
}