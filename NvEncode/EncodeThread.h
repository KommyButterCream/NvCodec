#pragma once

#include <stop_token> // for std::stop_token
#include <thread> // for std::jthread

class EncodeFrameMailbox;
class D3D11NvEncoder_Impl;

// 최신 공유 프레임을 가져와 NVENC에 제출한다. 소멸 전에 입력 대기를 해제해야 한다.
class EncodeThread final
{
public:
	explicit EncodeThread(EncodeFrameMailbox& mailbox, D3D11NvEncoder_Impl& encoder);

	EncodeThread(const EncodeThread&) = delete;
	EncodeThread& operator=(const EncodeThread&) = delete;

private:
	static void Run(std::stop_token stopToken, EncodeFrameMailbox& mailbox, D3D11NvEncoder_Impl& encoder);

	std::jthread m_thread;
};
