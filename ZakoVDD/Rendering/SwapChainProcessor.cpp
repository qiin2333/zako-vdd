#include "SwapChainProcessor.h"

#include "..\Logging\Logger.h"

#include <exception>

using namespace std;
using namespace Microsoft::WRL;

namespace
{
	// Idle re-query cadence for the hardware cursor, see RunCore(). The exporter
	// used to poll every 33 ms on its own thread; the fallback tick keeps that
	// safety net for cursor changes IddCx does not signal.
	constexpr DWORD CursorFallbackPollMs = 50;
}

namespace Microsoft
{
namespace IndirectDisp
{

SwapChainProcessor::SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, shared_ptr<Direct3DDevice> Device,
	                                       unsigned int MonitorIndex, IDDCX_MONITOR Monitor, HANDLE hMouseEvent)
	: m_hSwapChain(hSwapChain), m_Device(Device), m_MonitorIndex(MonitorIndex)
{
	VDD_LOG_DEBUG_STREAM("Constructing SwapChainProcessor:"
	                     << "\n  SwapChain Handle: " << static_cast<void*>(hSwapChain)
	                     << "\n  Device Pointer: " << static_cast<void*>(Device.get())
	                     << "\n  Monitor Index: " << MonitorIndex);

	// Initialize the VDD->external consumer frame exporter (best effort).
	try
	{
		m_Exporter = std::make_shared<SharedFrameExporter>(MonitorIndex, Device);
	}
	catch (...)
	{
		VDD_LOG_ERROR("[VddExport] Failed to construct SharedFrameExporter (non-fatal)");
		m_Exporter.reset();
	}

	// The cursor is rendered by IddCx out-of-band and is not present in the
	// framebuffer copied by SharedFrameExporter. Export its metadata alongside
	// the frame channel when hardware-cursor setup provided an event.
	if (Monitor && hMouseEvent)
	{
		try
		{
			m_CursorExporter = std::make_unique<CursorExporter>(MonitorIndex, Monitor, hMouseEvent);
		}
		catch (...)
		{
			VDD_LOG_ERROR("[VddCursor] Failed to construct CursorExporter (non-fatal)");
			m_CursorExporter.reset();
		}
	}
	else
	{
		VDD_LOG_DEBUG("[VddCursor] Skipping CursorExporter (no monitor handle or hardware cursor disabled)");
	}
}

bool SwapChainProcessor::Start()
{
	// Pin the WDF object across an unassign that returns during D3D init.
	// A failed launch leaves deletion to IddCx.
	WdfObjectReferenceWithTag((WDFOBJECT)m_hSwapChain, this);
	if (m_Session.Start(RunThread, this))
		return true;
	WdfObjectDereferenceWithTag((WDFOBJECT)m_hSwapChain, this);
	VDD_LOG_ERROR("Failed to create swap-chain worker");
	return false;
}

SwapChainProcessor::~SwapChainProcessor()
{
	// RunThread borrows this through the very last WDF dereference.
	Stop(INFINITE);
}

bool SwapChainProcessor::Stop(DWORD timeoutMs)
{
	m_Session.RequestStop();
	return m_Session.Join(timeoutMs);
}

void SwapChainProcessor::PublishModeMetadata(const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& mode,
                                             bool hasExpectedHdrState,
                                             bool expectedIsHdr)
{
	if (!m_Exporter)
	{
		return;
	}

	const UINT width = mode.activeSize.cx ? static_cast<UINT>(mode.activeSize.cx) : static_cast<UINT>(mode.totalSize.cx);
	const UINT height = mode.activeSize.cy ? static_cast<UINT>(mode.activeSize.cy) : static_cast<UINT>(mode.totalSize.cy);
	m_Exporter->PublishModeMetadata(width, height, hasExpectedHdrState, expectedIsHdr);
}

void SwapChainProcessor::ClearExpectedMode()
{
	if (m_Exporter)
	{
		m_Exporter->ClearExpectedMode();
	}
}

void SwapChainProcessor::UpdateHdrLuminanceMetadata(float maxNits, float minNits, float maxFALL)
{
	if (!m_Exporter)
	{
		return;
	}

	m_Exporter->UpdateHdrLuminanceMetadata(maxNits, minNits, maxFALL);
}

void SwapChainProcessor::ReleaseResources()
{
	// A detached worker may sit in the retirement list until the next
	// lifecycle callback. Do not retain its textures or D3D device there.
	m_CursorExporter.reset();
	if (m_Exporter)
		m_Exporter->Close();
	m_Device.reset();
}

DWORD CALLBACK SwapChainProcessor::RunThread(LPVOID argument)
{
	auto& worker = *static_cast<SwapChainProcessor*>(argument);
	auto& session = worker.m_Session;
	HANDLE task = nullptr;
	try
	{
		if (!session.Cancelled())
		{
			const HRESULT hr = worker.m_Device->Init();
			if (FAILED(hr))
			{
				// Deletion requests a replacement. Bound the retry rate on a
				// failing adapter without delaying an explicit cancellation.
				VDD_LOG_ERROR("Swap-chain D3D initialization failed");
				WaitForSingleObject(session.StopEvent(), 250);
			}
			else if (session.BeginProcessing())
			{
				DWORD index = 0;
				task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &index);
				if (task)
					AvSetMmThreadPriority(task, AVRT_PRIORITY_CRITICAL);
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
				worker.RunCore();
			}
		}
	}
	catch (...)
	{
		VDD_LOG_ERROR("Exception in swap-chain worker");
	}

	// No more IddCx calls or publications. Cleanup can block until the
	// unassign callback returns, so notify it before deleting the chain.
	session.EndProcessing();
	if (task)
		AvRevertMmThreadCharacteristics(task);
	worker.ReleaseResources();
	WdfObjectDelete((WDFOBJECT)worker.m_hSwapChain);
	WdfObjectDereferenceWithTag((WDFOBJECT)worker.m_hSwapChain, &worker);
	return 0;
}

void SwapChainProcessor::PollCursor()
{
	if (!m_CursorExporter || m_Session.Cancelled())
	{
		return;
	}

	const HRESULT status = m_CursorExporter->Poll();
	// Every attempt restarts the retry cadence in ServiceCursor().
	m_LastCursorPollTick = GetTickCount64();
	if (status == m_LastCursorQueryStatus)
	{
		// The idle fallback tick re-queries without a new signal, so an
		// unchanged result is not logged again. The first failure and every
		// change still are.
		return;
	}
	m_LastCursorQueryStatus = status;

	if (FAILED(status))
	{
		VDD_LOG_WARNING_STREAM("[VddCursor] Query failed for monitor=" << m_MonitorIndex
		                     << " (status 0x" << std::hex << status << ")");
	}
}

void SwapChainProcessor::ServiceCursor()
{
	if (!m_CursorExporter)
	{
		return;
	}

	const HANDLE hCursorEvent = m_CursorExporter->GetCursorDataAvailableEvent();
	if (!hCursorEvent)
	{
		return;
	}

	// Non-blocking drain: the event is auto-reset, so a signalled event means
	// there is cursor data to publish. Runs on the swap-chain processing thread
	// together with all other IddCx calls for this monitor.
	if (WaitForSingleObject(hCursorEvent, 0) == WAIT_OBJECT_0)
	{
		PollCursor();
		return;
	}

	// A failed query consumed its signal, so nothing would re-query until the
	// next cursor event or an idle tick, and while frames keep flowing there is
	// no idle tick. Re-query on the fallback cadence after a failure.
	if (FAILED(m_LastCursorQueryStatus) && GetTickCount64() - m_LastCursorPollTick >= CursorFallbackPollMs)
	{
		PollCursor();
	}
}

void SwapChainProcessor::RunCore()
{
	// Get the DXGI device interface
	ComPtr<IDXGIDevice> DxgiDevice;
	HRESULT hr = m_Device->Device.As(&DxgiDevice);
	if (FAILED(hr))
	{
		VDD_LOG_ERROR_STREAM("Failed to get DXGI device interface. HRESULT: " << hr);
		return;
	}

	IDARG_IN_SWAPCHAINSETDEVICE SetDevice = {};
	SetDevice.pDevice = DxgiDevice.Get();

	if (m_Session.Cancelled())
		return;
	hr = IddCxSwapChainSetDevice(m_hSwapChain, &SetDevice);
	if (FAILED(hr))
	{
		// 0x887A0026 = DXGI_ERROR_ACCESS_LOST
		// This usually means the OS already unassigned/abandoned this swap-chain. Treat as a normal teardown path.
		if (hr != static_cast<HRESULT>(0x887A0026))
		{
			VDD_LOG_ERROR_STREAM("Failed to set device to swap chain. HRESULT: " << hr);
		}
		return;
	}

	if (m_Session.Cancelled())
		return;

	// Raise GPU priority to realtime for this device to avoid starvation under heavy GPU load (IddCx 1.9+)
	if (IDD_IS_FUNCTION_AVAILABLE(IddCxSetRealtimeGPUPriority))
	{
		IDARG_IN_SETREALTIMEGPUPRIORITY PriorityArgs = {};
		PriorityArgs.pDevice = DxgiDevice.Get();
		hr = IddCxSetRealtimeGPUPriority(m_hSwapChain, &PriorityArgs);
		if (FAILED(hr))
		{
			VDD_LOG_WARNING_STREAM("IddCxSetRealtimeGPUPriority failed (non-fatal). HRESULT: 0x" << hex << hr);
		}
		else
		{
			VDD_LOG_DEBUG("GPU priority raised to realtime for swap chain processing");
		}
	}

	if (m_Session.Cancelled())
		return;
	try
	{
		if (m_CursorExporter && !m_CursorExporter->Start())
			m_CursorExporter.reset();
	}
	catch (...)
	{
		VDD_LOG_WARNING("[VddCursor] Cursor channel unavailable; continuing video");
		m_CursorExporter.reset();
	}

	// Publish an initial hardware-cursor snapshot. The hNewCursorDataAvailable
	// event only signals new cursor data; nothing guarantees that the state
	// already present when the hardware cursor was set up triggers the event,
	// so the shared mapping would otherwise stay empty/stale until the next
	// cursor change. This thread owns the swap chain at this point, so the
	// query is in the right place.
	if (m_CursorExporter)
	{
		PollCursor();
	}

	// Cache function availability check outside the loop for better performance
	const bool useBuffer2 = IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireBuffer2);

	// Acquire and release buffers in a loop
	for (;;)
	{
		// Terminate must be observed even while frames keep arriving. The
		// E_PENDING wait below is the only other place the event is checked, so a
		// worker that never runs out of frames would otherwise keep going after
		// an unassign until IddCx's callback watchdog fires.
		if (m_Session.Cancelled())
		{
			break;
		}

		ComPtr<IDXGIResource> AcquiredBuffer;

		// Ask for the next buffer from the producer
		IDARG_IN_RELEASEANDACQUIREBUFFER2 BufferInArgs = {};
		BufferInArgs.Size = sizeof(BufferInArgs);
		IDXGIResource* pSurface = nullptr;
		UINT64 presentDisplayQpc = 0;
		UINT presentationFrameNumber = 0;
		UINT dirtyRectCount = 0;
		DXGI_COLOR_SPACE_TYPE surfaceColorSpace = DXGI_COLOR_SPACE_CUSTOM;
		bool hasSurfaceColorSpace = false;

		if (useBuffer2)
		{
			IDARG_OUT_RELEASEANDACQUIREBUFFER2 Buffer = {};
			hr = IddCxSwapChainReleaseAndAcquireBuffer2(m_hSwapChain, &BufferInArgs, &Buffer);
			pSurface = Buffer.MetaData.pSurface;
			presentDisplayQpc = Buffer.MetaData.PresentDisplayQPCTime;
			presentationFrameNumber = Buffer.MetaData.PresentationFrameNumber;
			dirtyRectCount = Buffer.MetaData.DirtyRectCount;
			surfaceColorSpace = Buffer.MetaData.SurfaceColorSpace;
			hasSurfaceColorSpace = surfaceColorSpace != DXGI_COLOR_SPACE_CUSTOM;
		}
		else
		{
			IDARG_OUT_RELEASEANDACQUIREBUFFER Buffer = {};
			hr = IddCxSwapChainReleaseAndAcquireBuffer(m_hSwapChain, &Buffer);
			pSurface = Buffer.MetaData.pSurface;
			presentDisplayQpc = Buffer.MetaData.PresentDisplayQPCTime;
			presentationFrameNumber = Buffer.MetaData.PresentationFrameNumber;
			dirtyRectCount = Buffer.MetaData.DirtyRectCount;
		}
		// AcquireBuffer immediately returns STATUS_PENDING if no buffer is yet available
		if (hr == E_PENDING)
		{
			// We must wait for a new buffer. The hardware-cursor event is added
			// here so cursor queries run on this same thread (issue #8): IddCx
			// DDI calls for a monitor must stay serialized with the
			// swap-chain work, and no cursor query may outlive the swap chain.
			HANDLE waitHandles[3];
			DWORD waitHandleCount = 0;
			waitHandles[waitHandleCount++] = m_Session.FrameEvent();
			waitHandles[waitHandleCount++] = m_Session.StopEvent();

			HANDLE hCursorEvent = m_CursorExporter ? m_CursorExporter->GetCursorDataAvailableEvent() : nullptr;
			const bool hasCursorWait = hCursorEvent != nullptr;
			if (hasCursorWait)
			{
				waitHandles[waitHandleCount++] = hCursorEvent;
			}

			// Let the kernel wake us on the event. With a cursor exporter the wait
			// is bounded: a cursor change that did not signal
			// hNewCursorDataAvailable is picked up by the fallback tick below
			// instead of staying stale until the next signal.
			const DWORD waitTimeoutMs = hasCursorWait ? CursorFallbackPollMs : INFINITE;
			DWORD WaitResult = WaitForMultipleObjects(waitHandleCount, waitHandles, FALSE, waitTimeoutMs);

			if (WaitResult == WAIT_OBJECT_0)
			{
				// We have a new buffer, so try the AcquireBuffer again
				continue;
			}
			else if (WaitResult == WAIT_OBJECT_0 + 1)
			{
				// We need to terminate
				break;
			}
			else if (hasCursorWait && WaitResult == WAIT_OBJECT_0 + 2)
			{
				// New hardware-cursor data; query it on this thread, then keep
				// waiting for the next frame.
				PollCursor();
				continue;
			}
			else if (WaitResult == WAIT_TIMEOUT)
			{
				// Idle fallback tick, see CursorFallbackPollMs.
				PollCursor();
				continue;
			}
			else
			{
				// The wait was cancelled or something unexpected happened
				hr = (WaitResult == WAIT_FAILED) ? HRESULT_FROM_WIN32(GetLastError()) : HRESULT_FROM_WIN32(WaitResult);
				VDD_LOG_ERROR_STREAM("Unexpected wait result. HRESULT: " << hr);
				break;
			}
		}
		else if (SUCCEEDED(hr))
		{
			AcquiredBuffer.Attach(pSurface);

			// VDD->Sunshine direct-capture export. Best-effort, never throws,
			// failure here MUST NOT stall the IddCx swap-chain loop.
			if (m_Exporter && !m_Session.Cancelled())
			{
				m_Exporter->PushFrame(AcquiredBuffer.Get(),
				                      surfaceColorSpace,
				                      hasSurfaceColorSpace,
				                      presentDisplayQpc,
				                      presentationFrameNumber,
				                      dirtyRectCount);
			}

			AcquiredBuffer.Reset();
			hr = IddCxSwapChainFinishedProcessingFrame(m_hSwapChain);
			if (FAILED(hr))
			{
				break;
			}

			// While frames flow continuously, the E_PENDING wait above is never
			// reached, so the cursor data-available event would never be served
			// and the exported cursor would go stale under sustained frames.
			// Drain any pending event non-blocking here, on this same thread,
			// keeping all IddCx calls serialized once more.
			ServiceCursor();

			// Frame statistics can be reported here once encode/send timings are tracked.
			// IddCxSwapChainReportFrameStatistics(m_hSwapChain, ...);
		}
		else
		{
			// Only build log message when actually needed (error case)
			// 0x887A0026 = DXGI_ERROR_ACCESS_LOST: treat as normal swap-chain teardown.
			if (hr != static_cast<HRESULT>(0x887A0026))
			{
				VDD_LOG_ERROR_STREAM("Failed to acquire buffer. Exiting loop. HRESULT: " << hr);
			}
			// The swap-chain was likely abandoned (e.g. DXGI_ERROR_ACCESS_LOST), so exit the processing loop
			break;
		}
	}
}

}
}
