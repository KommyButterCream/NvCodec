#include "pch.h"
#include "EncodeFrameQueue.h"
#include <mutex> // for std::lock_guard, std::unique_lock, std::mutex

EncodeFrameQueue::~EncodeFrameQueue()
{
    Shutdown();

    ReleaseReadFrame();
}

bool EncodeFrameQueue::Initialize(ReleaseFrameCallback callback, void* userData)
{
    if (!callback)
    {
        return false;
    }

    // 초기화·소멸 시에는 생산자와 워커가 이미 정지해야 한다.
    Shutdown();
    ReleaseReadFrame();

    std::lock_guard<std::mutex> lock(m_mutex);

    m_releaseCallback = callback;
    m_releaseCallbackUserData = userData;
    m_running = true;

    return true;
}

void EncodeFrameQueue::Shutdown()
{
    InputFrame released = {};

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        m_running = false;

        if (m_hasPendingFrame)
        {
            released = m_pendingFrame;
            m_pendingFrame = {};
            m_hasPendingFrame = false;
        }

        // 처리 중인 held 프레임은 제출 워커가 사용을 끝낸 뒤 반납한다.
    }

    m_queueCondition.notify_all();

    ReleaseInputFrame(released);
}

bool EncodeFrameQueue::EnqueueFrame(const InputFrame& frame)
{
    if (frame.sourceSlotId < 0 || frame.inputToken == 0)
    {
        return false;
    }

    InputFrame released = {};
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (!m_running)
        {
            return false;
        }

        if (m_hasPendingFrame)
        {
            released = m_pendingFrame;
        }

        m_pendingFrame = frame;
        m_hasPendingFrame = true;
    }

    m_queueCondition.notify_one();

    ReleaseInputFrame(released);

    return true;
}

EncodeFrameQueue::InputFrame* EncodeFrameQueue::AcquireReadFrame()
{
    std::unique_lock<std::mutex> lock(m_mutex);

    if (m_hasHeldFrame)
    {
        return nullptr;
    }

    m_queueCondition.wait(lock, [this] 
        {
            return !m_running || m_hasPendingFrame; 
        });

    if (!m_running)
    {
        return nullptr;
    }

    m_heldFrame = m_pendingFrame;
    m_pendingFrame = {};

    m_hasPendingFrame = false;
    m_hasHeldFrame = true;

    return &m_heldFrame;
}

void EncodeFrameQueue::ReleaseReadFrame()
{
    InputFrame released = {};

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (m_hasHeldFrame)
        {
            released = m_heldFrame;
            m_heldFrame = {};
            m_hasHeldFrame = false;
        }
    }

    ReleaseInputFrame(released);
}

bool EncodeFrameQueue::IsRunning() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_running;
}

void EncodeFrameQueue::ReleaseInputFrame(const InputFrame& frame)
{
    // 콜백은 세션 동안 고정되며 모든 호출은 큐 락 밖에서 수행한다.
    if (frame.inputToken != 0 && m_releaseCallback)
    {
        m_releaseCallback(frame, m_releaseCallbackUserData);
    }
}
