#include "pch.h"
#include "EncodeFrameQueue.h"

EncodeFrameQueue::~EncodeFrameQueue()
{
    Shutdown();
    // 소유자는 워커 종료 후에만 큐를 파괴한다.
    ReleaseReadFrame();
}

bool EncodeFrameQueue::Initialize(ReleaseFrameCallback callback, void* userData)
{
    if (!callback)
        return false;

    Shutdown();
    ReleaseReadFrame();
    ::AcquireSRWLockExclusive(&m_lock);
    m_releaseCallback = callback;
    m_releaseCallbackUserData = userData;
    m_running = true;
    ::ReleaseSRWLockExclusive(&m_lock);

    return true;
}

void EncodeFrameQueue::Shutdown()
{
    InputFrame released = {};
    ::AcquireSRWLockExclusive(&m_lock);
    m_running = false;

    if (m_hasPendingFrame)
    {
        released = m_pendingItem.inputFrame;
        m_pendingItem = {};
        m_hasPendingFrame = false;
    }

    // 처리 중인 항목은 워커가 반납한다.
    ::WakeAllConditionVariable(&m_cv);
    ::ReleaseSRWLockExclusive(&m_lock);
    ReleaseInputFrame(released);
}

bool EncodeFrameQueue::EnqueueFrame(const InputFrame& frame)
{
    if (frame.sourceSlotId < 0 || frame.inputToken == 0)
        return false;

    InputFrame released = {};
    ::AcquireSRWLockExclusive(&m_lock);
    if (!m_running)
    {
        ::ReleaseSRWLockExclusive(&m_lock);
        return false;
    }

    if (m_hasPendingFrame)
        released = m_pendingItem.inputFrame;

    m_pendingItem.inputFrame = frame;
    m_hasPendingFrame = true;
    ::WakeConditionVariable(&m_cv);
    ::ReleaseSRWLockExclusive(&m_lock);
    // 콜백은 락 밖에서 실행하며, 새 입력과 별개로 이전 입력만 반환한다.
    ReleaseInputFrame(released);

    return true;
}

EncodeFrameQueue::EncodeFrameItem* EncodeFrameQueue::AcquireReadFrame()
{
    ::AcquireSRWLockExclusive(&m_lock);
    if (m_hasHeldFrame)
    {
        ::ReleaseSRWLockExclusive(&m_lock);
        return nullptr;
    }

    while (m_running && !m_hasPendingFrame)
    {
        if (!::SleepConditionVariableSRW(&m_cv, &m_lock, INFINITE, 0))
        {
            ::ReleaseSRWLockExclusive(&m_lock);
            return nullptr;
        }
    }

    if (!m_running)
    {
        ::ReleaseSRWLockExclusive(&m_lock);
        return nullptr;
    }

    m_heldItem = m_pendingItem;
    m_pendingItem = {};
    m_hasPendingFrame = false;
    m_hasHeldFrame = true;
    ::ReleaseSRWLockExclusive(&m_lock);

    return &m_heldItem;
}

void EncodeFrameQueue::ReleaseReadFrame()
{
    InputFrame released = {};
    ::AcquireSRWLockExclusive(&m_lock);

    if (m_hasHeldFrame)
    {
        released = m_heldItem.inputFrame;
        m_heldItem = {};
        m_hasHeldFrame = false;
    }

    ::ReleaseSRWLockExclusive(&m_lock);
    ReleaseInputFrame(released);
}

bool EncodeFrameQueue::IsRunning() const
{
    ::AcquireSRWLockShared(&m_lock);
    const bool running = m_running;
    ::ReleaseSRWLockShared(&m_lock);

    return running;
}

void EncodeFrameQueue::ReleaseInputFrame(const InputFrame& frame)
{
    // 등록과 큐 수명 변경은 모든 호출이 끝난 뒤에만 허용한다.
    if (frame.inputToken != 0 && m_releaseCallback)
    {
        m_releaseCallback(frame, m_releaseCallbackUserData);
    }
}
