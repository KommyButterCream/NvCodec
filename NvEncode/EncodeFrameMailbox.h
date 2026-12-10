#pragma once

#include <mutex> // for std::mutex
#include <condition_variable> // for std::condition_variable

#include "NvEncTypes.h"

// Shared Pool 에서 최신 대기 입력 하나를 유지하고, 처리 중인 입력과 반납을 관리한다.
// 공유 입력 풀을 처리한다. 인코더 풀이 아니다.
class EncodeFrameMailbox
{
public:
    using InputFrame = NvEncInputFrame;
    using ReleaseFrameCallback = NvEncFrameReleaseCallback;

    EncodeFrameMailbox() = default;
    ~EncodeFrameMailbox();

    EncodeFrameMailbox(const EncodeFrameMailbox&) = delete;
    EncodeFrameMailbox& operator=(const EncodeFrameMailbox&) = delete;
    EncodeFrameMailbox(EncodeFrameMailbox&&) = delete;
    EncodeFrameMailbox& operator=(EncodeFrameMailbox&&) = delete;

public:
    bool Initialize(ReleaseFrameCallback callback, void* userData);
    void Shutdown();
    
    // 기존 pending이 있으면 교체하고 기존 입력 반납
    // 실제 버퍼 슬롯은 별도로 관리되고 여기서는 얇은 인덱스 형태만 관리
    bool PostFrame(const InputFrame& frame);

    // 입력이 올 때까지 기다린 뒤 pending을 held로 전환
    InputFrame* AcquireReadFrame();
    
    // held 사용 완료 처리 및 반납 콜백 호출
    void ReleaseReadFrame();

    bool IsRunning() const;

private:
    // 유효한 입력에 대해 등록된 반납 콜백 호출
    void ReleaseInputFrame(const InputFrame& frame);

    InputFrame m_pendingFrame = {};
    InputFrame m_heldFrame = {};

    bool m_hasPendingFrame = false;
    bool m_hasHeldFrame = false;
    bool m_running = false;

    ReleaseFrameCallback m_releaseCallback = nullptr;
    void* m_releaseCallbackUserData = nullptr;

    mutable std::mutex m_mutex;
    std::condition_variable m_inputCondition;
};