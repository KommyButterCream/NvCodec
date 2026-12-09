#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include "NvEncPacket.h"

// 초기화·소멸은 생산자와 워커가 모두 멈춘 상태에서 호출한다.
class EncodeFrameQueue
{
public:
    using InputFrame = NvEncInputFrame;
    using ReleaseFrameCallback = NvEncFrameReleaseCallback;
    struct EncodeFrameItem { InputFrame inputFrame = {}; };

    EncodeFrameQueue() = default;
    ~EncodeFrameQueue();
    EncodeFrameQueue(const EncodeFrameQueue&) = delete;
    EncodeFrameQueue& operator=(const EncodeFrameQueue&) = delete;
    EncodeFrameQueue(EncodeFrameQueue&&) = delete;
    EncodeFrameQueue& operator=(EncodeFrameQueue&&) = delete;

    bool Initialize(ReleaseFrameCallback callback, void* userData);
    void Shutdown();
    bool EnqueueFrame(const InputFrame& frame);
    // 단일 워커 전용. 반환 포인터는 ReleaseReadFrame까지 유효하다.
    EncodeFrameItem* AcquireReadFrame();
    void ReleaseReadFrame();
    bool IsRunning() const;

private:
    void ReleaseInputFrame(const InputFrame& frame);
    EncodeFrameItem m_pendingItem = {};
    EncodeFrameItem m_heldItem = {};
    bool m_hasPendingFrame = false;
    bool m_hasHeldFrame = false;
    bool m_running = false;
    ReleaseFrameCallback m_releaseCallback = nullptr;
    void* m_releaseCallbackUserData = nullptr;
    mutable SRWLOCK m_lock = SRWLOCK_INIT;
    CONDITION_VARIABLE m_cv = CONDITION_VARIABLE_INIT;
};
