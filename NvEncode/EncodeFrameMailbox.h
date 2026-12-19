#pragma once

#include "NvEncTypes.h"

#include <condition_variable> // for std::condition_variable
#include <mutex> // for std::mutex

// Shared Pool 에서 최신 대기 입력 하나를 유지하고, 처리 중인 입력과 반납을 관리한다.
// 공유 입력 풀을 처리한다. 인코더 풀이 아니다.
class EncodeFrameMailbox
{
public:
	using InputFrame = NvEncInputFrame;
	using ReleaseFrameCallback = NvEncFrameReleaseCallback;

	EncodeFrameMailbox() = default;
	~EncodeFrameMailbox();

	EncodeFrameMailbox(const EncodeFrameMailbox&) = delete;
	EncodeFrameMailbox& operator=(const EncodeFrameMailbox&) = delete;
	EncodeFrameMailbox(EncodeFrameMailbox&&) = delete;
	EncodeFrameMailbox& operator=(EncodeFrameMailbox&&) = delete;

public:
	bool Initialize(ReleaseFrameCallback callback, void* userData);
	void Shutdown();

	// 대기 입력을 교체하면 이전 입력은 잠금 밖에서 반납한다.
	[[nodiscard]] NvEncEnqueueResult PostFrame(const InputFrame& frame);

	// 입력이 올 때까지 기다린 뒤 pending을 held로 전환
	InputFrame* AcquireReadFrame();

	// held 사용 완료 처리 및 반납 콜백 호출
	void ReleaseReadFrame();

	bool IsRunning() const;

private:
	// 유효한 입력에 대해 등록된 반납 콜백 호출
	void ReleaseInputFrame(const InputFrame& frame);

	InputFrame m_pendingFrame = {};
	InputFrame m_heldFrame = {};

	bool m_hasPendingFrame = false;
	bool m_hasHeldFrame = false;
	bool m_running = false;

	ReleaseFrameCallback m_releaseCallback = nullptr;
	void* m_releaseCallbackUserData = nullptr;

	mutable std::mutex m_mutex;
	std::condition_variable m_inputCondition;
};
