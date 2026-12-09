#pragma once

#include "../../Core/Concurrency/ThreadBase.h"

#include "NvEncPacket.h"

class D3D11NvEncoder_Impl;
class EncodeFrameQueue;

// 큐에서 프레임을 꺼내 인코더에 밀어 넣는 워커.
//
// DLL 내부 전용이다. 예전에는 공개 클래스라 그 껍데기가 엔코더의 패킷 콜백을
// 가로채 자기 콜백으로 다시 뿌렸다. 지금은 D3D11NvEncoder 가 이 스레드를
// 소유하고, 결과는 앱이 엔코더에 등록한 SetEncodedPacketCallback 으로 바로 간다.
//
// 출력 회수는 이 스레드가 하지 않는다. 그건 EncodeCompletionThread 담당이고,
// 출력 회수는 항상 별도의 완료 스레드가 담당한다.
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
