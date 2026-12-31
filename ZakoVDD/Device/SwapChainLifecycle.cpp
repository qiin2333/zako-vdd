#include "..\Driver.h"
#include "..\Core\DriverState.h"
#include "..\Logging\Logger.h"
#include "IndirectDeviceContext.h"
#include "MonitorState.h"

#include <chrono>
#include <algorithm>
#include <exception>
#include <memory>
#include <utility>

using namespace std;
using namespace Microsoft::IndirectDisp;

std::unique_lock<std::recursive_timed_mutex> IndirectDeviceContext::LockForMonitorCallback(UINT64 generation)
{
	// The callback may already be waiting when teardown starts. Recheck
	// between short waits so IddCx can finish that same monitor's departure.
	// Contention with ordinary work or another monitor is not a rejection.
	std::unique_lock<std::recursive_timed_mutex> lock(m_monitorsMutex, std::defer_lock);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(AssignJoinTimeoutMs);
	while (m_DepartingGeneration.load() != generation && std::chrono::steady_clock::now() < deadline)
	{
		if (lock.try_lock_for(std::chrono::milliseconds(RetirementReapSliceMs)))
			break;
	}
	return lock;
}

IndirectDeviceContext::MonitorMap::const_iterator IndirectDeviceContext::FindActiveMonitorLocked(IDDCX_MONITOR monitor, UINT64 generation) const
{
	return std::find_if(m_Monitors.begin(), m_Monitors.end(), [=](const auto &entry)
	{
		const auto &registration = entry.second;
		return registration.arrived && registration.handle == monitor && registration.generation == generation;
	});
}

NTSTATUS IndirectDeviceContext::AssignSwapChain(IDDCX_MONITOR Monitor, UINT64 generation, IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent)
{
	// Only STATUS_SUCCESS transfers ownership. Do not touch or delete a
	// swap chain delivered for an obsolete monitor.
	auto lock = LockForMonitorCallback(generation);
	if (!lock)
		return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
	const auto monitor = FindActiveMonitorLocked(Monitor, generation);
	if (monitor == m_Monitors.end())
		return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;

	// A monitor can receive another assign or unassign while we drain
	// its old publisher. Never start a stale assignment after relocking.
	const auto index = monitor->first;
	const UINT64 assignment = ++m_Monitors.at(index).assignment;
	auto previous = DetachProcessorLocked(Monitor);
	lock.unlock();
	RetireProcessor(std::move(previous), Monitor, 0);
	if (!WaitForProcessorRetirement(Monitor, AssignJoinTimeoutMs))
		return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;

	lock = LockForMonitorCallback(generation);
	if (!lock)
		return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
	const auto current = FindActiveMonitorLocked(Monitor, generation);
	if (current == m_Monitors.end() || current->first != index || current->second.assignment != assignment)
		return STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;

	return StartSwapChainLocked(index, generation, Monitor, SwapChain, RenderAdapter, NewFrameEvent)
		? STATUS_SUCCESS : STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
}

bool IndirectDeviceContext::StartProcessorLocked(IDDCX_MONITOR monitor, UINT64 generation, HANDLE frame, std::unique_ptr<SwapChainProcessor> processor)
{
	if (FindActiveMonitorLocked(monitor, generation) == m_Monitors.end())
		return false;
	// Prepare the stop event and both entries before launching the worker.
	// Unassign can signal the event even if CreateThread is still in progress.
	if (!processor->Prepare(frame))
		return false;
	try
	{
		auto slot = m_ProcessingThreads.emplace(monitor, std::move(processor));
		if (!slot.second)
			return false;
		m_callbacks.SetWorker(monitor, slot.first->second->StopEvent());
		if (slot.first->second->Start())
		{
			m_IdleRestart.Assigned();
			return true;
		}
	}
	catch (...)
	{
		VDD_LOG_ERROR("Exception during swap-chain worker startup");
	}

	// No worker took ownership. Returning ABANDON_SWAPCHAIN leaves the
	// swap chain with IddCx. Remove the borrowed event before closing it.
	m_callbacks.SetWorker(monitor, nullptr);
	m_ProcessingThreads.erase(monitor);
	return false;
}

bool IndirectDeviceContext::StartSwapChainLocked(unsigned int monitorIndex, UINT64 generation, IDDCX_MONITOR Monitor, IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent)
{
	auto device = std::make_shared<Direct3DDevice>(RenderAdapter);
	HANDLE hMouseEventForProcessor = nullptr;
	ReleaseCursorEventLocked(Monitor, true);

	bool hardwareCursorEnabled;
	bool alphaCursorSupportEnabled;
	int cursorMaxX;
	int cursorMaxY;
	IDDCX_XOR_CURSOR_SUPPORT xorCursorSupportLevel;
	{
		lock_guard<mutex> cursorSettingsLock(g_CursorSettingsMutex);
		hardwareCursorEnabled = hardwareCursor;
		alphaCursorSupportEnabled = alphaCursorSupport;
		cursorMaxX = CursorMaxX;
		cursorMaxY = CursorMaxY;
		xorCursorSupportLevel = XorCursorSupportLevel;
	}

	if (hardwareCursorEnabled)
	{
		HANDLE hMouseEvent = CreateEventA(nullptr, false, false, nullptr);
		if (!hMouseEvent)
		{
			VDD_LOG_ERROR("Failed to create mouse event. No hardware cursor supported!");
		}
		else
		{
			m_MouseEvents[Monitor] = hMouseEvent;

			IDDCX_CURSOR_CAPS cursorInfo = {};
			cursorInfo.Size = sizeof(cursorInfo);
			cursorInfo.ColorXorCursorSupport = xorCursorSupportLevel;
			cursorInfo.AlphaCursorSupport = alphaCursorSupportEnabled;
			cursorInfo.MaxX = cursorMaxX;
			cursorInfo.MaxY = cursorMaxY;
			VDD_LOG_INFO_STREAM("Setting up hardware cursor: MaxX=" << cursorInfo.MaxX
			                    << ", MaxY=" << cursorInfo.MaxY
			                    << ", alpha=" << cursorInfo.AlphaCursorSupport
			                    << ", xor=" << cursorInfo.ColorXorCursorSupport);

			IDARG_IN_SETUP_HWCURSOR hwCursor = {};
			hwCursor.CursorInfo = cursorInfo;
			hwCursor.hNewCursorDataAvailable = hMouseEvent;

			const NTSTATUS status = IddCxMonitorSetupHardwareCursor(Monitor, &hwCursor);
			if (!NT_SUCCESS(status))
			{
				CloseHandle(hMouseEvent);
				m_MouseEvents.erase(Monitor);
				VDD_LOG_ERROR_STREAM("Failed to setup hardware cursor. Status: 0x" << std::hex << status);
			}
			else
			{
				hMouseEventForProcessor = hMouseEvent;
				VDD_LOG_DEBUG("Hardware cursor setup completed successfully.");
			}
		}
	}
	else
	{
		VDD_LOG_DEBUG("Hardware cursor is disabled or its event is still in use, Skipped creation.");
	}

	auto processor = std::make_unique<SwapChainProcessor>(SwapChain, device, monitorIndex, Monitor, hMouseEventForProcessor);
	{
		auto modeIt = m_CommittedTargetModes.find(Monitor);
		if (modeIt != m_CommittedTargetModes.end())
		{
			auto hdrIt = m_CommittedTargetHdrStates.find(Monitor);
			const bool hasExpectedHdrState = hdrIt != m_CommittedTargetHdrStates.end();
			processor->PublishModeMetadata(modeIt->second,
			                                    hasExpectedHdrState,
			                                    hasExpectedHdrState && hdrIt->second);
		}

		lock_guard<mutex> hdrLock(s_HdrSettingsMutex);
		auto hdrIt = s_MonitorHdrSettingsMap.find(Monitor);
		if (hdrIt != s_MonitorHdrSettingsMap.end())
		{
			processor->UpdateHdrLuminanceMetadata(hdrIt->second.maxNits,
			                                           hdrIt->second.minNits,
			                                           hdrIt->second.maxFALL);
		}
	}
	return StartProcessorLocked(Monitor, generation, NewFrameEvent, std::move(processor));
}

void IndirectDeviceContext::CommitModes(const IDARG_IN_COMMITMODES *pInArgs)
{
	if (!pInArgs || !pInArgs->pPaths)
	{
		return;
	}

	std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
	for (UINT i = 0; i < pInArgs->PathCount; ++i)
	{
		const auto &path = pInArgs->pPaths[i];
		if (!path.MonitorObject)
		{
			continue;
		}

		if ((path.Flags & IDDCX_PATH_FLAGS_ACTIVE) != 0)
		{
			m_CommittedTargetModes[path.MonitorObject] = path.TargetVideoSignalInfo;
			m_CommittedTargetHdrStates.erase(path.MonitorObject);

			auto procIt = m_ProcessingThreads.find(path.MonitorObject);
			if (procIt != m_ProcessingThreads.end() && procIt->second)
			{
				procIt->second->PublishModeMetadata(path.TargetVideoSignalInfo, false, false);
			}
		}
		else
		{
			m_CommittedTargetModes.erase(path.MonitorObject);
			m_CommittedTargetHdrStates.erase(path.MonitorObject);

			auto procIt = m_ProcessingThreads.find(path.MonitorObject);
			if (procIt != m_ProcessingThreads.end() && procIt->second)
			{
				procIt->second->ClearExpectedMode();
			}
		}
	}
}

void IndirectDeviceContext::CommitModes2(const IDARG_IN_COMMITMODES2 *pInArgs)
{
	if (!pInArgs || !pInArgs->pPaths)
	{
		return;
	}

	std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
	for (UINT i = 0; i < pInArgs->PathCount; ++i)
	{
		const auto &path = pInArgs->pPaths[i];
		if (!path.MonitorObject)
		{
			continue;
		}

		if ((path.Flags & IDDCX_PATH_FLAGS_ACTIVE) != 0)
		{
			m_CommittedTargetModes[path.MonitorObject] = path.TargetVideoSignalInfo;
			const bool hasExpectedHdrState =
				path.WireFormatInfo.ColorSpace != IDDCX_COLOR_SPACE_UNINITIALIZED;
			const bool expectedIsHdr =
				path.WireFormatInfo.ColorSpace == IDDCX_COLOR_SPACE_G2084_P2020;
			if (hasExpectedHdrState)
			{
				m_CommittedTargetHdrStates[path.MonitorObject] = expectedIsHdr;
			}
			else
			{
				m_CommittedTargetHdrStates.erase(path.MonitorObject);
			}

			auto procIt = m_ProcessingThreads.find(path.MonitorObject);
			if (procIt != m_ProcessingThreads.end() && procIt->second)
			{
				procIt->second->PublishModeMetadata(path.TargetVideoSignalInfo,
				                                    hasExpectedHdrState,
				                                    expectedIsHdr);
			}
		}
		else
		{
			m_CommittedTargetModes.erase(path.MonitorObject);
			m_CommittedTargetHdrStates.erase(path.MonitorObject);

			auto procIt = m_ProcessingThreads.find(path.MonitorObject);
			if (procIt != m_ProcessingThreads.end() && procIt->second)
			{
				procIt->second->ClearExpectedMode();
			}
		}
	}
}

void IndirectDeviceContext::UpdateMonitorHdrLuminanceMetadata(IDDCX_MONITOR Monitor, UINT64 generation)
{
	auto lock = LockForMonitorCallback(generation);
	if (!lock)
	{
		if (m_DepartingGeneration.load() != generation)
			m_callbacks.Defer(Monitor, generation, vdd::MonitorCallbackQueue::Notification::Hdr);
		return;
	}
	ApplyHdrLocked(Monitor, generation);
}

void IndirectDeviceContext::ApplyHdrLocked(IDDCX_MONITOR Monitor, UINT64 generation)
{
	if (FindActiveMonitorLocked(Monitor, generation) == m_Monitors.end())
		return;

	// CreateMonitor holds the monitor lock through arrival and publication
	// of the configured luminance. Never write back a pre-arrival snapshot.
	MonitorHdrSettings settings;
	{
		lock_guard<mutex> hdrLock(s_HdrSettingsMutex);
		auto it = s_MonitorHdrSettingsMap.find(Monitor);
		if (it == s_MonitorHdrSettingsMap.end())
			return;
		settings = it->second;
	}

	auto procIt = m_ProcessingThreads.find(Monitor);
	if (procIt != m_ProcessingThreads.end() && procIt->second)
	{
		procIt->second->UpdateHdrLuminanceMetadata(settings.maxNits, settings.minNits, settings.maxFALL);
	}
}

NTSTATUS IndirectDeviceContext::OpenFrameChannel(const VDD_FRAME_CHANNEL_OPEN_REQUEST& request,
                                                 HANDLE targetProcess,
                                                 VDD_FRAME_CHANNEL_OPEN_RESPONSE& response)
{
	// Keep only the exporter alive during cross-process handle copies. It
	// is unique per assignment and cannot be reused while we hold a reference.
	std::shared_ptr<SharedFrameExporter> exporter;
	IDDCX_MONITOR monitor = nullptr;
	{
		std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
		for (const auto& pair : m_ProcessingThreads)
		{
			if (pair.second && pair.second->MonitorIndex() == request.MonitorIndex && m_callbacks.HasWorker(pair.first))
			{
				monitor = pair.first;
				exporter = pair.second->ActiveExporter();
				break;
			}
		}
	}
	if (!exporter)
		return STATUS_DEVICE_NOT_READY;

	const NTSTATUS status = exporter->OpenFrameChannel(request, targetProcess, response);
	if (!NT_SUCCESS(status))
		return status;
	{
		std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
		const auto current = m_ProcessingThreads.find(monitor);
		if (current != m_ProcessingThreads.end() && m_callbacks.HasWorker(monitor) && current->second->ActiveExporter() == exporter)
			return STATUS_SUCCESS;
	}
	SharedFrameExporter::CloseFrameChannelResponseHandles(targetProcess, response);
	return STATUS_DEVICE_NOT_READY;
}

bool IndirectDeviceContext::DrainMonitorCallbacks()
{
	// Never block a pool thread on the callback lock. Take at most one
	// monitor per pass and recheck its identity before using the handle.
	std::unique_lock<std::recursive_timed_mutex> lock(m_monitorsMutex, std::try_to_lock);
	if (!lock)
		return true;
	vdd::MonitorCallbackQueue::Pending pending{};
	std::unique_ptr<SwapChainProcessor> processor;
	if (m_callbacks.Take(pending) &&
	    FindActiveMonitorLocked(pending.monitor, pending.generation) != m_Monitors.end())
	{
		if (pending.detach)
			processor = DetachProcessorLocked(pending.monitor);
		if (pending.hdr)
			ApplyHdrLocked(pending.monitor, pending.generation);
	}
	lock.unlock();

	RetireProcessor(std::move(processor), pending.monitor, 0);
	ReapRetiredProcessors(0);
	std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
	return !m_RetiringProcessors.empty();
}

void IndirectDeviceContext::UnassignSwapChain(IDDCX_MONITOR Monitor, UINT64 generation)
{
	std::unique_ptr<SwapChainProcessor> processingThread;
	{
		auto lock = LockForMonitorCallback(generation);
		if (!lock)
		{
			m_callbacks.Defer(Monitor, generation, vdd::MonitorCallbackQueue::Notification::Unassign);
			return;
		}
		const auto active = FindActiveMonitorLocked(Monitor, generation);
		if (active == m_Monitors.end())
			return;
		++m_Monitors.at(active->first).assignment;
		VDD_LOG_INFO("Unassigning Swapchain. Processing will be stopped.");
		processingThread = DetachProcessorLocked(Monitor);
		if (!processingThread)
		{
			VDD_LOG_DEBUG("No SwapChain processing thread to stop for this monitor");
		}
	}

	// Wait only for frame/cursor calls. WDF cleanup may itself need this
	// callback to return. Only a signalled thread handle permits destruction.
	if (processingThread)
		processingThread->StopForUnassign(UnassignJoinTimeoutMs);
	RetireProcessor(std::move(processingThread), Monitor, 0);
}

void IndirectDeviceContext::UnassignAllSwapChains()
{
	vector<pair<IDDCX_MONITOR, unique_ptr<SwapChainProcessor>>> processingThreads;
	{
		std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);

		VDD_LOG_INFO("Unassigning all SwapChains.");
		for (auto& entry : m_Monitors)
			++entry.second.assignment;
		vector<IDDCX_MONITOR> monitors;
		monitors.reserve(m_ProcessingThreads.size());
		for (const auto &entry : m_ProcessingThreads)
		{
			monitors.push_back(entry.first);
		}
		for (IDDCX_MONITOR monitor : monitors)
		{
			processingThreads.emplace_back(monitor, DetachProcessorLocked(monitor));
		}
	}
	// Only control commands and device cleanup reach this path, neither of
	// which runs under an IddCx callback watchdog, so the wait is unbounded
	// like before, but with m_monitorsMutex released.
	for (auto &entry : processingThreads)
	{
		RetireProcessor(std::move(entry.second), entry.first, INFINITE);
	}
	Sleep(50);
}

std::unique_ptr<SwapChainProcessor> IndirectDeviceContext::DetachProcessorLocked(IDDCX_MONITOR Monitor)
{
	auto scIt = m_ProcessingThreads.find(Monitor);
	if (scIt == m_ProcessingThreads.end())
	{
		return nullptr;
	}

	// Revoke the worker before making detachment visible to callbacks.
	// No wait here: initialization and cleanup run outside this lock.
	if (scIt->second)
		scIt->second->RequestStop();
	auto processor = std::move(scIt->second);
	m_ProcessingThreads.erase(scIt);
	if (processor)
	{
		m_callbacks.SetWorker(Monitor, nullptr);
		std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
		++m_RetiringProcessors[Monitor];
	}
	return processor;
}

bool IndirectDeviceContext::RetireProcessor(std::unique_ptr<SwapChainProcessor> processor, IDDCX_MONITOR Monitor, DWORD timeoutMs)
{
	if (!processor)
	{
		return true;
	}

	if (!processor->Stop(timeoutMs))
	{
		std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
		m_RetiredProcessors.emplace_back(Monitor, std::move(processor));
		return false;
	}

	// The worker has exited, so the destructor's unbounded Stop() returns at once.
	processor.reset();
	FinishProcessorRetirement(Monitor);
	return true;
}

void IndirectDeviceContext::FinishProcessorRetirement(IDDCX_MONITOR Monitor)
{
	std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
	auto retiringIt = m_RetiringProcessors.find(Monitor);
	if (retiringIt != m_RetiringProcessors.end() && --retiringIt->second == 0)
	{
		m_RetiringProcessors.erase(retiringIt);
	}
	m_RetirementCv.notify_all();
}

bool IndirectDeviceContext::WaitForProcessorRetirement(IDDCX_MONITOR Monitor, DWORD timeoutMs)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	for (;;)
	{
		// Only reaping clears the count of a worker that exited after its bounded
		// stop expired, and nothing notifies when such a worker exits, so probe
		// without blocking before every wait and wait only in short slices.
		ReapRetiredProcessors(0);

		std::unique_lock<std::mutex> retirementLock(m_RetirementMutex);
		if (m_RetiringProcessors.count(Monitor) == 0)
		{
			return true;
		}
		const auto now = std::chrono::steady_clock::now();
		if (now >= deadline)
		{
			return false;
		}
		const auto slice = std::min<std::chrono::steady_clock::duration>(deadline - now,
		                                                                   std::chrono::milliseconds(RetirementReapSliceMs));
		m_RetirementCv.wait_for(retirementLock, slice, [&]
		{
			return m_RetiringProcessors.count(Monitor) == 0;
		});
	}
}

void IndirectDeviceContext::ReapRetiredProcessors(DWORD timeoutMs)
{
	// A scan temporarily removes entries and joins outside m_RetirementMutex.
	// The control thread and callbacks can reap concurrently after detachment.
	std::unique_lock<std::mutex> scan(m_reapMutex, std::defer_lock);
	if (timeoutMs == INFINITE)
		scan.lock();
	else if (!scan.try_lock())
		return;
	const bool unbounded = timeoutMs == INFINITE;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	for (;;)
	{
		// Non-blocking pass over every entry, so a busy worker for one monitor
		// cannot hold back workers of other monitors that have already exited.
		bool reaped = false;
		for (size_t index = 0;;)
		{
			IDDCX_MONITOR monitor = nullptr;
			std::unique_ptr<SwapChainProcessor> processor;
			{
				std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
				if (index >= m_RetiredProcessors.size())
					break;
				monitor = m_RetiredProcessors[index].first;
				processor = std::move(m_RetiredProcessors[index].second);
				m_RetiredProcessors.erase(m_RetiredProcessors.begin() + index);
			}
			if (processor->Stop(0))
			{
				processor.reset();
				FinishProcessorRetirement(monitor);
				reaped = true;
				continue;
			}
			{
				std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
				m_RetiredProcessors.emplace(m_RetiredProcessors.begin() + index, monitor, std::move(processor));
			}
			++index;
		}

		{
			std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
			if (m_RetiredProcessors.empty())
			{
				return;
			}
		}
		if (reaped)
		{
			continue;
		}
		if (!unbounded && std::chrono::steady_clock::now() >= deadline)
		{
			return;
		}

		// Only busy workers remain. Wait one slice on the first of them, then
		// rescan, so an exit during the wait is noticed for any of them.
		DWORD sliceMs = INFINITE;
		if (!unbounded)
		{
			const auto remaining = deadline - std::chrono::steady_clock::now();
			const auto slice = std::max(std::chrono::steady_clock::duration::zero(),
			                            std::min<std::chrono::steady_clock::duration>(remaining,
			                                                                        std::chrono::milliseconds(RetirementReapSliceMs)));
			sliceMs = static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(slice).count());
		}
		IDDCX_MONITOR monitor = nullptr;
		std::unique_ptr<SwapChainProcessor> processor;
		{
			std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
			monitor = m_RetiredProcessors.front().first;
			processor = std::move(m_RetiredProcessors.front().second);
			m_RetiredProcessors.erase(m_RetiredProcessors.begin());
		}
		const bool exited = processor->Stop(sliceMs);
		if (exited)
		{
			processor.reset();
			FinishProcessorRetirement(monitor);
			continue;
		}
		std::lock_guard<std::mutex> retirementLock(m_RetirementMutex);
		m_RetiredProcessors.emplace(m_RetiredProcessors.begin(), monitor, std::move(processor));
	}
}

bool IndirectDeviceContext::ReleaseCursorEventLocked(IDDCX_MONITOR Monitor, bool previousWorkerRetired)
{
	auto meIt = m_MouseEvents.find(Monitor);
	if (meIt == m_MouseEvents.end())
	{
		return previousWorkerRetired;
	}
	// A worker that is still retiring keeps waiting on this handle. Closing it
	// now would leave that wait on a closed or already reused handle.
	if (!previousWorkerRetired)
	{
		return false;
	}
	if (meIt->second != nullptr)
	{
		CloseHandle(meIt->second);
	}
	m_MouseEvents.erase(meIt);
	VDD_LOG_DEBUG("Cleaned up existing mouse event handle");
	return true;
}
