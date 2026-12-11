#include "pch.h"
#include "DecodePacketQueue.h"

#include <algorithm> // for std::max
#include <cstddef>   // for std::size_t
#include <cstdint>   // for std::uint8_t, std::uint32_t
#include <cstring>   // for std::memcpy
#include <limits>    // for std::numeric_limits
#include <memory>    // for std::make_unique
#include <mutex>     // for std::lock_guard, std::unique_lock, std::mutex
#include <new>       // for std::bad_alloc
#include <stdexcept> // for std::length_error
#include <utility>   // for std::move
#include <vector>    // for std::vector

DecodePacketQueue::~DecodePacketQueue()
{
    // 소멸 전에 사용 스레드의 합류가 완료되어 있어야 한다.
    Shutdown();
}

bool DecodePacketQueue::Initialize(std::size_t packetCount, std::size_t initialPacketCapacity, std::size_t maxPacketSize)
{
    // 항목 배열과 초기 버퍼를 만들고 큐를 실행 상태로 전환
    // 크기 검사 후 임시 자원을 만들고, 모두 성공하면 소유권을 넘긴다.
    if (packetCount == 0 || initialPacketCapacity == 0 || initialPacketCapacity > maxPacketSize)
    {
        return false;
    }

    if (maxPacketSize > (std::numeric_limits<std::uint32_t>::max)())
    {
        return false;
    }

    if (packetCount > (std::numeric_limits<std::size_t>::max)() / maxPacketSize)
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
        auto items = std::make_unique<DecodePacketItem[]>(packetCount);

        for (std::size_t index = 0; index < packetCount; ++index)
        {
            items[index].data.resize(initialPacketCapacity);
        }

        m_items = std::move(items);
    }
    catch (const std::bad_alloc&)
    {
        return false;
    }
    catch (const std::length_error&)
    {
        return false;
    }

    m_packetCount = packetCount;
    m_maxPacketSize = maxPacketSize;
    m_writePos = 0;
    m_readPos = 0;
    m_queuedCount = 0;
    m_hasHeldPacket = false;
    m_running = true;

    return true;
}

bool DecodePacketQueue::EnqueuePacket(const InputPacket& packet)
{
    // 빈 항목에 입력 데이터를 복사하고 소비자를 깨움
    if (!packet.data || packet.size == 0)
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (!m_running || packet.size > m_maxPacketSize)
        {
            return false;
        }

        const std::size_t occupiedCount = m_queuedCount + (m_hasHeldPacket ? 1U : 0U);

        if (occupiedCount >= m_packetCount)
        {
            return false;
        }

        DecodePacketItem& item = m_items[m_writePos];

        // 소비자가 보유한 항목에는 접근하지 않는다. 확장 실패 시 큐 순서도 유지한다.
        if (packet.size > item.data.size())
        {
            // 저장 공간이 부족한 경우 기존 크기의 2배의 공간을 확보한다.
            const std::size_t currentSize = item.data.size();
            const std::size_t doubledSize = currentSize > m_maxPacketSize / 2 ? m_maxPacketSize : currentSize * 2;
            const std::size_t newSize = (std::max)(packet.size, doubledSize);

            try
            {
                // 이전 패킷을 복사하지 않고 새 저장 공간으로 교체한다.
                std::vector<std::uint8_t> buffer(newSize);
                item.data.swap(buffer);
            }
            catch (const std::bad_alloc&)
            {
                return false;
            }
            catch (const std::length_error&)
            {
                return false;
            }
        }

        // 비트스트림 데이터를 복사하고 큐 상태를 업데이트 한다.
        std::memcpy(item.data.data(), packet.data, packet.size);
        item.size = packet.size;
        item.timestamp = packet.timestamp;

        ++m_queuedCount;
        ++m_writePos;

        if (m_writePos == m_packetCount)
        {
            m_writePos = 0;
        }
    }

    // 소비자 스레드에 작업이 있음을 알림.
    m_packetReady.notify_one();

    return true;
}

DecodePacketQueue::DecodePacketItem* DecodePacketQueue::AcquireReadPacket()
{
    // 다음 입력을 기다렸다가 소비자에게 전달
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
    // 처리한 항목을 반납해 생산자가 다시 쓰도록 허용
    std::lock_guard<std::mutex> lock(m_mutex);

    if (!m_hasHeldPacket)
    {
        return;
    }

    DecodePacketItem& item = m_items[m_readPos];

    // vector를 축소하지 않아 같은 크기의 후속 패킷은 재할당 없이 받는다.
    // 유효 데이터 길이만 0 으로 초기화한다.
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
    // 새로운 입력·획득을 중단하고 대기 중인 소비자를 깨움
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_running = false;
    }

    m_packetReady.notify_all();
}

bool DecodePacketQueue::IsRunning() const
{
    // 잠금으로 보호된 실행 상태 확인
    std::lock_guard<std::mutex> lock(m_mutex);

    return m_running;
}