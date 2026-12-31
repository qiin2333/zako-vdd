#pragma once

#include <windows.h>
#include <wrl/wrappers/corewrappers.h>
#include <atomic>

namespace vdd
{
// One assignment, one worker. The containing processor must Join before
// destroying anything the worker uses. A stopped frame loop is not a join.
class SwapChainSession
{
	using Event = Microsoft::WRL::Wrappers::Event;
	using Thread = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits>;
	Event m_frame;
	Event m_stop;
	Event m_loopStopped;
	Thread m_thread;
	enum class Phase { Initializing, Processing, Cancelled, Stopped };
	std::atomic<Phase> m_phase{Phase::Initializing};

public:
	bool Prepare(HANDLE frame)
	{
		HANDLE copy = nullptr;
		if (!frame || m_frame.Get() ||
		    !DuplicateHandle(GetCurrentProcess(), frame, GetCurrentProcess(), &copy, SYNCHRONIZE, FALSE, 0))
			return false;
		m_frame.Attach(copy);
		m_stop.Attach(CreateEventW(nullptr, TRUE, FALSE, nullptr));
		m_loopStopped.Attach(CreateEventW(nullptr, TRUE, FALSE, nullptr));
		return m_stop.Get() && m_loopStopped.Get();
	}

	bool Start(LPTHREAD_START_ROUTINE run, void* context)
	{
		if (!m_stop.Get() || !m_loopStopped.Get() || m_thread.Get())
			return false;
		m_thread.Attach(CreateThread(nullptr, 0, run, context, 0, nullptr));
		return m_thread.Get() != nullptr;
	}

	HANDLE FrameEvent() const { return m_frame.Get(); }
	HANDLE StopEvent() const { return m_stop.Get(); }
	bool Cancelled() const { return WaitForSingleObject(StopEvent(), 0) != WAIT_TIMEOUT; }
	bool Processing() const { return m_phase.load() == Phase::Processing && !Cancelled(); }

	// Admission and cancellation race on this transition. If cancellation
	// wins during D3D setup the worker cannot subsequently bind to IddCx.
	bool BeginProcessing()
	{
		Phase expected = Phase::Initializing;
		return m_phase.compare_exchange_strong(expected, Phase::Processing) && !Cancelled();
	}

	void EndProcessing()
	{
		m_phase.store(Phase::Stopped);
		SetEvent(m_loopStopped.Get());
	}

	void RequestStop()
	{
		if (m_stop.Get())
			SetEvent(StopEvent());
		Phase expected = Phase::Initializing;
		m_phase.compare_exchange_strong(expected, Phase::Cancelled);
	}

	void StopForUnassign(DWORD budget)
	{
		RequestStop();
		if (m_phase.load() == Phase::Processing)
			WaitForSingleObject(m_loopStopped.Get(), budget);
	}

	bool Join(DWORD budget) const
	{
		return !m_thread.Get() || WaitForSingleObject(m_thread.Get(), budget) == WAIT_OBJECT_0;
	}
};
}
