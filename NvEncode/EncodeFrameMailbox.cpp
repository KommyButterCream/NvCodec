#include "pch.h"

#include "EncodeFrameMailbox.h"

#include <mutex> // for std::lock_guard, std::unique_lock, std::mutex

EncodeFrameMailbox::~EncodeFrameMailbox()
{
    // 입력 접수를 종료하고 남은 대기 입력과 획득된 입력을 반납한다.
    Shutdown();

    ReleaseReadFrame();
}

bool EncodeFrameMailbox::Initialize(ReleaseFrameCallback callback, void* userData)
{
    // 이전 입력을 정리하고 반납 콜백을 등록한 뒤 입력 접수를 시작한다.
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

void EncodeFrameMailbox::Shutdown()
{
    // 입력 접수를 중단하고 대기 입력을 반납한 뒤 대기 중인 워커를 깨운다.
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

    m_inputCondition.notify_all();

    ReleaseInputFrame(released);
}

bool EncodeFrameMailbox::PostFrame(const InputFrame& frame)
{
    // 최신 입력을 대기 항목으로 접수하고 교체된 이전 입력을 반납한다.
    if (frame.sourceSlotId < 0 || frame.inputToken == 0)
    {
        // 토큰 == 0 은 초기화 되지 않은 값으로 사용하므로
        // 0이 들어온 경우 잘못된 값으로 처리한다.
        return false;
    }

    InputFrame released = {};

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (!m_running)
        {
            return false;
        }

        // 이미 pending 을 보유 중인 경우
        // 기존 pending 은 Release 를 위해 released 에 보관하고
        // 신규 frame 을 pending 으로 가지고 있도록 처리한다.
        // 더블 버퍼링을 하는 것 처럼 처리한다고 생각하면 된다.
        if (m_hasPendingFrame)
        {
            released = m_pendingFrame;
        }
       
        // pending 을 최신 프레임으로 업데이트
        m_pendingFrame = frame;
        m_hasPendingFrame = true;
    }

    // 대기중인 스레드에게 처리할 항목이 하나 발생됨을 알림.
    m_inputCondition.notify_one();

    // Old Pending Frame 은 여기서 반환.
    ReleaseInputFrame(released);

    // 입력 접수 성공 여부 반환
    return true;
}

EncodeFrameMailbox::InputFrame* EncodeFrameMailbox::AcquireReadFrame()
{
    // 입력을 기다려 대기 항목을 처리 중 상태로 옮기고 그 주소를 반환한다.
    std::unique_lock<std::mutex> lock(m_mutex);

    if (m_hasHeldFrame)
    {
        return nullptr;
    }

    // 처리할 항목이 발생될 때 까지 대기한다.
    m_inputCondition.wait(lock, [this] 
        {
            return !m_running || m_hasPendingFrame; 
        });

    if (!m_running)
    {
        return nullptr;
    }

    // PostFrame 에서 업데이트된 pending 항목을 held 로 옮기고
    // 기존 pending 을 비운다.
    m_heldFrame = m_pendingFrame;
    m_pendingFrame = {};

    // pending 항목이 없고 held 가 하나 있음을 알리는 플래그 설정
    m_hasPendingFrame = false;
    m_hasHeldFrame = true;

    // pending -> held 로 넘겨받은 경우 해당 held 주소를 넘긴다.
    return &m_heldFrame;
}

void EncodeFrameMailbox::ReleaseReadFrame()
{
    // 워커가 획득한 입력의 사용을 끝내고 반납 콜백을 호출한다.
    InputFrame released = {};

    // held를 비우고 반납 콜백 호출
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (m_hasHeldFrame)
        {
            released = m_heldFrame;
            m_heldFrame = {};
            m_hasHeldFrame = false;
        }
    }

    // held Frame 은 여기서 반환.
    ReleaseInputFrame(released);
}

bool EncodeFrameMailbox::IsRunning() const
{
    // 메일박스가 입력을 접수하는 상태인지 잠금으로 보호하여 조회한다.
    std::lock_guard<std::mutex> lock(m_mutex);

    return m_running;
}

void EncodeFrameMailbox::ReleaseInputFrame(const InputFrame& frame)
{
    // 유효한 입력 토큰을 반납 콜백에 전달하여 호스트에 사용 완료를 알린다.
    // 콜백은 세션 동안 고정되며 모든 호출은 메일박스 잠금 밖에서 수행한다.
    // 등록된 콜백을 호출하면서 token 반납 및 외부 Shared Texture 반납 처리 수행.
    if (frame.inputToken != 0 && m_releaseCallback)
    {
        m_releaseCallback(frame, m_releaseCallbackUserData);
    }
}
