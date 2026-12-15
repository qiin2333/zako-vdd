// Executes the production swap-chain retirement and stop bodies against real
// threads and events, with worker exit under test control.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wrl/wrappers/corewrappers.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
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
    recursive_mutex m_monitorsMutex;
    map<IDDCX_MONITOR,unique_ptr<SwapChainProcessor>> m_ProcessingThreads;
    map<IDDCX_MONITOR,HANDLE> m_MouseEvents;
    vector<pair<IDDCX_MONITOR,unique_ptr<SwapChainProcessor>>> m_RetiredProcessors;
    mutex m_RetirementMutex;
    condition_variable m_RetirementCv;
    map<IDDCX_MONITOR,unsigned int> m_RetiringProcessors;
    void UnassignSwapChain(IDDCX_MONITOR Monitor);
    void UnassignAllSwapChains();
    unique_ptr<SwapChainProcessor> DetachProcessorLocked(IDDCX_MONITOR Monitor);
    bool RetireProcessor(unique_ptr<SwapChainProcessor> processor,IDDCX_MONITOR Monitor,DWORD timeoutMs);
    void FinishProcessorRetirement(IDDCX_MONITOR Monitor);
    bool WaitForProcessorRetirement(IDDCX_MONITOR Monitor,DWORD timeoutMs);
    void ReapRetiredProcessors(DWORD timeoutMs);
    bool ReleaseCursorEventLocked(IDDCX_MONITOR Monitor,bool previousWorkerRetired);

    IDDCX_MONITOR Seed(unsigned index,bool gated) {
        const auto monitor=reinterpret_cast<IDDCX_MONITOR>(static_cast<uintptr_t>(0x1000+index));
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
