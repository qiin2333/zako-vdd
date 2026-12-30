#pragma once

#include "Direct3DDevice.h"
#include "CursorExporter.h"
#include "SharedFrameExporter.h"

#include <memory>

namespace Microsoft
{
	namespace WRL
	{
		namespace Wrappers
		{
			typedef HandleT<HandleTraits::HANDLENullTraits> Thread;
		}
	}

	namespace IndirectDisp
	{
		class SwapChainProcessor
		{
		public:
			SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DDevice> Device, HANDLE NewFrameEvent,
			                    unsigned int MonitorIndex, IDDCX_MONITOR Monitor, HANDLE hMouseEvent);
			~SwapChainProcessor();
			bool CreateStopEvent();
			bool Start();

			// Signals the worker and waits up to timeoutMs for it to exit. Returns
			// true once the thread has exited, meaning the worker no longer touches
			// the swap chain, the monitor or any exporter. A false return leaves the
			// processor intact so the caller can keep it in a retirement list and try
			// again later; the destructor repeats the wait without a bound.
			bool Stop(DWORD timeoutMs);

			void PublishModeMetadata(const DISPLAYCONFIG_VIDEO_SIGNAL_INFO &mode,
			                         bool hasExpectedHdrState,
			                         bool expectedIsHdr);
			void ClearExpectedMode();
			void UpdateHdrLuminanceMetadata(float maxNits, float minNits, float maxFALL);
			NTSTATUS OpenFrameChannel(const VDD_FRAME_CHANNEL_OPEN_REQUEST& request,
			                          HANDLE targetProcess,
			                          VDD_FRAME_CHANNEL_OPEN_RESPONSE& response);

		private:
			static DWORD CALLBACK RunThread(LPVOID Argument);

			void Run();
			void RunCore();
			void ServiceCursor();
			void PollCursor();

		public:
			IDDCX_SWAPCHAIN m_hSwapChain;
			std::shared_ptr<Direct3DDevice> m_Device;
			HANDLE m_hAvailableBufferEvent;
			Microsoft::WRL::Wrappers::Thread m_hThread;
			Microsoft::WRL::Wrappers::Event m_hTerminateEvent;
			unsigned int m_MonitorIndex;
			std::unique_ptr<SharedFrameExporter> m_Exporter;
			std::unique_ptr<CursorExporter> m_CursorExporter;
			HRESULT m_LastCursorQueryStatus = S_OK;
			ULONGLONG m_LastCursorPollTick = 0;
		};
	}
}
