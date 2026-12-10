#include "pch.h"
#include "DecodePacketQueue.h"

#include <cstddef> // for std::size_t
#include <cstdint> // for std::uint8_t, std::uint32_t
#include <cstring> // for std::memcpy
#include <limits>  // for std::numeric_limits
#include <memory>  // for std::make_unique
#include <mutex>   // for std::lock_guard, std::unique_lock, std::mutex
#include <new>     // for std::bad_alloc
#include <utility> // for std::move

DecodePacketQueue::~DecodePacketQueue()
{
    // 소멸 전에 사용 스레드의 합류가 완료되어 있어야 한다.
    Shutdown();
}

bool DecodePacketQueue::Initialize(std::size_t packetCount, std::size_t bufferSize)
{
    // 크기 검사 후 임시 자원을 만들고, 모두 성공하면 소유권을 넘긴다.
    if (packetCount == 0 || bufferSize == 0)
    {
        return false;
    }

    // 디코더 Parse의 크기 인자로 안전하게 전달할 수 있어야 한다.
    if (bufferSize > (std::numeric_limits<std::uint32_t>::max)())
    {
        return false;
    }

    if (packetCount > (std::numeric_limits<std::size_t>::max)() / bufferSize)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_running || m_hasHeldPacket)
    {
        return false;
    }

    try
    {
        const std::size_t totalSize = packetCount * bufferSize;

        auto buffers = std::make_unique<std::uint8_t[]>(totalSize);
        auto items = std::make_unique<DecodePacketItem[]>(packetCount);

        for (std::size_t index = 0; index < packetCount; ++index)
        {
            items[index].data = buffers.get() + index * bufferSize;
        }

        m_buffers = std::move(buffers);
        m_items = std::move(items);
    }
    catch (const std::bad_alloc&)
    {
        return false;
    }

    m_packetCount = packetCount;
    m_bufferSize = bufferSize;
    m_writePos = 0;
    m_readPos = 0;
    m_queuedCount = 0;
    m_hasHeldPacket = false;
    m_running = true;

    return true;
}

bool DecodePacketQueue::EnqueuePacket(const InputPacket& packet)
{
    // 압축 패킷은 중간 데이터를 버리지 않고 순서대로 보존한다.
    if (!packet.data || packet.size == 0)
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (!m_running || packet.size > m_bufferSize)
        {
            return false;
        }

        const std::size_t occupiedCount = m_queuedCount + (m_hasHeldPacket ? 1U : 0U);

        if (occupiedCount >= m_packetCount)
        {
            return false;
        }

        DecodePacketItem& item = m_items[m_writePos];

        std::memcpy(item.data, packet.data, packet.size);
        item.size = packet.size;
        item.timestamp = packet.timestamp;

        ++m_queuedCount;

        ++m_writePos;

        if (m_writePos == m_packetCount)
        {
            m_writePos = 0;
        }
    }

    m_packetReady.notify_one();

    return true;
}

DecodePacketQueue::DecodePacketItem* DecodePacketQueue::AcquireReadPacket()
{
    // 한 소비자는 이전 패킷을 반납한 뒤 다음 패킷을 획득한다.
    std::unique_lock<std::mutex> lock(m_mutex);

    if (m_hasHeldPacket)
    {
        return nullptr;
    }

    m_packetReady.wait(lock, [this]
        {
            return !m_running || m_queuedCount > 0;
        });

    if (!m_running)
    {
        return nullptr;
    }

    --m_queuedCount;
    m_hasHeldPacket = true;

    // 처리 중인 위치는 반납할 때 이동한다.
    return &m_items[m_readPos];
}

void DecodePacketQueue::ReleaseReadPacket()
{
    // 반납이 끝난 위치부터 생산자가 다시 사용할 수 있다.
    std::lock_guard<std::mutex> lock(m_mutex);

    if (!m_hasHeldPacket)
    {
        return;
    }

    DecodePacketItem& item = m_items[m_readPos];
    item.size = 0;
    item.timestamp = 0;

    m_hasHeldPacket = false;

    ++m_readPos;

    if (m_readPos == m_packetCount)
    {
        m_readPos = 0;
    }
}

void DecodePacketQueue::Shutdown()
{
    // 대기 패킷은 더 이상 전달하지 않고 이미 획득한 패킷만 반납받는다.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_running = false;
    }

    m_packetReady.notify_all();
}

bool DecodePacketQueue::IsRunning() const
{
    // 실행 상태도 큐 인덱스와 같은 mutex로 보호한다.
    std::lock_guard<std::mutex> lock(m_mutex);

    return m_running;
}