#pragma once

#include "../../Core/Concurrency/ThreadBase.h"


class D3D11NvEncoder_Impl;
class EncodeFrameQueue;

// 최신 입력을 복사·변환·제출한다. 출력 회수는 별도 완료 워커가 담당한다.
class EncodeThread final : public Core::Concurrency::ThreadBase
{
public:
	EncodeThread();
	~EncodeThread();

	EncodeThread(const EncodeThread&) = delete;
	EncodeThread& operator=(const EncodeThread&) = delete;

	bool Initialize(EncodeFrameQueue* queue, D3D11NvEncoder_Impl* encoder);
	void Shutdown();

private:
	void Run() override;

private:
	EncodeFrameQueue* m_inputQueue = nullptr;
	D3D11NvEncoder_Impl* m_encoder = nullptr;
};
