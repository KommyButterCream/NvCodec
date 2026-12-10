#pragma once

#include <mutex> // for std::mutex
#include <condition_variable> // for std::condition_variable

#include "NvEncPacket.h"

// 초기화·소멸은 생산자와 워커가 모두 멈춘 상태에서 호출한다.
class EncodeFrameQueue
{
public:
    using InputFrame = NvEncInputFrame;
    using ReleaseFrameCallback = NvEncFrameReleaseCallback;

    EncodeFrameQueue() = default;
    ~EncodeFrameQueue();

    EncodeFrameQueue(const EncodeFrameQueue&) = delete;
    EncodeFrameQueue& operator=(const EncodeFrameQueue&) = delete;
    EncodeFrameQueue(EncodeFrameQueue&&) = delete;
    EncodeFrameQueue& operator=(EncodeFrameQueue&&) = delete;

    bool Initialize(ReleaseFrameCallback callback, void* userData);
    void Shutdown();

    bool EnqueueFrame(const InputFrame& frame);

    // 단일 소비자 전용. 반환 포인터는 ReleaseReadFrame까지 유효하다.
    InputFrame* AcquireReadFrame();
    void ReleaseReadFrame();

    bool IsRunning() const;

private:
    void ReleaseInputFrame(const InputFrame& frame);

    InputFrame m_pendingFrame = {};
    InputFrame m_heldFrame = {};

    bool m_hasPendingFrame = false;
    bool m_hasHeldFrame = false;
    bool m_running = false;

    ReleaseFrameCallback m_releaseCallback = nullptr;
    void* m_releaseCallbackUserData = nullptr;

    mutable std::mutex m_mutex;
    std::condition_variable m_queueCondition;
};