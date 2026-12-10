#pragma once

#include "../../Core/Concurrency/ThreadBase.h"

class D3D11NvEncoder_Impl;
class EncodeFrameMailbox;

// 최신 입력을 복사·변환·제출한다. 출력 회수는 별도 완료 워커가 담당한다.
class EncodeThread final : public Core::Concurrency::ThreadBase
{
public:
	EncodeThread();
	~EncodeThread();

	EncodeThread(const EncodeThread&) = delete;
	EncodeThread& operator=(const EncodeThread&) = delete;

	bool Initialize(EncodeFrameMailbox* mailbox, D3D11NvEncoder_Impl* encoder);
	void Shutdown();

private:
	void Run() override;

private:
	EncodeFrameMailbox* m_inputMailbox = nullptr;	// 인코딩 입력 메일박스
	D3D11NvEncoder_Impl* m_encoder = nullptr;
};
