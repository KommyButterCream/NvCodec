#pragma once

#include <condition_variable> // for std::condition_variable
#include <cstddef>            // for std::size_t
#include <cstdint>            // for std::uint8_t, std::uint64_t
#include <memory>             // for std::unique_ptr
#include <mutex>              // for std::mutex

#include "NvDecConfig.h"

#ifndef D3D11_NVIDIA_DECODER_API
#ifdef BUILD_D3D11_NVIDIA_CODEC_DLL
#define D3D11_NVIDIA_DECODER_API __declspec(dllexport)
#else
#define D3D11_NVIDIA_DECODER_API __declspec(dllimport)
#endif
#endif

// 패킷을 복사해서 보관하는 고정 용량 FIFO다.
// 생산자는 여러 개일 수 있지만 소비자는 하나만 사용한다.
class DecodePacketQueue
{
public:
	using InputPacket = NvDecPacket;

	struct DecodePacketItem
	{
		std::uint8_t* data = nullptr;
		std::size_t size = 0;
		std::uint64_t timestamp = 0;
	};

public:
	DecodePacketQueue() = default;
	D3D11_NVIDIA_DECODER_API ~DecodePacketQueue();

	DecodePacketQueue(const DecodePacketQueue&) = delete;
	DecodePacketQueue& operator=(const DecodePacketQueue&) = delete;
	DecodePacketQueue(DecodePacketQueue&&) = delete;
	DecodePacketQueue& operator=(DecodePacketQueue&&) = delete;

public:
	// 초기화·재초기화·소멸은 큐에 접근하는 모든 스레드가 멈춘 상태에서 수행한다.
	// 재초기화 전에는 Shutdown과 획득한 패킷의 반납을 완료해야 한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool Initialize(std::size_t packetCount, std::size_t bufferSize);

	// 성공하면 원본 데이터는 즉시 재사용할 수 있다.
	// 포화·종료·잘못된 입력이면 기존 데이터를 변경하지 않고 false를 반환한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool EnqueuePacket(const InputPacket& packet);

	// 패킷이 들어오거나 큐가 닫힐 때까지 기다린다.
	// 반환 포인터는 ReleaseReadPacket 전까지만 유효하다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API DecodePacketItem* AcquireReadPacket();

	// 현재 소비자가 처리 중인 패킷을 반납한다.
	D3D11_NVIDIA_DECODER_API void ReleaseReadPacket();

	// 새로운 입력·획득을 중단하고 대기 중인 소비자를 깨운다.
	// 이미 획득한 패킷의 메모리는 반납 전까지 유지한다.
	D3D11_NVIDIA_DECODER_API void Shutdown();

	// nullptr 획득이 종료 때문인지 잘못된 중복 획득 때문인지 구분한다.
	[[nodiscard]] D3D11_NVIDIA_DECODER_API bool IsRunning() const;

private:
	std::size_t m_packetCount = 0;
	std::size_t m_bufferSize = 0;

	// 각 항목의 data는 이 연속 버퍼의 서로 다른 구간을 가리킨다.
	std::unique_ptr<std::uint8_t[]> m_buffers;
	std::unique_ptr<DecodePacketItem[]> m_items;

	std::size_t m_writePos = 0;
	std::size_t m_readPos = 0;

	// 아직 획득하지 않은 패킷만 센다.
	std::size_t m_queuedCount = 0;

	// true이면 m_readPos의 패킷을 소비자가 사용 중이다.
	bool m_hasHeldPacket = false;
	bool m_running = false;

	mutable std::mutex m_mutex;
	std::condition_variable m_packetReady;
};
