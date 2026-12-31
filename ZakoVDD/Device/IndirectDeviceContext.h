#pragma once

#include "..\Driver.h"
#include "..\Rendering\SwapChainProcessor.h"

#include <atomic>
#include <MonitorCallbackQueue.h>
#include <IdleRestart.h>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>

namespace Microsoft
{
	namespace IndirectDisp
	{
		class IndirectDeviceContext
		{
		public:
			struct MonitorRecreationResult
			{
				std::size_t expected = 0;
				std::size_t recreated = 0;
			};

			IndirectDeviceContext(_In_ WDFDEVICE WdfDevice);
			virtual ~IndirectDeviceContext();

			void InitAdapter();
			void FinishInit();

			bool CreateMonitor(unsigned int index, const GUID *pClientGuid = nullptr, float maxNits = 1000.0f, float minNits = 0.0001f, float maxFALL = 0.0f, float widthCm = 0.0f, float heightCm = 0.0f);
			bool DestroyMonitor(unsigned int index);

			NTSTATUS AssignSwapChain(IDDCX_MONITOR Monitor, UINT64 generation, IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent);
			void UnassignSwapChain(IDDCX_MONITOR Monitor, UINT64 generation);
			void CommitModes(const IDARG_IN_COMMITMODES *pInArgs);
			void CommitModes2(const IDARG_IN_COMMITMODES2 *pInArgs);
			void UpdateMonitorHdrLuminanceMetadata(IDDCX_MONITOR Monitor, UINT64 generation);
			NTSTATUS OpenFrameChannel(const VDD_FRAME_CHANNEL_OPEN_REQUEST& request,
			                          HANDLE targetProcess,
			                          VDD_FRAME_CHANNEL_OPEN_RESPONSE& response);

			bool IdleRestartReserved() const { return m_IdleRestart.Reserved(); }
			bool RequestIdleRestart(DWORD pid, VDD_IDLE_RESTART* result)
			{
				// IddCx owns the IOCTL callback. Never wait on a monitor operation
				// that may need the same callback stack to make progress.
				std::unique_lock<std::recursive_mutex> lifecycle(m_lifecycleMutex, std::try_to_lock);
				if (!lifecycle)
					return false;
				if (!result)
					return m_IdleRestart.Cancel(pid);
				std::unique_lock<std::recursive_timed_mutex> monitors(m_monitorsMutex, std::try_to_lock);
				if (!monitors || !m_Monitors.empty() || !m_ProcessingThreads.empty())
					return false;
				std::unique_lock<std::mutex> retiring(m_RetirementMutex, std::try_to_lock);
				if (!retiring || !m_RetiringProcessors.empty())
					return false;
				DWORD handles = 0;
				return GetProcessHandleCount(GetCurrentProcess(), &handles) &&
				       m_IdleRestart.Reserve(pid, handles, GetTickCount64(), *result);
			}

			bool HasActiveSwapChain() const { std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex); return !m_ProcessingThreads.empty(); }
			bool HasActiveMonitor() const { std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex); return !m_Monitors.empty(); }
			bool HasMonitor(unsigned int index) const { std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex); return m_Monitors.count(index) > 0; }
			void UnassignAllSwapChains();
			bool DestroyAllMonitors();
			MonitorRecreationResult RecreateAllMonitors();

			int RefreshMonitorModes(bool refreshMonitorDescription, bool reuseLiveDescriptions = false);

		protected:
		// IddCx arms a watchdog of about 5 s around EvtIddCxMonitorAssignSwapChain
		// and EvtIddCxMonitorUnassignSwapChain and holds the monitor lock while
		// they run (upstream Virtual-Display-Driver #531, from dump analysis). A
		// worker blocked in WdfObjectDelete(swap chain) needs that lock to finish,
		// so these callbacks must never wait for a worker without a bound. D3D
		// initialization runs on the worker and is cancellable before binding.
		static constexpr DWORD UnassignJoinTimeoutMs = 1000;
		static constexpr DWORD AssignJoinTimeoutMs = 500;
		// The control thread releases the callback lock before draining workers.
		static constexpr DWORD DestroyJoinTimeoutMs = 2000;
		// Nothing notifies when a retired worker finally exits, so a wait for its
		// retirement reaps in slices of this length instead of sleeping to its
		// deadline.
		static constexpr DWORD RetirementReapSliceMs = 10;

			struct MonitorCreationParams
			{
				bool hasClientGuid = false;
				GUID clientGuid{};
				float maxNits = 1000.0f;
				float minNits = 0.0001f;
				float maxFALL = 0.0f;
				float widthCm = 0.0f;
				float heightCm = 0.0f;
			};

			bool RecreateMonitor(unsigned int index);
			bool UpdateTargetModesWithinDescription(unsigned int index, const std::vector<std::tuple<int, int, int, int>> &modes);

		// Moves the processor for Monitor out of m_ProcessingThreads and counts it
		// as retiring. The caller holds m_monitorsMutex. The count stays in place
		// until the worker has actually exited, whether that happens inside
		// RetireProcessor() or later in ReapRetiredProcessors().
		std::unique_ptr<SwapChainProcessor> DetachProcessorLocked(IDDCX_MONITOR Monitor);
		// Stops the worker with a bounded wait and destroys it once it has exited.
		// Returns false if the worker was still busy; the processor is then kept in
		// m_RetiredProcessors and still counted as retiring. The join may run with
		// m_monitorsMutex held (control paths) or released (IddCx callbacks), but
		// never holds m_RetirementMutex.
		bool RetireProcessor(std::unique_ptr<SwapChainProcessor> processor, IDDCX_MONITOR Monitor, DWORD timeoutMs);
		// Waits up to timeoutMs until no processor for Monitor is retiring.
		bool WaitForProcessorRetirement(IDDCX_MONITOR Monitor, DWORD timeoutMs);
		// Joins retired processors whose worker has exited by now. Stops at the
		// caller's budget; busy workers never hold back the others.
		void ReapRetiredProcessors(DWORD timeoutMs);
		void FinishProcessorRetirement(IDDCX_MONITOR Monitor);
		// Closes the monitor's cursor event so a new one can be set up, unless a
		// worker that is still retiring may still wait on it. Returns whether the
		// caller may export the cursor for the new assignment. The caller holds
		// m_monitorsMutex.
		bool ReleaseCursorEventLocked(IDDCX_MONITOR Monitor, bool previousWorkerRetired);

			WDFDEVICE m_WdfDevice;
			IDDCX_ADAPTER m_Adapter;
			// A callback can outlive a departure and a new monitor at the same
			// connector can reuse the WDF handle. Copy the generation from the
			// monitor's WDF context at callback entry, before taking the lock.
			struct MonitorRegistration
			{
				IDDCX_MONITOR handle;
				UINT64 generation;
				bool arrived;
				std::vector<BYTE> edid;
				bool retryDeparture = false;
				UINT64 assignment = 0;
			};
			bool PrepareMonitorLocked(unsigned int index, const MonitorCreationParams &requested, bool &reuse);
			using MonitorMap = std::map<unsigned int, MonitorRegistration>;
			std::unique_lock<std::recursive_timed_mutex> LockForMonitorCallback(UINT64 generation);
			MonitorMap::const_iterator FindActiveMonitorLocked(IDDCX_MONITOR monitor, UINT64 generation) const;
			IDDCX_MONITOR CreateAndArriveMonitorLocked(unsigned int index, IDARG_IN_MONITORCREATE& create, std::vector<BYTE> edid);
			bool DepartMonitor(unsigned int index, IDDCX_MONITOR hMonitor);
			void CleanupDepartedMonitorLocked(unsigned int index, IDDCX_MONITOR hMonitor);
			bool StartSwapChainLocked(unsigned int monitorIndex, UINT64 generation, IDDCX_MONITOR Monitor, IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent);

			bool StartProcessorLocked(IDDCX_MONITOR monitor, UINT64 generation, HANDLE frame, std::unique_ptr<SwapChainProcessor> processor);
			// Only control paths take this mutex. Lock order: lifecycle, monitors, retirement.
			std::recursive_mutex m_lifecycleMutex;
			vdd::IdleRestart m_IdleRestart;
			std::mutex m_reapMutex;
			mutable std::recursive_timed_mutex m_monitorsMutex;
			UINT64 m_NextMonitorGeneration = 0;
			// Destructions are serialized. Once detached, the worker belongs
			// to DestroyMonitor and neither callback must wait for departure.
			std::atomic<UINT64> m_DepartingGeneration{0};
			MonitorMap m_Monitors;
			std::map<unsigned int, MonitorCreationParams> m_MonitorCreationParams;
			// Mode list each live monitor was created with, i.e. the monitor
			// description Windows parsed on arrival.
			std::map<unsigned int, std::vector<std::tuple<int, int, int, int>>> m_MonitorDescriptionModes;
			// A failed recreation must be retried even if SETMODES repeats the
			// staged list. The old monitor may already have been quiesced.
			std::set<unsigned int> m_PendingMonitorModeRecreation;

			std::map<IDDCX_MONITOR, DISPLAYCONFIG_VIDEO_SIGNAL_INFO> m_CommittedTargetModes;
			// Presence in this map means CommitModes2 supplied an authoritative
			// target color space. The bool is true for HDR10 and false for SDR/WCG.
			std::map<IDDCX_MONITOR, bool> m_CommittedTargetHdrStates;
			std::map<IDDCX_MONITOR, std::unique_ptr<SwapChainProcessor>> m_ProcessingThreads;
			std::map<IDDCX_MONITOR, HANDLE> m_MouseEvents;
		// Processors whose worker outlived a bounded stop. Owned by the context
		// until ReapRetiredProcessors() can join them.
		std::vector<std::pair<IDDCX_MONITOR, std::unique_ptr<SwapChainProcessor>>> m_RetiredProcessors;
		// Detached processors per monitor whose worker has not exited yet. Guarded
		// by m_RetirementMutex, which is never held while joining a worker or while
		// taking m_monitorsMutex. Retirement therefore completes even while another
		// thread holds m_monitorsMutex and waits on m_RetirementCv.
		std::mutex m_RetirementMutex;
		std::condition_variable m_RetirementCv;
		std::map<IDDCX_MONITOR, unsigned int> m_RetiringProcessors;

			void ApplyHdrLocked(IDDCX_MONITOR monitor, UINT64 generation);
			bool DrainMonitorCallbacks();
			vdd::MonitorCallbackQueue m_callbacks{this, [](void* owner) {
				return static_cast<IndirectDeviceContext*>(owner)->DrainMonitorCallbacks();
			}};

		public:
			static const DISPLAYCONFIG_VIDEO_SIGNAL_INFO s_KnownMonitorModes[];
			static std::vector<BYTE> s_KnownMonitorEdid;
		};
	}
}
