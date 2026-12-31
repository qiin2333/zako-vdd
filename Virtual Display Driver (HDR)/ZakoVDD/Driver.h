#pragma once

#define NOMINMAX
#include <windows.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <avrt.h>
#include <wrl.h>

#include <memory>
#include <SwapChainSession.h>
#include <vector>
#include <tuple>
#include <string>
#include <map>
#include <mutex>
#include <atomic>
#include <IdleRestart.h>
#include <MonitorCallbackQueue.h>
#include <condition_variable>

#include "Trace.h"

// Forward declarations for global variables
extern UINT numVirtualDisplays;
extern std::vector<std::tuple<int, int, int, int>> monitorModes;

namespace Microsoft
{
    namespace IndirectDisp
    {
        /// <summary>
        /// Manages the creation and lifetime of a Direct3D render device.
        /// </summary>
        struct Direct3DDevice
        {
            Direct3DDevice(LUID AdapterLuid);
            Direct3DDevice();
            HRESULT Init();

            LUID AdapterLuid;
            Microsoft::WRL::ComPtr<IDXGIFactory5> DxgiFactory;
            Microsoft::WRL::ComPtr<IDXGIAdapter1> Adapter;
            Microsoft::WRL::ComPtr<ID3D11Device> Device;
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> DeviceContext;
        };

        // Forward declaration for VDD->Sunshine direct-capture frame exporter
        class SharedFrameExporter;

        /// <summary>
        /// Manages a thread that consumes buffers from an indirect display swap-chain object.
        /// </summary>
        class SwapChainProcessor
        {
        public:
            SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DDevice> Device, unsigned int MonitorIndex);
            ~SwapChainProcessor();
            bool Prepare(HANDLE frame) { return m_Session.Prepare(frame); }
            HANDLE StopEvent() const { return m_Session.StopEvent(); }
            void RequestStop() { m_Session.RequestStop(); }
            void StopForUnassign(DWORD budget) { m_Session.StopForUnassign(budget); }
            bool Start();

            // Signals the worker and waits up to timeoutMs for it to exit. Returns
            // true once the thread has exited, meaning the worker no longer touches
            // the swap chain or any exporter. A false return leaves the processor
            // intact so the caller can keep it in a retirement list and try again
            // later; the destructor repeats the wait without a bound.
            bool Stop(DWORD timeoutMs);

            void PublishModeMetadata(const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& mode);
            void UpdateHdrMetadata(bool isHdr, float maxNits, float minNits, float maxFALL);

        private:
            static DWORD CALLBACK RunThread(LPVOID Argument);

            void ReleaseResources();
            void RunCore();

            IDDCX_SWAPCHAIN m_hSwapChain;
            std::shared_ptr<Direct3DDevice> m_Device;
            vdd::SwapChainSession m_Session;
            unsigned int m_MonitorIndex;
            std::unique_ptr<SharedFrameExporter> m_Exporter;
        };

        /// <summary>
        /// Provides a sample implementation of an indirect display driver.
        /// </summary>
        class IndirectDeviceContext
        {
        public:
            IndirectDeviceContext(_In_ WDFDEVICE WdfDevice);
            virtual ~IndirectDeviceContext();

            void InitAdapter();
            void FinishInit();
            bool IsAdapterReady() const noexcept { return m_AdapterReady.load(std::memory_order_acquire); }

            bool CreateMonitor(unsigned int index, const GUID* pClientGuid = nullptr, float maxNits = 1000.0f, float minNits = 0.0001f, float maxFALL = 0.0f, float widthCm = 0.0f, float heightCm = 0.0f);
            bool DestroyMonitor(unsigned int index);

            NTSTATUS AssignSwapChain(IDDCX_MONITOR Monitor, UINT64 generation, IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent);
            void UnassignSwapChain(IDDCX_MONITOR Monitor, UINT64 generation);
            void CommitModes(const IDARG_IN_COMMITMODES* pInArgs);
            void CommitModes2(const IDARG_IN_COMMITMODES2* pInArgs);
            void UpdateMonitorHdrMetadata(IDDCX_MONITOR Monitor, UINT64 generation);

            // Helper methods for driver reload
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

            // Publish the current monitorModes list to all live monitors.
            //
            // refreshMonitorDescription == true re-enumerates every monitor
            // (departure + arrival) so Windows reparses the monitor description.
            // This is the only way to introduce a mode that is absent from the
            // description Windows has cached, and it works on every IddCx
            // version -- required on Win10, where IddCxMonitorUpdateModes2 does
            // not exist.
            //
            // refreshMonitorDescription == false takes the lightweight
            // IddCxMonitorUpdateModes2 path, which avoids the DWM window
            // rearrangement that follows departure/arrival but can only
            // reorder / drop modes already present in the description.
            //
            // Returns the number of monitors successfully refreshed, or -1 when
            // the lightweight path was requested and the API is unavailable.
            int RefreshMonitorModes(bool refreshMonitorDescription);

        private:
            bool WaitForSystemStabilization(int timeoutMs, const char *operation);
            bool ValidateMonitorState(const char *operation);

        protected:
            // Everything CreateMonitor needs to rebuild a monitor identically.
            // Retained per index so RecreateMonitor can replay the original
            // arrival after a departure.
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
            // Joins retired processors whose worker has exited by now. Busy workers
            // never hold back the others; the caller's budget bounds the wait.
            void ReapRetiredProcessors(DWORD timeoutMs);
            void FinishProcessorRetirement(IDDCX_MONITOR Monitor);
            // Closes the monitor's cursor event so a new one can be set up, unless a
            // worker that is still retiring may still be involved with it. Returns
            // whether the caller may set up the cursor for the new assignment. The
            // caller holds m_monitorsMutex.
            bool ReleaseCursorEventLocked(IDDCX_MONITOR Monitor, bool previousWorkerRetired);

            WDFDEVICE m_WdfDevice;
            IDDCX_ADAPTER m_Adapter;
            // IddCx adapters are initialized in two stages. The adapter handle
            // returned by IddCxAdapterInitAsync must not host monitors until
            // EvtIddCxAdapterInitFinished reports success.
            std::atomic_bool m_AdapterReady{false};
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

            std::map<IDDCX_MONITOR, DISPLAYCONFIG_VIDEO_SIGNAL_INFO> m_CommittedTargetModes;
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
