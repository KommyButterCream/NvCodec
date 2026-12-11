#pragma once

#include "../../Core/Concurrency/ThreadBase.h"

class D3D11NvDecoder_Impl;
class DecodePacketQueue;

// 패킷을 파싱하고 출력 프레임을 콜백에 전달하는 내부 워커다.
// 콜백 밖에서도 사용할 프레임은 콜백 안에서 참조를 추가한다.
class DecodeThread final : public Core::Concurrency::ThreadBase
{
public:
	DecodeThread();
	~DecodeThread() override;

	DecodeThread(const DecodeThread&) = delete;
	DecodeThread& operator=(const DecodeThread&) = delete;
	DecodeThread(DecodeThread&&) = delete;
	DecodeThread& operator=(DecodeThread&&) = delete;

public:
	[[nodiscard]] bool Initialize(DecodePacketQueue* queue, D3D11NvDecoder_Impl* decoder);
	void Shutdown();

private:
	void Run() override;

private:
	DecodePacketQueue* m_inputQueue = nullptr;	// 디코딩 입력 큐
	D3D11NvDecoder_Impl* m_decoder = nullptr;
};
