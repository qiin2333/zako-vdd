// Executes the production swap-chain retirement and stop bodies against real
// threads and events, with worker exit under test control.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#include "../../Common/Include/IdleRestart.h"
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

#include <avrt.h>
#include "../../Common/Include/SharedMetadataChannel.h"
static thread_local bool failThread=false;
#define CreateThread(...) (failThread ? nullptr : ::CreateThread(__VA_ARGS__))
#include "../../Common/Include/SwapChainSession.h"
#undef CreateThread

using namespace std;
using IDDCX_MONITOR = void*;
#include "../../Common/Include/MonitorCallbackQueue.h"
using IDDCX_SWAPCHAIN = void*;
using Microsoft::WRL::Wrappers::Event;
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

#include "../../Common/Include/vdd_control_ioctl.h"
#include "flags.inc"
static atomic<bool> legacyNamedFrameChannel{false};

// Use real NT handles in the current process. Simulate a session switch
// between the exporter's last successful copy and the controller's recheck.
class SharedFrameExporter {
public:
    static constexpr UINT SharedFrameSlotCount=3;
    static VDD_FRAME_CHANNEL_CAPS FrameChannelCaps();
    static void CloseFrameChannelResponseHandles(HANDLE,VDD_FRAME_CHANNEL_OPEN_RESPONSE&);
    function<void()> afterCopy;
    NTSTATUS OpenFrameChannel(const VDD_FRAME_CHANNEL_OPEN_REQUEST&,HANDLE,VDD_FRAME_CHANNEL_OPEN_RESPONSE&);
};
#include "handles.inc"
#include "caps.inc"
NTSTATUS SharedFrameExporter::OpenFrameChannel(const VDD_FRAME_CHANNEL_OPEN_REQUEST&,HANDLE target,
                                                VDD_FRAME_CHANNEL_OPEN_RESPONSE& response) {
    Event event(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(!DuplicateHandleToTarget(target,event.Get(),SYNCHRONIZE,response.FrameReadyEventHandle))
        return STATUS_ACCESS_DENIED;
    if(afterCopy) afterCopy();
    return STATUS_SUCCESS;
}

#include "hdr_settings.inc"
static mutex s_HdrSettingsMutex;
static map<IDDCX_MONITOR,MonitorHdrSettings> s_MonitorHdrSettingsMap;

// Execute the production launch, cancellation and WDF ownership paths.
// Gates model a slow D3D init, an in-flight frame, and slow WDF cleanup.
struct WorkerObject {
    int references=0,deletes=0;
    Event deleting{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
    Event cleanup{CreateEventW(nullptr,TRUE,TRUE,nullptr)};
};
using WDFOBJECT=WorkerObject*;
static void WdfObjectReferenceWithTag(WDFOBJECT object,void*) { ++object->references; }
static void WdfObjectDereferenceWithTag(WDFOBJECT object,void*) { --object->references; }
static void WdfObjectDelete(WDFOBJECT object) {
    ++object->deletes;
    SetEvent(object->deleting.Get());
    WaitForSingleObject(object->cleanup.Get(),5000);
}
struct TestDevice {
    Event entered{CreateEventW(nullptr,TRUE,FALSE,nullptr)},ready{CreateEventW(nullptr,TRUE,TRUE,nullptr)};
    HRESULT result=S_OK;
    HRESULT Init() {
        SetEvent(entered.Get());
        WaitForSingleObject(ready.Get(),5000);
        return result;
    }
};
class SwapChainProcessor {
public:
    explicit SwapChainProcessor(bool gated) : m_hExitGate(CreateEventW(nullptr,TRUE,gated?FALSE:TRUE,nullptr)) {}
    WorkerObject chain;
    WorkerObject* m_hSwapChain=&chain;
    unique_ptr<TestDevice> m_Device=make_unique<TestDevice>();
    Event bound{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
    vdd::SwapChainSession m_Session;
    bool failEvent=false;
    bool Prepare(HANDLE frame) { return m_Session.Prepare(failEvent ? nullptr : frame); }
    HANDLE StopEvent() const { return m_Session.StopEvent(); }
    void RequestStop() { m_Session.RequestStop(); }
    void StopForUnassign(DWORD ms) { m_Session.StopForUnassign(ms); }
    bool Start();
    void StartTestWorker() {
        Event frame(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        if(!Prepare(frame.Get()) || !Start() || WaitForSingleObject(bound.Get(),2000)!=WAIT_OBJECT_0)
            throw runtime_error("failed to start test worker");
    }
    friend class IndirectDeviceContext;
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
    void Release() { SetEvent(m_hExitGate.Get()); }
    bool WaitForExit(DWORD ms) const { return m_Session.Join(ms); }
    bool Exited() const { return WaitForExit(0); }
private:
    static DWORD CALLBACK RunThread(LPVOID);
    void ReleaseResources() {}
    void RunCore() {
        SetEvent(bound.Get());
        if(WaitForSingleObject(StopEvent(),INFINITE)==WAIT_OBJECT_0)
            WaitForSingleObject(m_hExitGate.Get(),INFINITE);
    }
    Event m_hExitGate;
public:
    unsigned int m_MonitorIndex = 0;
    unsigned int MonitorIndex() const { return m_MonitorIndex; }
    shared_ptr<SharedFrameExporter> exporter=make_shared<SharedFrameExporter>();
    shared_ptr<SharedFrameExporter> ActiveExporter() const {
        return m_Session.Processing() ? exporter : nullptr;
    }
    unique_ptr<CursorExporter> m_CursorExporter;
    HRESULT m_LastCursorQueryStatus = S_OK;
    ULONGLONG m_LastCursorPollTick = 0;
};
#include "start.inc"
#include "worker.inc"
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
    DWORD AssignJoinTimeoutMs = 20; // Success cases override only the callback deadline.
    static constexpr DWORD DestroyJoinTimeoutMs = 60;
    static constexpr DWORD RetirementReapSliceMs = 5;
    void* m_Adapter=nullptr;
    #include "params.inc"
    map<unsigned,MonitorCreationParams> m_MonitorCreationParams;
    map<unsigned,int> m_MonitorDescriptionModes,m_PendingMonitorModeRecreation;
    // Signalled by the test-only checkpoint in the extracted lock loop.
    Event callbackBlocked{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
    #include "registration.inc"
    #include "idle.inc"
    function<bool(unsigned,IDDCX_MONITOR)> onDeparture;
    vector<unsigned> started;
    bool DestroyMonitor(unsigned index);
    bool DestroyAllMonitors();
    unique_ptr<SwapChainProcessor> nextWorker;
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
    NTSTATUS OpenFrameChannel(const VDD_FRAME_CHANNEL_OPEN_REQUEST&,HANDLE,VDD_FRAME_CHANNEL_OPEN_RESPONSE&);
    void UnassignSwapChain(IDDCX_MONITOR Monitor,UINT64 generation=1);
    void UnassignAllSwapChains();
    void ApplyHdrLocked(IDDCX_MONITOR monitor,UINT64 generation);
    bool DrainMonitorCallbacks();
    vdd::MonitorCallbackQueue m_callbacks{this, [](void* owner) {
        return static_cast<IndirectDeviceContext*>(owner)->DrainMonitorCallbacks();
    }};
    unique_ptr<SwapChainProcessor> DetachProcessorLocked(IDDCX_MONITOR Monitor);
    bool RetireProcessor(unique_ptr<SwapChainProcessor> processor,IDDCX_MONITOR Monitor,DWORD timeoutMs);
    void FinishProcessorRetirement(IDDCX_MONITOR Monitor);
    bool WaitForProcessorRetirement(IDDCX_MONITOR Monitor,DWORD timeoutMs);
    void ReapRetiredProcessors(DWORD timeoutMs);
    bool ReleaseCursorEventLocked(IDDCX_MONITOR Monitor,bool previousWorkerRetired);

    IDDCX_MONITOR Seed(unsigned index,bool gated) {
        const auto monitor=reinterpret_cast<IDDCX_MONITOR>(static_cast<uintptr_t>(0x1000+index));
        m_Monitors[index]={monitor,1,true};
        if(!m_callbacks.Register(monitor,1)) throw runtime_error("registration failed");
        auto processor=make_unique<SwapChainProcessor>(gated);
        processor->StartTestWorker();
        m_callbacks.SetWorker(monitor,processor->StopEvent());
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
bool IndirectDeviceContext::DepartMonitor(unsigned index,IDDCX_MONITOR monitor) {
    return onDeparture ? onDeparture(index,monitor) : true;
}
void IndirectDeviceContext::CleanupDepartedMonitorLocked(unsigned,IDDCX_MONITOR) {}
bool IndirectDeviceContext::StartSwapChainLocked(unsigned index,UINT64 generation,IDDCX_MONITOR monitor,IDDCX_SWAPCHAIN,LUID,HANDLE) {
    Event frame(CreateEventW(nullptr,FALSE,FALSE,nullptr));
    if(nextWorker && !StartProcessorLocked(monitor,generation,frame.Get(),std::move(nextWorker))) return false;
    started.push_back(index);
    return true;
}
#include "prepare.inc"
#include "batch.inc"
#include "arrival.inc"
#include "destroy.inc"
#include "assign.inc"
#include "hdr.inc"
struct IDARG_IN_MONITOR_SET_DEFAULT_HDR_METADATA {};
NTSTATUS
#include "hdr_callback.inc"
#include "retirement.inc"
#include "open.inc"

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

template<class Check>
static bool Eventually(Check check) {
    const auto end=Clock::now()+chrono::seconds(3);
    do {
        if(check()) return true;
        this_thread::sleep_for(chrono::milliseconds(5));
    } while(Clock::now()<end);
    return false;
}

int main() {
    int passed=0,failed=0;
    cout<<unitbuf;
    auto test=[&](const char* name,auto body) {
        try {body();++passed;cout<<"PASS "<<name<<'\n';}
        catch(const exception& ex) {++failed;cout<<"FAIL "<<name<<": "<<ex.what()<<'\n';}
    };
    constexpr auto abandon=STATUS_GRAPHICS_INDIRECT_DISPLAY_ABANDON_SWAPCHAIN;
    test("legacy_caps_do_not_claim_sealed_or_unnamed",[]{
        const auto normal=SharedFrameExporter::FrameChannelCaps();
        legacyNamedFrameChannel=true;
        const auto legacy=SharedFrameExporter::FrameChannelCaps();
        legacyNamedFrameChannel=false;
        Require(normal.Flags==FrameChannelFlags && normal.MaxSharedSlots==3 && normal.MetadataSize==128,"default ABI changed");
        Require(legacy.Flags==VDD_FRAME_CHANNEL_FLAG_STRICT_DACL,"named channel advertised as sealed");
    });
    test("open_rolls_back_if_unassigned_during_handle_copy",[]{
        IndirectDeviceContext ctx;
        const auto h=ctx.Seed(0,false);
        VDD_FRAME_CHANNEL_OPEN_RESPONSE response{};
        const auto target=GetCurrentProcess();
        Require(ctx.OpenFrameChannel({},target,response)==STATUS_SUCCESS && response.FrameReadyEventHandle,"open failed");
        SharedFrameExporter::CloseFrameChannelResponseHandles(target,response);
        bool unlocked=false;
        ctx.m_ProcessingThreads.at(h)->exporter->afterCopy=[&]{
            thread probe([&]{unlocked=ctx.MonitorLockIsFree();});
            probe.join();
            ctx.UnassignSwapChain(h);
        };
        Require(ctx.OpenFrameChannel({},target,response)==STATUS_DEVICE_NOT_READY,"published stale response");
        Require(unlocked && !response.FrameReadyEventHandle,"held monitor lock or failed to roll back");
        Require(ctx.WaitForProcessorRetirement(h,2000),"retirement blocked by open");
    });
    test("restart_requires_both_churn_and_handle_growth",[]{
        vdd::IdleRestart idle;
        VDD_IDLE_RESTART result{};
        for(int i=0;i<63;i++) idle.Record(400);
        Require(!idle.Reserve(1,1000,100,result),"too few assignments");
        idle.Record(1000);
        Require(!idle.Reserve(1,300,100,result),"count underflow");
        Require(!idle.Reserve(1,591,100,result),"insufficient growth");
        Require(!idle.Reserve(0,592,100,result),"missing owner");
        Require(idle.Reserve(1,592,100,result),"eligible reservation denied");
        Require(result.Assignments==64 && result.HandleGrowth==192 && result.DeadlineTick==5100,"incorrect evidence");
        Require(idle.Reserved(5099) && !idle.Reserved(5100),"crashed caller blocked future creates");
        Require(!idle.Reserve(1,600,5200,result),"immediate retry after expiry");
    });
    test("restart_reservation_has_a_single_owner",[]{
        vdd::IdleRestart idle;
        VDD_IDLE_RESTART result{};
        for(int i=0;i<64;i++) idle.Record(400);
        Require(idle.Reserve(7,700,100,result),"reservation lost");
        Require(!idle.Cancel(8) && idle.Reserved(200),"another caller cancelled the reservation");
        Require(idle.Cancel(7) && !idle.Reserved(200),"PnP failure blocked reconnect");
    });
    test("restart_rejects_monitor_and_retiring_worker",[]{
        IndirectDeviceContext ctx;
        VDD_IDLE_RESTART result{};
        // Add real process handles so the pressure test would otherwise pass.
        DWORD initial=0;
        Require(GetProcessHandleCount(GetCurrentProcess(),&initial)!=FALSE,"cannot query process");
        for(int i=0;i<64;i++) ctx.m_IdleRestart.Record(initial);
        vector<Event> handles(220);
        for(auto& h:handles) h.Attach(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        IDARG_IN_MONITORCREATE request;
        const auto h=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        Require(h && !ctx.RequestIdleRestart(1,&result),"granted with monitor present");
        ctx.m_Monitors.clear();
        ctx.m_RetiringProcessors[h]=1;
        Require(!ctx.RequestIdleRestart(1,&result),"granted while worker retiring");
        ctx.m_RetiringProcessors.clear();
        Require(ctx.RequestIdleRestart(1,&result) && ctx.IdleRestartReserved(),"idle reservation missing");
        Require(ctx.RequestIdleRestart(1,nullptr) && !ctx.IdleRestartReserved(),"could not cancel");
    });
    test("frame_event_is_owned_and_stop_is_sticky",[]{
        vdd::SwapChainSession session;
        Event frame(CreateEventW(nullptr,TRUE,TRUE,nullptr));
        Require(!session.Prepare(nullptr) && session.Prepare(frame.Get()),"frame event preparation failed");
        frame.Close();
        Require(WaitForSingleObject(session.FrameEvent(),0)==WAIT_OBJECT_0,"frame event was borrowed");
        Require(!SetEvent(session.FrameEvent()) && GetLastError()==ERROR_ACCESS_DENIED,"copy has write access");
        session.RequestStop();
        Require(session.Cancelled() && session.Cancelled() && !session.BeginProcessing(),"stop was consumed");
    });
    test("unassign_during_device_init_cannot_bind_late",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE req;
        auto h=ctx.CreateAndArriveMonitorLocked(0,req,{1});
        ctx.nextWorker=make_unique<SwapChainProcessor>(false);
        auto* worker=ctx.nextWorker.get();
        auto& device=*worker->m_Device;
        ResetEvent(device.ready.Get());
        const auto gen=req.context.monitorGeneration;
        Require(ctx.Assign(h,gen)==STATUS_SUCCESS,"async assignment failed");
        Require(WaitForSingleObject(device.entered.Get(),2000)==WAIT_OBJECT_0,"init did not run");
        ctx.UnassignSwapChain(h,gen);
        Require(ctx.RetiringCount(h)==1 && !worker->Exited(),"lost initializing worker");
        SetEvent(device.ready.Get());
        Require(worker->WaitForExit(2000),"worker did not exit");
        Require(WaitForSingleObject(worker->bound.Get(),0)==WAIT_TIMEOUT,"cancelled session entered frame loop");
        Require(worker->chain.deletes==1 && worker->chain.references==0,"bad WDF lifetime");
        Require(ctx.WaitForProcessorRetirement(h,1000),"worker was not reaped");
    });
    test("init_failure_is_interruptible_and_deletes_once",[]{
        SwapChainProcessor worker(false);
        Event frame(CreateEventW(nullptr,FALSE,FALSE,nullptr));
        worker.m_Device->result=E_FAIL;
        Require(worker.Prepare(frame.Get()) && worker.Start(),"worker failed to start");
        Require(WaitForSingleObject(worker.m_Device->entered.Get(),2000)==WAIT_OBJECT_0,"init did not run");
        Require(worker.Stop(2000) && worker.Stop(0),"failed init stranded worker");
        Require(worker.chain.deletes==1 && worker.chain.references==0,"failed init leaked ownership");
        Require(WaitForSingleObject(worker.bound.Get(),0)==WAIT_TIMEOUT,"failed init entered frame loop");
    });
    test("unassign_does_not_join_blocked_wdf_delete",[]{
        SwapChainProcessor worker(false);
        ResetEvent(worker.chain.cleanup.Get());
        worker.StartTestWorker();
        worker.StopForUnassign(2000);
        const bool stopped=WaitForSingleObject(worker.chain.deleting.Get(),1000)==WAIT_OBJECT_0 && !worker.Exited();
        SetEvent(worker.chain.cleanup.Get());
        Require(stopped && worker.WaitForExit(2000),"cleanup confused with quiescence");
        Require(worker.chain.deletes==1 && worker.chain.references==0,"bad cleanup count");
    });
    test("busy_publisher_blocks_replacement_until_exit",[=]{
        IndirectDeviceContext ctx;
        auto h=ctx.Seed(0,true);
        RetiredReleaser releaser{ctx};
        auto* previous=ctx.m_ProcessingThreads.at(h).get();
        Require(ctx.Assign(h,1)==abandon && ctx.started.empty(),"two publishers admitted");
        previous->Release();
        Require(ctx.WaitForProcessorRetirement(h,1000),"old publisher did not exit");
        Require(ctx.Assign(h,1)==STATUS_SUCCESS,"retry was rejected");
    });
    test("metadata_creation_rolls_back_and_retries",[]{
        const auto name=L"Local\\ZakoTest_"+to_wstring(GetCurrentProcessId());
        const auto ready=name+L"_ready";
        constexpr auto acl=L"D:(A;;GA;;;WD)";
        vdd::SharedMetadataChannel<DWORD> channel;
        auto open=[&]{return channel.Open(name.c_str(),ready.c_str(),acl,acl,131072);};
        auto empty=[&]{return !channel.View() && !channel.Ready() && !channel.Mapping();};
        Require(channel.Open(nullptr,nullptr,L"invalid",acl).failure && empty(),"SDDL failure not rolled back");
        Event conflict(CreateEventW(nullptr,FALSE,FALSE,name.c_str()));
        Require(open().failure && empty(),"mapping name conflict not rolled back");
        conflict.Close();
        Event undersized(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,4096,name.c_str()));
        const auto result=open();
        Require(result.failure && string(result.failure)=="MapViewOfFile" && empty(),"view failure retained mapping");
        undersized.Close();
        Event wrongType(CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,4096,ready.c_str()));
        Require(open().failure && empty(),"event failure retained mapping");
        wrongType.Close();
        Require(!open().failure && channel.View(),"retry failed");
        *channel.View()=42;
        vdd::SharedMetadataChannel<DWORD> reconnect;
        auto reopened=reconnect.Open(name.c_str(),ready.c_str(),acl,acl,131072);
        Require(!reopened.failure && reopened.existing && *reconnect.View()==42,"reopen cleared payload");
        Require(channel.Notify() && WaitForSingleObject(reconnect.Ready(),0)==WAIT_OBJECT_0 &&
                WaitForSingleObject(reconnect.Ready(),0)==WAIT_TIMEOUT,"event is not auto-reset");
    });
    test("metadata_repeated_unnamed_channels_release_handles",[]{
        constexpr auto acl=L"D:(A;;GA;;;WD)";
        DWORD before=0,after=0;
        Require(GetProcessHandleCount(GetCurrentProcess(),&before)!=FALSE,"no handle count");
        for(int i=0;i<100;++i) {
            vdd::SharedMetadataChannel<DWORD> channel;
            const auto result=channel.Open(nullptr,nullptr,acl,acl);
            Require(!result.failure && !result.existing,"failed to open unnamed channel");
            channel.Reset();
            Require(!channel.View() && !channel.Mapping() && !channel.Ready(),"reset leaked handles");
        }
        Require(GetProcessHandleCount(GetCurrentProcess(),&after) && after<=before,"handle count grew");
    });
    test("worker_start_failure_leaves_swapchain_with_iddcx",[=]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE req;
        const auto h=ctx.CreateAndArriveMonitorLocked(0,req,{1});
        const auto generation=req.context.monitorGeneration;
        for(bool failEvent:{true,false}) {
            ctx.nextWorker=make_unique<SwapChainProcessor>(false);
            ctx.nextWorker->failEvent=failEvent;
            WorkerObject chain;
            ctx.nextWorker->m_hSwapChain=&chain;
            failThread=!failEvent;
            const auto status=ctx.Assign(h,generation);
            failThread=false;
            Require(chain.references==0 && chain.deletes==0,"failed start transferred ownership");
            Require(status==abandon,"driver accepted a swap chain without a worker");
            Require(ctx.m_ProcessingThreads.empty() && !ctx.m_callbacks.HasWorker(h),"partial worker published");
        }
        ctx.nextWorker=make_unique<SwapChainProcessor>(false);
        Require(ctx.Assign(h,generation)==STATUS_SUCCESS,"retry did not start");
        Require(ctx.DestroyMonitor(0) && !ctx.m_callbacks.HasWorker(h),"worker event survived detachment");
    });
    test("blocked_callbacks_have_a_deadline_and_only_stop_their_generation",[=]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE req;
        const auto h=ctx.CreateAndArriveMonitorLocked(0,req,{1});
        const auto generation=req.context.monitorGeneration;
        ctx.nextWorker=make_unique<SwapChainProcessor>(false);
        Require(ctx.Assign(h,generation)==STATUS_SUCCESS,"worker did not start");
        auto* worker=ctx.m_ProcessingThreads.at(h).get();
        Event done{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
        Require(done.Get()!=nullptr,"event creation failed");
        unique_lock lock(ctx.m_monitorsMutex);
        NTSTATUS status=STATUS_SUCCESS;
        bool premature=false;
        thread callback([&]{
            status=ctx.Assign(h,generation);
            ctx.UnassignSwapChain(h,generation+1);
            premature=worker->Exited();
            ctx.UnassignSwapChain(h,generation);
            SetEvent(done.Get());
        });
        const auto result=WaitForSingleObject(done.Get(),1500);
        // The processor can disappear as soon as we unlock. Observe exit
        // while the monitor lock still protects our borrowed test pointer.
        const bool exited=result==WAIT_OBJECT_0 && worker->WaitForExit(1000);
        lock.unlock();
        callback.join();
        Require(result==WAIT_OBJECT_0 && status==abandon,"callback waited indefinitely for the lock");
        Require(!premature && exited,"timeout stopped the wrong worker or lost unassign");
        Require(Eventually([&]{
            lock_guard guard(ctx.m_monitorsMutex);
            return ctx.m_ProcessingThreads.empty() && ctx.RetiringCount(h)==0;
        }),"timed-out unassign needed another callback to reap the worker");
        Require(ctx.DestroyMonitor(0),"could not reap stopped worker");
    });
    test("deferred_unassign_reaps_late_exit_without_another_callback",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        auto h=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        const auto gen=request.context.monitorGeneration;
        ctx.nextWorker=make_unique<SwapChainProcessor>(true);
        Require(ctx.Assign(h,gen)==STATUS_SUCCESS,"worker did not start");
        auto* worker=ctx.m_ProcessingThreads.at(h).get();
        // An async session cancelled during init can exit before reaching the gate.
        if(WaitForSingleObject(worker->bound.Get(),2000)!=WAIT_OBJECT_0) {
            worker->Release();
            throw runtime_error("worker never entered the frame loop");
        }
        unique_lock lock(ctx.m_monitorsMutex);
        thread callback([&]{ctx.UnassignSwapChain(h,gen);});
        callback.join();
        const bool revoked=!ctx.m_callbacks.HasWorker(h);
        lock.unlock();
        const bool retired=Eventually([&]{
            lock_guard guard(ctx.m_monitorsMutex);
            return ctx.m_ProcessingThreads.empty() && ctx.RetiringCount(h)==1;
        });
        // The worker cannot exit until this gate opens. Do not access it
        // afterwards; the timer owns the last reference once detached.
        worker->Release();
        Require(revoked && retired,"worker remained active after lock timeout");
        Require(Eventually([&]{return ctx.RetiringCount(h)==0;}),"late exit was never reaped");
    });
    test("shutdown_cancels_pending_monitor_callbacks",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        auto h=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        auto gen=request.context.monitorGeneration;
        unique_lock lock(ctx.m_monitorsMutex);
        thread callback([&]{ctx.UpdateMonitorHdrLuminanceMetadata(h,gen);});
        callback.join();
        ctx.m_callbacks.Shutdown();
        lock.unlock();
        vdd::MonitorCallbackQueue::Pending pending{};
        Require(!ctx.m_callbacks.Take(pending) && !ctx.m_callbacks.Register(h,gen+1),"shutdown left work queued");
    });
    test("hdr_timeout_replays_current_luminance_once",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        auto h=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        const auto generation=request.context.monitorGeneration;
        ctx.nextWorker=make_unique<SwapChainProcessor>(false);
        Require(ctx.Assign(h,generation)==STATUS_SUCCESS,"worker did not start");
        unique_lock lock(ctx.m_monitorsMutex);
        thread callback([&]{
            ctx.UpdateMonitorHdrLuminanceMetadata(h,generation);
            ctx.UpdateMonitorHdrLuminanceMetadata(h,generation);
        });
        callback.join();
        s_MonitorHdrSettingsMap[h]={750.0f,0.01f,340.0f};
        lock.unlock();
        Require(Eventually([&]{
            lock_guard guard(ctx.m_monitorsMutex);
            auto& worker=ctx.m_ProcessingThreads.at(h);
            return worker->hdrUpdates==1 &&
                   worker->published.maxNits==750.0f && worker->published.maxFALL==340.0f;
        }),"lost HDR update or replayed stale settings");
        s_MonitorHdrSettingsMap.erase(h);
    });
    test("deferred_hdr_cannot_cross_handle_reuse",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        auto h=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        const auto old=request.context.monitorGeneration;
        unique_lock lock(ctx.m_monitorsMutex);
        thread callback([&]{ctx.UpdateMonitorHdrLuminanceMetadata(h,old);});
        callback.join();
        Require(ctx.DestroyMonitor(0),"old monitor survived");
        Require(ctx.CreateAndArriveMonitorLocked(0,request,{2})==h,"handle was not reused");
        const auto current=request.context.monitorGeneration;
        ctx.nextWorker=make_unique<SwapChainProcessor>(false);
        Require(ctx.Assign(h,current)==STATUS_SUCCESS,"replacement failed");
        s_MonitorHdrSettingsMap[h]={800.0f,0.02f,420.0f};
        ctx.m_callbacks.Defer(h,old,vdd::MonitorCallbackQueue::Notification::Hdr);
        vdd::MonitorCallbackQueue::Pending pending{};
        Require(!ctx.m_callbacks.Take(pending),"stale notification queued for reused handle");
        Require(ctx.m_ProcessingThreads.at(h)->hdrUpdates==0,"replacement received old HDR");
        s_MonitorHdrSettingsMap.erase(h);
    });
    test("deferred_unassign_is_scoped_to_one_worker",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE request;
        auto h=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        const auto gen=request.context.monitorGeneration;
        ctx.nextWorker=make_unique<SwapChainProcessor>(false);
        Require(ctx.Assign(h,gen)==STATUS_SUCCESS,"first worker failed");
        unique_lock lock(ctx.m_monitorsMutex);
        thread callback([&]{ctx.UnassignSwapChain(h,gen);});
        callback.join();
        Require(ctx.RetireProcessor(ctx.DetachProcessorLocked(h),h,1000),"old worker not stopped");
        ctx.nextWorker=make_unique<SwapChainProcessor>(false);
        Require(ctx.Assign(h,gen)==STATUS_SUCCESS,"replacement failed");
        vdd::MonitorCallbackQueue::Pending pending{};
        Require(!ctx.m_callbacks.Take(pending) && ctx.m_callbacks.HasWorker(h),"old stop survived worker replacement");
    });
    test("batch_removal_does_not_block_other_monitor_callbacks",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE requests[16]{};
        for(unsigned i=0;i<16;++i)
            Require(ctx.CreateAndArriveMonitorLocked(i,requests[i],{1})!=nullptr,"arrival failed");
        Event first{CreateEventW(nullptr,TRUE,FALSE,nullptr)},finished{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
        Require(first.Get() && finished.Get(),"event creation failed");
        bool completed=false;
        NTSTATUS status=STATUS_UNSUCCESSFUL;
        ctx.onDeparture=[&](unsigned index,IDDCX_MONITOR){
            if(index==0) {
                SetEvent(first.Get());
                completed=WaitForSingleObject(finished.Get(),1500)==WAIT_OBJECT_0;
            }
            return true;
        };
        thread callback([&]{
            if(WaitForSingleObject(first.Get(),2000)==WAIT_OBJECT_0)
                status=ctx.Assign(&requests[15],requests[15].context.monitorGeneration);
            SetEvent(finished.Get());
        });
        const bool destroyed=ctx.DestroyAllMonitors();
        callback.join();
        Require(completed && status==STATUS_SUCCESS,"last monitor could not run while first was departing");
        Require(destroyed && ctx.m_Monitors.empty(),"batch did not finish");
    });
    test("failed_departure_must_be_retried_before_reusing_a_connector",[]{
        IndirectDeviceContext ctx;
        IDARG_IN_MONITORCREATE req;
        auto h=ctx.CreateAndArriveMonitorLocked(0,req,{1});
        auto& original=ctx.m_MonitorCreationParams[0];
        original.hasClientGuid=true;
        original.clientGuid.Data1=1;
        original.maxNits=600;
        auto client=original;
        bool reuse=false;
        Require(ctx.PrepareMonitorLocked(0,client,reuse) && reuse,"same client was not reused");
        int attempts=0;
        ctx.onDeparture=[&](unsigned,IDDCX_MONITOR){++attempts;return false;};
        Require(!ctx.DestroyAllMonitors(),"failed batch reported success");
        Require(!ctx.PrepareMonitorLocked(0,client,reuse) && !reuse,"failed departure silently reused");
        client.clientGuid.Data1=2;
        Require(!ctx.PrepareMonitorLocked(0,client,reuse) && !reuse,"new client inherited former monitor");
        Require(attempts==3 && ctx.m_Monitors.at(0).handle==h,"lost monitor before successful departure");
        ctx.onDeparture={};
        Require(ctx.PrepareMonitorLocked(0,client,reuse) && !reuse && ctx.m_Monitors.empty(),"retry did not free connector");
    });
    test("hdr_callback_uses_luminance_published_before_creation_unlocks",[]{
        IndirectDeviceContext ctx;
        ctx.AssignJoinTimeoutMs=5000;
        IDARG_IN_MONITORCREATE request;
        unique_lock creation(ctx.m_monitorsMutex);
        const auto handle=ctx.CreateAndArriveMonitorLocked(0,request,{1});
        Require(handle!=nullptr,"arrival failed");
        auto& worker=ctx.m_ProcessingThreads[handle];
        worker=make_unique<SwapChainProcessor>(false);
        worker->StartTestWorker();
        Require(ctx.callbackBlocked.Get()!=nullptr,"event creation failed");
        thread callback([&]{
            VirtualDisplayDriverEvtIddCxMonitorSetDefaultHdrMetadata(handle,nullptr);
        });
        const auto blocked=WaitForSingleObject(ctx.callbackBlocked.Get(),2000);
        {
            lock_guard<mutex> lock(s_HdrSettingsMutex);
            s_MonitorHdrSettingsMap[handle]={650.0f,0.005f,270.0f};
        }
        creation.unlock();
        callback.join();
        const auto configured=s_MonitorHdrSettingsMap.at(handle);
        s_MonitorHdrSettingsMap.clear();
        Require(blocked==WAIT_OBJECT_0,"HDR callback never contended on the creation lock");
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
        ctx.AssignJoinTimeoutMs=5000;
        int handle=0;
        ctx.m_Monitors[0]={&handle,1,true};
        Require(ctx.callbackBlocked.Get()!=nullptr,"event creation failed");
        NTSTATUS status=STATUS_UNSUCCESSFUL;
        unique_lock lock(ctx.m_monitorsMutex);
        thread callback([&]{ status=ctx.Assign(&handle,1); });
        const auto blocked=WaitForSingleObject(ctx.callbackBlocked.Get(),2000);
        lock.unlock();
        callback.join();
        Require(blocked==WAIT_OBJECT_0 && status==STATUS_SUCCESS && ctx.started.size()==1,"transient contention rejected a live monitor");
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
        Event returned{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
        Require(ctx.callbackBlocked.Get() && returned.Get(),"event creation failed");
        NTSTATUS concurrent=STATUS_SUCCESS,inlineResult=STATUS_SUCCESS;
        bool completed=false,drained=false;
        ctx.onDeparture=[&](unsigned,IDDCX_MONITOR monitor){
            drained=ctx.m_ProcessingThreads.empty() && ctx.RetiringCount(monitor)==0;
            inlineResult=ctx.Assign(monitor,1);
            completed=WaitForSingleObject(returned.Get(),2000)==WAIT_OBJECT_0;
            return true;
        };
        // Start a callback before DestroyMonitor marks the monitor departing.
        unique_lock outer(ctx.m_monitorsMutex);
        thread callback([&]{
            concurrent=ctx.Assign(handle,1);
            ctx.UnassignSwapChain(handle,1);
            SetEvent(returned.Get());
        });
        const auto blocked=WaitForSingleObject(ctx.callbackBlocked.Get(),2000);
        const bool destroyed=ctx.DestroyMonitor(0);
        outer.unlock();
        callback.join();
        Require(blocked==WAIT_OBJECT_0,"callback did not wait for the live monitor");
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
    test("ungated_worker_unassign_is_reapable",[]{
        IndirectDeviceContext ctx;const auto monitor=ctx.Seed(0,false);
        ctx.UnassignSwapChain(monitor);
        Require(ctx.m_ProcessingThreads.empty(),"processor still attached");
        Require(ctx.WaitForProcessorRetirement(monitor,1000),"stopped worker could not be reaped");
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
        SwapChainProcessor processor(false);Require(processor.Prepare(cursorEvent.Get()),"prepare failed");
        processor.m_CursorExporter=make_unique<CursorExporter>(cursorEvent.Get());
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
        SwapChainProcessor processor(false);Require(processor.Prepare(cursorEvent.Get()),"prepare failed");
        processor.m_CursorExporter=make_unique<CursorExporter>(cursorEvent.Get());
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
        SwapChainProcessor processor(true);processor.StartTestWorker();
        Require(!processor.Stop(20),"stop succeeded while worker gated");
        Require(!processor.Exited(),"worker exited without its gate");
        processor.Release();
        Require(processor.Stop(2000) && processor.Exited(),"stop missed the released worker");
    });
    test("stop_is_idempotent_after_exit",[]{
        SwapChainProcessor processor(false);processor.StartTestWorker();
        Require(processor.Stop(2000),"first stop failed");
        Require(processor.Stop(0) && processor.Stop(0),"repeated stops after exit failed");
    });
    test("destructor_joins_gated_worker",[]{
        auto* processor=new SwapChainProcessor(true);processor->StartTestWorker();
        thread releaser([processor]{ this_thread::sleep_for(chrono::milliseconds(30)); processor->Release(); });
        const auto start=Clock::now();delete processor;const auto elapsed=MillisSince(start);
        releaser.join();
        Require(elapsed>=25,"destructor returned before the worker exited");
    });
    cout<<"RESULT passed="<<passed<<" failed="<<failed<<'\n';
    return failed?1:0;
}
