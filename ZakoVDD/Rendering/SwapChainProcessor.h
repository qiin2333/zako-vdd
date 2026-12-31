#pragma once

#include "Direct3DDevice.h"
#include "CursorExporter.h"
#include "SharedFrameExporter.h"

#include <memory>
#include <SwapChainSession.h>

namespace Microsoft
{
	namespace IndirectDisp
	{
		class SwapChainProcessor
		{
		public:
			SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DDevice> Device,
			                    unsigned int MonitorIndex, IDDCX_MONITOR Monitor, HANDLE hMouseEvent);
			~SwapChainProcessor();
			bool Prepare(HANDLE frame) { return m_Session.Prepare(frame); }
			HANDLE StopEvent() const { return m_Session.StopEvent(); }
			void RequestStop() { m_Session.RequestStop(); }
			void StopForUnassign(DWORD budget) { m_Session.StopForUnassign(budget); }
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
			std::shared_ptr<SharedFrameExporter> ActiveExporter() const
			{
				return m_Session.Processing() ? m_Exporter : nullptr;
			}
			unsigned int MonitorIndex() const { return m_MonitorIndex; }

		private:
			static DWORD CALLBACK RunThread(LPVOID Argument);

			void ReleaseResources();
			void RunCore();
			void ServiceCursor();
			void PollCursor();

			IDDCX_SWAPCHAIN m_hSwapChain;
			std::shared_ptr<Direct3DDevice> m_Device;
			vdd::SwapChainSession m_Session;
			unsigned int m_MonitorIndex;
			std::shared_ptr<SharedFrameExporter> m_Exporter;
			std::unique_ptr<CursorExporter> m_CursorExporter;
			HRESULT m_LastCursorQueryStatus = S_OK;
			ULONGLONG m_LastCursorPollTick = 0;
		};
	}
}
