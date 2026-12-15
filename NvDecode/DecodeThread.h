#pragma once

#include <condition_variable> // for std::condition_variable_any
#include <mutex>              // for std::mutex
#include <stop_token>         // for std::stop_token
#include <thread>             // for std::jthread

class D3D11NvDecoder_Impl;
class DecodePacketQueue;

// 입력 큐의 압축 데이터를 디코딩하고 완성된 프레임을 콜백으로 전달한다.
// 세션을 중지하면 워커 스레드는 대기 상태로 돌아가 다음 세션에서 재사용된다.
class DecodeThread final
{
public:
    explicit DecodeThread(D3D11NvDecoder_Impl& decoder);
    ~DecodeThread();

    DecodeThread(const DecodeThread&) = delete;
    DecodeThread& operator=(const DecodeThread&) = delete;
    DecodeThread(DecodeThread&&) = delete;
    DecodeThread& operator=(DecodeThread&&) = delete;

    [[nodiscard]] bool StartSession(DecodePacketQueue& queue);
    void StopSession();

private:
    void Run(std::stop_token stopToken);
    void DecodeFrames(DecodePacketQueue& queue);

private:
    D3D11NvDecoder_Impl& m_decoder;
    std::mutex m_mutex;
    std::condition_variable_any m_sessionChanged;

    // 워커가 이전 세션에 대한 접근을 마친 뒤에만 nullptr로 되돌린다.
    DecodePacketQueue* m_inputQueue = nullptr;

    // 마지막에 생성하고 가장 먼저 합류시켜 대기 객체의 수명을 보장한다.
    std::jthread m_thread;
};