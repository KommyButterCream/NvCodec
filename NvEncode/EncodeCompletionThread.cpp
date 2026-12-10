#include "pch.h"

#include "EncodeCompletionThread.h"
#include "D3D11NvEncoder_Impl.h"

EncodeCompletionThread::EncodeCompletionThread()
    : Core::Concurrency::ThreadBase(L"EncodeCompletionThread")
{
}

EncodeCompletionThread::~EncodeCompletionThread()
{
    Shutdown();
}

bool EncodeCompletionThread::Initialize(D3D11NvEncoder_Impl* encoder)
{
    if (!encoder)
    {
        return false;
    }
    
    Shutdown();
    m_encoder = encoder;
    
    if (!Start())
    {
        m_encoder = nullptr;
        return false;
    }
    
    return true;
}

void EncodeCompletionThread::Shutdown()
{
    if (m_encoder)
    {
        m_encoder->RequestCompletionStop();
    }

    Stop();
    m_encoder = nullptr;
}

void EncodeCompletionThread::Run()
{
    while (!IsStopRequested() && m_encoder->WaitForOutput())
    {
        // NvEnc 인코딩 완료 이벤트를 대기하고 인코딩 결과 비트스트림을
        // NvEncPacket 로 wrapping 해서 등록된 callback 을 호출한다.
        if (!m_encoder->ProcessEncodeCompletion(GetStopEvent()))
        {
            break;
        }
    }
}
