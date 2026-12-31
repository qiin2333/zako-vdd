#pragma once

#include <windows.h>
#include <map>
#include <mutex>

namespace vdd
{
// One preallocated timer per device. Timed-out callbacks only set flags.
// Never hold the queue mutex while entering the context or waiting for work.
class MonitorCallbackQueue
{
public:
	struct Pending
	{
		IDDCX_MONITOR monitor;
		UINT64 generation;
		bool hdr;
		bool detach;
	};

	using Drain = bool (*)(void*);
	MonitorCallbackQueue(void* owner, Drain drain) :
		m_owner(owner), m_drain(drain), m_timer(CreateThreadpoolTimer(Run, this, nullptr)) {}
	~MonitorCallbackQueue() { Shutdown(); }

	void Shutdown()
	{
		PTP_TIMER timer;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			timer = m_timer;
			if (!timer)
				return;
			m_timer = nullptr;
			m_entries.clear();
			SetThreadpoolTimer(timer, nullptr, 0, 0);
		}
		WaitForThreadpoolTimerCallbacks(timer, TRUE);
		CloseThreadpoolTimer(timer);
	}

	// Register before arrival so a notification racing arrival can be saved.
	bool Register(IDDCX_MONITOR monitor, UINT64 generation)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_timer && m_entries.emplace(monitor, Entry{generation}).second;
	}

	void Remove(IDDCX_MONITOR monitor, UINT64 generation)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		auto it = m_entries.find(monitor);
		if (it != m_entries.end() && it->second.generation == generation)
			m_entries.erase(it);
	}

	// The event is borrowed until detachment. Replacing a worker cancels
	// its pending detach, even if the monitor generation stays the same.
	void SetWorker(IDDCX_MONITOR monitor, HANDLE stop)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		auto it = m_entries.find(monitor);
		if (it != m_entries.end())
		{
			it->second.stop = stop;
			it->second.detach = false;
		}
	}

	bool HasWorker(IDDCX_MONITOR monitor)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		auto it = m_entries.find(monitor);
		return it != m_entries.end() && it->second.stop && !it->second.detach;
	}

	enum class Notification { Hdr, Unassign };
	void Defer(IDDCX_MONITOR monitor, UINT64 generation, Notification notification)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		auto it = m_entries.find(monitor);
		if (!m_timer || it == m_entries.end() || it->second.generation != generation)
			return;
		auto& entry = it->second;
		if (notification == Notification::Unassign)
		{
			if (!entry.stop)
				return;
			SetEvent(entry.stop);
			entry.detach = true;
		}
		else
			entry.hdr = true;

		if (!m_scheduled)
			ScheduleLocked();
	}

	// Caller holds m_monitorsMutex through both Take and detachment.
	bool Take(Pending& pending)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		for (auto& pair : m_entries)
		{
			auto& entry = pair.second;
			if (!entry.hdr && !entry.detach)
				continue;
			pending = {pair.first, entry.generation, entry.hdr, entry.detach};
			entry.hdr = entry.detach = false;
			return true;
		}
		return false;
	}

private:
	struct Entry
	{
		UINT64 generation;
		HANDLE stop = nullptr;
		bool hdr = false;
		bool detach = false;
	};

	void ScheduleLocked(DWORD delayMs = 20)
	{
		LARGE_INTEGER delay{};
		delay.QuadPart = -static_cast<LONGLONG>(delayMs) * 10000;
		FILETIME due{delay.LowPart, static_cast<DWORD>(delay.HighPart)};
		m_scheduled = true;
		SetThreadpoolTimer(m_timer, &due, 0, 0);
	}

	static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER)
	{
		auto& queue = *static_cast<MonitorCallbackQueue*>(context);
		bool retry = false;
		try
		{
			retry = queue.m_drain(queue.m_owner);
		}
		catch (...)
		{
			// Never unwind through a Windows thread-pool callback.
			retry = true;
		}
		std::lock_guard<std::mutex> lock(queue.m_mutex);
		queue.m_scheduled = false;
		if (!queue.m_timer)
			return;
		// Include notifications arriving between Take and completion.
		for (const auto& pair : queue.m_entries)
			if (pair.second.hdr || pair.second.detach)
			{
				queue.ScheduleLocked();
				return;
			}
		if (retry)
			queue.ScheduleLocked(250); // Only a slow retirement remains.
	}

	void* m_owner;
	Drain m_drain;
	std::mutex m_mutex;
	std::map<IDDCX_MONITOR, Entry> m_entries;
	bool m_scheduled = false;
	PTP_TIMER m_timer;
};
}
