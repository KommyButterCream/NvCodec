#include "EncodeCompletionThread.h"

#include "D3D11NvEncoder_Impl.h"

#include <stop_token> // for std::stop_token

EncodeCompletionThread::EncodeCompletionThread(D3D11NvEncoder_Impl& encoder)
    : m_thread(
          [&encoder](std::stop_token stopToken)
          {
	          Run(stopToken, encoder);
          })
{
}

void EncodeCompletionThread::Run(std::stop_token stopToken, D3D11NvEncoder_Impl& encoder)
{
	while (encoder.WaitForOutput(stopToken))
	{
		if (!encoder.ProcessEncodeCompletion(stopToken))
		{
			break;
		}
	}
}
