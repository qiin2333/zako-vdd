// Executes the production swap-chain retirement and stop bodies against real
// threads and events, with worker exit under test control.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#include <winternl.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <wrl/wrappers/corewrappers.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std;
using IDDCX_MONITOR = void*;
using IDDCX_SWAPCHAIN = void*;
using Microsoft::WRL::Wrappers::Event;
namespace Microsoft { namespace WRL { namespace Wrappers { typedef HandleT<HandleTraits::HANDLENullTraits> Thread; } } }
using Microsoft::WRL::Wrappers::Thread;
using Clock = chrono::steady_clock;
// Production keeps this constant in an anonymous namespace of
// SwapChainProcessor.cpp; the extracted ServiceCursor() body refers to it.
constexpr DWORD CursorFallbackPollMs = 30;

#define VDD_LOG_INFO_STREAM(value) do { ostringstream stream; stream << value; } while(false)
#define VDD_LOG_WARNING_STREAM(value) VDD_LOG_INFO_STREAM(value)
#define VDD_LOG_ERROR_STREAM(value) VDD_LOG_INFO_STREAM(value)
#define VDD_LOG_DEBUG_STREAM(value) VDD_LOG_INFO_STREAM(value)
#define VDD_LOG_INFO(value) ((void)(value))
#define VDD_LOG_WARNING(value) ((void)(value))
#define VDD_LOG_ERROR(value) ((void)(value))
#define VDD_LOG_DEBUG(value) ((void)(value))
#define Sleep(ms) ((void)(ms))

// Cursor exporter double: each poll returns the next scripted status, then
// S_OK once the script is exhausted.
class CursorExporter {
public:
    explicit CursorExporter(HANDLE event) : m_event(event) {}
    HANDLE GetCursorDataAvailableEvent() const { return m_event; }
    HRESULT Poll() {
        ++polls;
        if(results.empty()) return S_OK;
        const HRESULT status=results.front();
        results.erase(results.begin());
        return status;
    }
    unsigned int polls=0;
    vector<HRESULT> results;
    HANDLE m_event;
};

#include "hdr_settings.inc"
static mutex s_HdrSettingsMutex;
static map<IDDCX_MONITOR,MonitorHdrSettings> s_MonitorHdrSettingsMap;

// Worker double: a real thread that returns once terminate is signaled and its
// exit gate is open. A gated worker models one that is still inside an IddCx
// call; Release() models the IddCx callback returning. Stop() and the
// destructor are the production bodies.
class SwapChainProcessor {
public:
    explicit SwapChainProcessor(bool gated) : m_gated(gated) {}
    ~SwapChainProcessor();
    bool Stop(DWORD timeoutMs);
    void PollCursor();
    void ServiceCursor();
    unsigned hdrUpdates=0;
    MonitorHdrSettings published{};
    void UpdateHdrLuminanceMetadata(float peak,float minNits,float fall) {
        ++hdrUpdates;
        published={peak,minNits,fall};
    }
    void Start() {
        m_hTerminateEvent.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        m_hExitGate.Attach(CreateEventW(nullptr,TRUE,m_gated?FALSE:TRUE,nullptr));
        m_hThread.Attach(CreateThread(nullptr,0,Worker,this,0,nullptr));
    }
    void Release() { SetEvent(m_hExitGate.Get()); }
    bool Exited() const { return WaitForSingleObject(m_hThread.Get(),0)==WAIT_OBJECT_0; }
private:
    static DWORD WINAPI Worker(LPVOID argument) {
        auto* self=static_cast<SwapChainProcessor*>(argument);
        if(WaitForSingleObject(self->m_hTerminateEvent.Get(),INFINITE)==WAIT_OBJECT_0)
            WaitForSingleObject(self->m_hExitGate.Get(),INFINITE);
        return 0;
    }
    Thread m_hThread;
    Event m_hTerminateEvent;
    Event m_hExitGate;
    bool m_gated;
public:
    unsigned int m_MonitorIndex = 0;
    unique_ptr<CursorExporter> m_CursorExporter;
    HRESULT m_LastCursorQueryStatus = S_OK;
    ULONGLONG m_LastCursorPollTick = 0;
};
#include "stop.inc"
#include "cursor_service.inc"

// Count ownership transfers at the WDF/IddCx boundary. No device is installed.
class IndirectDeviceContext;
struct MonitorContext { IndirectDeviceContext* pContext; UINT64 monitorGeneration; };
struct IDARG_IN_MONITORCREATE { bool failCreate=false,failArrival=false; unsigned creates=0,deletes=0; MonitorContext context{}; };
struct IDARG_OUT_MONITORCREATE { IDDCX_MONITOR MonitorObject; };
struct IDARG_OUT_MONITORARRIVAL {};
static NTSTATUS IddCxMonitorCreate(void*,IDARG_IN_MONITORCREATE* request,IDARG_OUT_MONITORCREATE* out) {
    ++request->creates;
    if(request->failCreate) return STATUS_UNSUCCESSFUL;
    out->MonitorObject=request;
    return STATUS_SUCCESS;
}
static MonitorContext* WdfObjectGet_IndirectDeviceContextWrapper(IDDCX_MONITOR handle) {
    return &static_cast<IDARG_IN_MONITORCREATE*>(handle)->context;
}
static NTSTATUS IddCxMonitorArrival(IDDCX_MONITOR handle,IDARG_OUT_MONITORARRIVAL*) {
    return static_cast<IDARG_IN_MONITORCREATE*>(handle)->failArrival ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}
static void WdfObjectDelete(IDDCX_MONITOR handle) {
    ++static_cast<IDARG_IN_MONITORCREATE*>(handle)->deletes;
}

// Context double carrying the production members the retirement bodies use.
// Join budgets keep the production shape (Unassign > Assign, Destroy largest)
// but are scaled down so a gated worker costs tens of milliseconds; the
// production values are policy, not logic.
class IndirectDeviceContext {
public:
    static constexpr DWORD UnassignJoinTimeoutMs = 40;
    static constexpr DWORD AssignJoinTimeoutMs = 20;
    static constexpr DWORD DestroyJoinTimeoutMs = 60;
    static constexpr DWORD RetirementReapSliceMs = 5;
    void* m_Adapter=nullptr;
    map<unsigned,int> m_MonitorCreationParams,m_MonitorDescriptionModes,m_PendingMonitorModeRecreation;
    #include "registration.inc"
    function<bool(unsigned,IDDCX_MONITOR)> onDeparture;
    vector<unsigned> started;
    bool DestroyMonitor(unsigned index);
    void UpdateMonitorHdrLuminanceMetadata(IDDCX_MONITOR monitor,UINT64 generation);
    NTSTATUS AssignSwapChain(IDDCX_MONITOR monitor,UINT64 generation,IDDCX_SWAPCHAIN,LUID,HANDLE);
    NTSTATUS Assign(IDDCX_MONITOR monitor,UINT64 generation) {
        return AssignSwapChain(monitor,generation,nullptr,{},nullptr);
    }
    map<IDDCX_MONITOR,unique_ptr<SwapChainProcessor>> m_ProcessingThreads;
    map<IDDCX_MONITOR,HANDLE> m_MouseEvents;
    vector<pair<IDDCX_MONITOR,unique_ptr<SwapChainProcessor>>> m_RetiredProcessors;
    mutex m_RetirementMutex;
    condition_variable m_RetirementCv;
    map<IDDCX_MONITOR,unsigned int> m_RetiringProcessors;
    void UnassignSwapChain(IDDCX_MONITOR Monitor,UINT64 generation=1);
    void UnassignAllSwapChains();
    unique_ptr<SwapChainProcessor> DetachProcessorLocked(IDDCX_MONITOR Monitor);
    bool RetireProcessor(unique_ptr<SwapChainProcessor> processor,IDDCX_MONITOR Monitor,DWORD timeoutMs);
    void FinishProcessorRetirement(IDDCX_MONITOR Monitor);
    bool WaitForProcessorRetirement(IDDCX_MONITOR Monitor,DWORD timeoutMs);
    void ReapRetiredProcessors(DWORD timeoutMs);
    bool ReleaseCursorEventLocked(IDDCX_MONITOR Monitor,bool previousWorkerRetired);

    IDDCX_MONITOR Seed(unsigned index,bool gated) {
        const auto monitor=reinterpret_cast<IDDCX_MONITOR>(static_cast<uintptr_t>(0x1000+index));
        m_Monitors[index]={monitor,1,true};
        auto processor=make_unique<SwapChainProcessor>(gated);
        processor->Start();
        m_ProcessingThreads[monitor]=std::move(processor);
        return monitor;
    }
    unsigned int RetiringCount(IDDCX_MONITOR monitor) {
        lock_guard<mutex> lock(m_RetirementMutex);
        const auto it=m_RetiringProcessors.find(monitor);
        return it==m_RetiringProcessors.end()?0:it->second;
    }
    // Called from another thread while a join is in progress. A recursive
    // mutex reports itself locked to every other thread, so a successful
    // try_lock proves the joining thread released it.
    bool MonitorLockIsFree() {
        if(m_monitorsMutex.try_lock()) { m_monitorsMutex.unlock(); return true; }
        return false;
    }
    // Gated workers must be released before the context goes out of scope,
    // otherwise their destructors join forever.
    void ReleaseRetired() {
        for(auto& entry:m_RetiredProcessors) entry.second->Release();
        ReapRetiredProcessors(2000);
    }
};
// Exercise the actual admission, rollback and detachment code. Only the
// boundaries that would call IddCx or start D3D processing are test hooks.
bool IndirectDeviceContext::DepartMonitorLocked(unsigned index,IDDCX_MONITOR monitor) {
    return onDeparture ? onDeparture(index,monitor) : true;
}
void IndirectDeviceContext::CleanupDepartedMonitorLocked(unsigned,IDDCX_MONITOR) {}
void IndirectDeviceContext::StartSwapChainLocked(unsigned index,IDDCX_MONITOR,IDDCX_SWAPCHAIN,LUID,HANDLE) {
    started.push_back(index);
}
#include "arrival.inc"
#include "destroy.inc"
#include "assign.inc"
#include "hdr.inc"
struct IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA {};
NTSTATUS
#include "hdr_callback.inc"
#include "retirement.inc"

// Releases gated workers even when a Require throws, so the context destructor
// never joins a worker that was never released.
struct RetiredReleaser {
    IndirectDeviceContext& context;
    ~RetiredReleaser() { context.ReleaseRetired(); }
};
static void Require(bool ok,const char* message) { if(!ok) throw runtime_error(message); }
static long long MillisSince(Clock::time_point start) {
    return std::chrono::duration_cast<chrono::milliseconds>(Clock::now()-start).count();
}

int main() {
    int passed=0,failed=0;
    cout<<unitbuf;
    auto test=[&](const char* name,auto body) {
        try {body();++passed;cout<<"PASS "<<name<<'\n';}
        catch(const exception& ex) {++failed;cout<<"FAIL "<<name<<": "<<ex.what()<<'\n';}
    };
    constexpr auto abandon=STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
    test("hdr_callback_uses_luminance_published_before_creation_unlocks",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        unique_lock creation(ctx.m_monitorsMutex);
        const auto handle=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        Require(handle!=nullptr,"arrival failed");
        auto& worker=ctx.m_ProcessingThreads[handle];
        worker=make_unique<SwapChainProcessor>(false);
        worker->Start();
        Event entered,returned;
        entered.Attach(CreateEventW(nullptr,TRUE,FALSE,nullptr));
        returned.Attach(CreateEventW(nullptr,TRUE,FALSE,nullptr));
        Require(entered.Get() && returned.Get(),"event creation failed");
        thread callback([&]{
            SetEvent(entered.Get());
            VirtualDisplayDriverEvtIddCxMonitorSetDefaultHdrMetadata(handle,nullptr);
            SetEvent(returned.Get());
        });
        const auto ready=WaitForSingleObject(entered.Get(),2000);
        const auto queued=WaitForSingleObject(returned.Get(),20);
        {
            lock_guard<mutex> lock(s_HdrSettingsMutex);
            s_MonitorHdrSettingsMap[handle]={650.0f,0.005f,270.0f};
        }
        creation.unlock();
        callback.join();
        const auto configured=s_MonitorHdrSettingsMap.at(handle);
        s_MonitorHdrSettingsMap.clear();
        Require(ready==WAIT_OBJECT_0 && queued==WAIT_TIMEOUT,"callback did not wait for creation");
        Require(configured.maxNits==650.0f && configured.minNits==0.005f && configured.maxFALL==270.0f,"overwrote configured HDR luminance");
        Require(worker->hdrUpdates==1 && worker->published.maxNits==650.0f &&
                worker->published.minNits==0.005f && worker->published.maxFALL==270.0f,"published default luminance");
        VirtualDisplayDriverEvtIddCxMonitorSetDefaultHdrMetadata(handle,nullptr);
        Require(s_MonitorHdrSettingsMap.empty() && worker->hdrUpdates==1,"missing settings replaced with defaults");
    });
    test("creation_failures_do_not_leave_a_registration",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        request.failCreate=true;
        Require(!ctx.CreateAndArriveMonitorLocked(0,request,{1}),"unexpected creation");
        Require(ctx.m_Monitors.empty() && request.deletes==0,"deleted an uncreated monitor");
        request.failCreate=false;
        request.failArrival=true;
        for(unsigned i=1;i<=100;++i) {
            Require(!ctx.CreateAndArriveMonitorLocked(0,request,{1}),"failed arrival published");
            Require(ctx.m_Monitors.empty() && request.deletes==i,"failed arrival leaked or double deleted");
        }
        request.failArrival=false;
        Require(ctx.CreateAndArriveMonitorLocked(0,request,{2})==&request,"retry failed");
        Require(ctx.DestroyMonitor(0) && request.deletes==100,"deleted an arrived monitor directly");
    });
    test("duplicate_creation_preserves_monitor_and_edid_after_failed_departure",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE first,second;
        const auto live=ctx.CreateAndArriveMonitorLocked(0,first,{1});
        const auto generation=first.context.monitorGeneration;
        ctx.onDeparture=[](unsigned,IDDCX_MONITOR){return false;};
        Require(!ctx.DestroyMonitor(0),"departure unexpectedly succeeded");
        Require(!ctx.CreateAndArriveMonitorLocked(0,second,{2}) && second.creates==0,"duplicate reached IddCx");
        Require(ctx.m_Monitors.at(0).edid==vector<BYTE>{1} && ctx.Assign(live,generation)==STATUS_SUCCESS,"lost original monitor");
        ctx.onDeparture={};
        Require(ctx.DestroyMonitor(0) && ctx.CreateAndArriveMonitorLocked(0,first,{3}),"could not reuse connector");
        Require(first.context.monitorGeneration!=generation,"generation reused");
    });
    test("repeated_create_and_depart_rejects_old_generation",[=]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        UINT64 previous=0;
        for(unsigned i=0;i<100;++i) {
            auto handle=ctx.CreateAndArriveMonitorLocked(0,request,{1,2,3});
            const auto generation=request.context.monitorGeneration;
            Require(handle && generation!=previous,"connector generation did not advance");
            if(previous) Require(ctx.Assign(handle,previous)==abandon,"accepted earlier incarnation");
            Require(ctx.Assign(handle,generation)==STATUS_SUCCESS,"rejected current monitor");
            Require(ctx.DestroyMonitor(0) && ctx.m_Monitors.empty(),"registration survived successful departure");
            previous=generation;
        }
        Require(request.creates==100 && request.deletes==0 && ctx.started.size()==100,"unbalanced lifecycle");
    });
    test("ordinary_lock_contention_preserves_assignment",[]{
        IndirectDeviceContext ctx;
        int handle=0;
        ctx.m_Monitors[0]={&handle,1,true};
        Event started;
        started.Attach(CreateEventW(nullptr,TRUE,FALSE,nullptr));
        Require(started.Get()!=nullptr,"event creation failed");
        NTSTATUS status=STATUS_UNSUCCESSFUL;
        unique_lock lock(ctx.m_monitorsMutex);
        thread callback([&]{
            SetEvent(started.Get());
            status=ctx.Assign(&handle,1);
        });
        const auto entered=WaitForSingleObject(started.Get(),2000);
        this_thread::sleep_for(chrono::milliseconds(10));
        lock.unlock();
        callback.join();
        Require(entered==WAIT_OBJECT_0 && status==STATUS_SUCCESS && ctx.started.size()==1,"transient contention rejected a live monitor");
    });
    test("assign_rejects_unknown_unarrived_and_removed_monitors",[=]{
        IndirectDeviceContext ctx;
        int handle=0;
        Require(ctx.Assign(&handle,1)==abandon,"accepted unknown monitor");
        ctx.m_Monitors[7]={&handle,1,false};
        Require(ctx.Assign(&handle,1)==abandon,"accepted failed arrival");
        ctx.m_Monitors[7].arrived=true;
        Require(ctx.Assign(&handle,1)==STATUS_SUCCESS,"rejected active monitor");
        Require(ctx.DestroyMonitor(7),"failed to remove monitor");
        Require(ctx.Assign(&handle,1)==abandon,"accepted late assignment after departure");
        Require(ctx.started==vector<unsigned>{7},"started processing for an invalid monitor");
    });
    test("departure_releases_queued_and_inline_callbacks",[=]{
        IndirectDeviceContext ctx;
        const auto handle=ctx.Seed(0,false);
        Event entered,returned;
        entered.Attach(CreateEventW(nullptr,TRUE,FALSE,nullptr));
        returned.Attach(CreateEventW(nullptr,TRUE,FALSE,nullptr));
        Require(entered.Get() && returned.Get(),"event creation failed");
        NTSTATUS concurrent=STATUS_SUCCESS,inlineResult=STATUS_SUCCESS;
        bool completed=false,drained=false;
        ctx.onDeparture=[&](unsigned,IDDCX_MONITOR monitor){
            drained=ctx.m_ProcessingThreads.empty() && ctx.RetiringCount(monitor)==0;
            inlineResult=ctx.Assign(monitor,1);
            completed=WaitForSingleObject(returned.Get(),2000)==WAIT_OBJECT_0;
            return true;
        };
        // DestroyAllMonitors/RecreateMonitor hold this outer recursive lock.
        // Start a callback before DestroyMonitor marks the monitor departing.
        unique_lock outer(ctx.m_monitorsMutex);
        thread callback([&]{
            SetEvent(entered.Get());
            concurrent=ctx.Assign(handle,1);
            ctx.UnassignSwapChain(handle,1);
            SetEvent(returned.Get());
        });
        const auto ready=WaitForSingleObject(entered.Get(),2000);
        const auto queued=WaitForSingleObject(returned.Get(),20);
        const bool destroyed=ctx.DestroyMonitor(0);
        outer.unlock();
        callback.join();
        Require(ready==WAIT_OBJECT_0 && queued==WAIT_TIMEOUT,"callback did not wait for the live monitor");
        Require(drained,"departure started before worker exit");
        Require(destroyed && completed,"assign waited for departure while departure waited for assign");
        Require(inlineResult==abandon && concurrent==abandon && ctx.started.empty(),"accepted a departing monitor");
    });
    test("busy_worker_keeps_monitor_and_cursor_until_retry",[=]{
        IndirectDeviceContext ctx;
        RetiredReleaser releaser{ctx};
        const auto monitor=ctx.Seed(0,true);
        HANDLE cursor=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        Require(cursor!=nullptr,"event creation failed");
        ctx.m_MouseEvents[monitor]=cursor;
        int calls=0;
        ctx.onDeparture=[&](unsigned,IDDCX_MONITOR){++calls;return true;};
        Require(!ctx.DestroyMonitor(0) && calls==0,"departed with live worker");
        Require(ctx.m_Monitors.at(0).arrived && ctx.m_DepartingGeneration.load()==0,"monitor left closed");
        Require(WaitForSingleObject(cursor,0)==WAIT_TIMEOUT,"closed cursor before worker exit");
        ctx.ReleaseRetired();
        Require(ctx.DestroyMonitor(0) && calls==1 && ctx.m_MouseEvents.empty(),"retry failed");
        Require(ctx.Assign(monitor,1)==abandon,"accepted assignment after retry");
    });
    test("failed_departure_restores_only_the_previous_arrival_state",[=]{
        IndirectDeviceContext ctx;
        int a=0,b=0;
        ctx.m_Monitors[2]={&a,1,true};
        ctx.m_Monitors[3]={&b,2,false};
        ctx.onDeparture=[](unsigned,IDDCX_MONITOR){return false;};
        Require(!ctx.DestroyMonitor(2) && !ctx.DestroyMonitor(3),"departure failure lost");
        Require(ctx.Assign(&a,1)==STATUS_SUCCESS && ctx.Assign(&b,2)==abandon,"incorrect rollback");
        Require(ctx.started==vector<unsigned>{2},"rollback changed a second monitor");
    });
    test("late_callbacks_cannot_touch_reused_handle",[=]{
        IndirectDeviceContext ctx;
        const auto monitor=ctx.Seed(3,false);
        auto* current=ctx.m_ProcessingThreads.at(monitor).get();
        ctx.m_Monitors[3].generation=2;
        Require(ctx.Assign(monitor,1)==abandon,"old callback assigned the replacement");
        ctx.UnassignSwapChain(monitor,1);
        Require(ctx.m_ProcessingThreads.at(monitor).get()==current,"old callback stopped replacement worker");
        Require(ctx.Assign(monitor,2)==STATUS_SUCCESS && ctx.started==vector<unsigned>{3},"replacement was rejected");
        ctx.UnassignSwapChain(monitor,2);
        Require(ctx.m_ProcessingThreads.empty(),"current callback did not stop worker");
    });
    test("ungated_worker_unassign_destroys_it",[]{
        IndirectDeviceContext ctx;const auto monitor=ctx.Seed(0,false);
        ctx.UnassignSwapChain(monitor);
        Require(ctx.m_ProcessingThreads.empty(),"processor still attached");
        Require(ctx.m_RetiredProcessors.empty() && ctx.RetiringCount(monitor)==0,"stopped worker was retired instead of destroyed");
    });
    test("gated_worker_unassign_is_bounded_and_retires",[]{
        IndirectDeviceContext ctx;const auto monitor=ctx.Seed(0,true);
        RetiredReleaser releaser{ctx};
        const auto start=Clock::now();ctx.UnassignSwapChain(monitor);const auto elapsed=MillisSince(start);
        Require(elapsed>=30 && elapsed<1000,"unassign ignored its join bound");
        Require(ctx.m_ProcessingThreads.empty(),"processor still attached");
        Require(ctx.m_RetiredProcessors.size()==1 && ctx.RetiringCount(monitor)==1,"gated worker not retired");
        Require(!ctx.WaitForProcessorRetirement(monitor,0),"retirement reported complete while worker alive");
    });
    test("unassign_joins_outside_monitor_lock",[]{
        IndirectDeviceContext ctx;const auto monitor=ctx.Seed(0,true);
        RetiredReleaser releaser{ctx};
        bool lockWasFree=false;
        thread probe([&]{ this_thread::sleep_for(chrono::milliseconds(10)); lockWasFree=ctx.MonitorLockIsFree(); });
        ctx.UnassignSwapChain(monitor);probe.join();
        Require(lockWasFree,"unassign joined while holding m_monitorsMutex");
    });
    test("wait_recovers_soon_after_worker_exit",[]{
        IndirectDeviceContext ctx;const auto monitor=ctx.Seed(0,true);ctx.UnassignSwapChain(monitor);
        Require(!ctx.WaitForProcessorRetirement(monitor,20),"wait succeeded while worker gated");
        auto* worker=ctx.m_RetiredProcessors.back().second.get();
        thread releaser([worker]{ this_thread::sleep_for(chrono::milliseconds(30)); worker->Release(); });
        const auto start=Clock::now();
        const bool retired=ctx.WaitForProcessorRetirement(monitor,2000);
        const auto elapsed=MillisSince(start);
        releaser.join();
        Require(retired,"wait did not recover after worker exit");
        Require(elapsed<400,"wait slept to its deadline instead of reaping between slices");
        Require(ctx.m_RetiredProcessors.empty() && ctx.RetiringCount(monitor)==0,"exited worker was not reaped");
    });
    test("reap_skips_busy_workers_and_reaps_exited_ones",[]{
        for(bool releaseBack:{true,false}) {
            IndirectDeviceContext ctx;
            RetiredReleaser releaser{ctx};
            const auto first=ctx.Seed(0,true);const auto second=ctx.Seed(1,true);
            ctx.UnassignSwapChain(first);ctx.UnassignSwapChain(second);
            Require(ctx.m_RetiredProcessors.size()==2,"setup did not retire both workers");
            const auto released=releaseBack?second:first;
            const auto busy=releaseBack?first:second;
            ctx.m_RetiredProcessors[releaseBack?1:0].second->Release();
            const auto start=Clock::now();
            ctx.ReapRetiredProcessors(300);
            const auto elapsed=MillisSince(start);
            // The exited worker is joined wherever it sits in the list; the
            // gated one is kept and the pass ends at its budget.
            Require(ctx.RetiringCount(released)==0,"exited worker was not reaped");
            Require(ctx.RetiringCount(busy)==1 && ctx.m_RetiredProcessors.size()==1,"busy worker was not kept");
            Require(elapsed>=250 && elapsed<2000,"reap did not wait out its budget for the busy worker");
        }
    });
    test("cursor_event_stays_open_while_previous_worker_retires",[]{
        IndirectDeviceContext ctx;
        RetiredReleaser releaser{ctx};
        const auto monitor=ctx.Seed(0,true);
        Event cursorEvent;cursorEvent.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        const HANDLE borrowed=cursorEvent.Detach();
        ctx.m_MouseEvents[monitor]=borrowed;
        ctx.UnassignSwapChain(monitor);
        Require(!ctx.ReleaseCursorEventLocked(monitor,false),"released the event while the previous worker was retiring");
        Require(ctx.m_MouseEvents.count(monitor)==1 && ctx.m_MouseEvents.at(monitor)==borrowed,"event entry was dropped");
        Require(WaitForSingleObject(borrowed,0)==WAIT_TIMEOUT,"event handle was closed");
        Require(ctx.ReleaseCursorEventLocked(monitor,true),"did not release the event after retirement");
        Require(ctx.m_MouseEvents.empty(),"event entry survived retirement");
        Require(WaitForSingleObject(borrowed,0)==WAIT_FAILED,"event handle was not closed");
    });
    test("service_cursor_polls_on_signalled_event",[]{
        Event cursorEvent;cursorEvent.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        SwapChainProcessor processor(false);processor.m_CursorExporter=make_unique<CursorExporter>(cursorEvent.Get());
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==0,"polled without a signal");
        SetEvent(cursorEvent.Get());
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==1,"signalled event was not drained");
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==1,"polled again without a signal after success");
    });
    test("service_cursor_retries_failed_query_on_cadence",[]{
        Event cursorEvent;cursorEvent.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        SwapChainProcessor processor(false);processor.m_CursorExporter=make_unique<CursorExporter>(cursorEvent.Get());
        processor.m_CursorExporter->results={E_FAIL,E_FAIL,S_OK};
        SetEvent(cursorEvent.Get());
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==1 && FAILED(processor.m_LastCursorQueryStatus),"failed query was not recorded");
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==1,"retried before the cadence elapsed");
        this_thread::sleep_for(chrono::milliseconds(CursorFallbackPollMs+15));
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==2,"failed query was not retried on the frame path");
        this_thread::sleep_for(chrono::milliseconds(CursorFallbackPollMs+15));
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==3 && SUCCEEDED(processor.m_LastCursorQueryStatus),"retry did not recover");
        this_thread::sleep_for(chrono::milliseconds(CursorFallbackPollMs+15));
        processor.ServiceCursor();
        Require(processor.m_CursorExporter->polls==3,"kept polling after recovery without a signal");
    });
    test("retirement_counts_are_per_monitor",[]{
        IndirectDeviceContext ctx;
        RetiredReleaser releaser{ctx};
        const auto a=ctx.Seed(0,true);const auto b=ctx.Seed(1,true);
        ctx.UnassignSwapChain(a);ctx.UnassignSwapChain(b);
        Require(ctx.RetiringCount(a)==1 && ctx.RetiringCount(b)==1,"counts not tracked per monitor");
        ctx.m_RetiredProcessors.back().second->Release();
        Require(ctx.WaitForProcessorRetirement(b,2000),"wait for b failed");
        Require(ctx.RetiringCount(b)==0 && ctx.RetiringCount(a)==1,"finishing b disturbed a");
        Require(!ctx.WaitForProcessorRetirement(a,0),"a reported complete while gated");
    });
    test("unassign_all_detaches_then_joins_outside_lock",[]{
        IndirectDeviceContext ctx;
        ctx.Seed(0,false);ctx.Seed(1,false);const auto gated=ctx.Seed(2,true);
        auto* worker=ctx.m_ProcessingThreads[gated].get();
        bool lockWasFree=false;
        thread releaser([&,worker]{ this_thread::sleep_for(chrono::milliseconds(30)); lockWasFree=ctx.MonitorLockIsFree(); worker->Release(); });
        const auto start=Clock::now();ctx.UnassignAllSwapChains();const auto elapsed=MillisSince(start);
        releaser.join();
        Require(ctx.m_ProcessingThreads.empty(),"processors still attached");
        Require(ctx.m_RetiredProcessors.empty() && ctx.RetiringCount(gated)==0,"unbounded join left workers behind");
        Require(elapsed>=25 && lockWasFree,"unassign_all held m_monitorsMutex while joining");
    });
    test("stop_is_bounded_then_succeeds_after_release",[]{
        SwapChainProcessor processor(true);processor.Start();
        Require(!processor.Stop(20),"stop succeeded while worker gated");
        Require(!processor.Exited(),"worker exited without its gate");
        processor.Release();
        Require(processor.Stop(2000) && processor.Exited(),"stop missed the released worker");
    });
    test("stop_is_idempotent_after_exit",[]{
        SwapChainProcessor processor(false);processor.Start();
        Require(processor.Stop(2000),"first stop failed");
        Require(processor.Stop(0) && processor.Stop(0),"repeated stops after exit failed");
    });
    test("destructor_joins_gated_worker",[]{
        auto* processor=new SwapChainProcessor(true);processor->Start();
        thread releaser([processor]{ this_thread::sleep_for(chrono::milliseconds(30)); processor->Release(); });
        const auto start=Clock::now();delete processor;const auto elapsed=MillisSince(start);
        releaser.join();
        Require(elapsed>=25,"destructor returned before the worker exited");
    });
    cout<<"RESULT passed="<<passed<<" failed="<<failed<<'\n';
    return failed?1:0;
}
