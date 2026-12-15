#pragma once

#include <stop_token> // for std::stop_token
#include <thread> // for std::jthread

class D3D11NvEncoder_Impl;

// 제출 순서대로 NVENC 완료를 기다리고 비트스트림을 회수한다.
class EncodeCompletionThread final
{
public:
	explicit EncodeCompletionThread(D3D11NvEncoder_Impl& encoder);

	EncodeCompletionThread(const EncodeCompletionThread&) = delete;
	EncodeCompletionThread& operator=(const EncodeCompletionThread&) = delete;

private:
	static void Run(std::stop_token stopToken, D3D11NvEncoder_Impl& encoder);

	std::jthread m_thread;
};
