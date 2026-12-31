#pragma once

#include <atomic>
#include "vdd_control_ioctl.h"

namespace vdd
{
// On affected systems DWM and DXGI retain handles in the UMDF host after
// IddCx releases a chain. Those handles are not owned by the driver. Only
// request a fresh host at a natural idle boundary, never by closing them.
class IdleRestart
{
	// Each observed mode switch retained one swap-chain and three sync
	// handles. Require both churn and sustained growth, not just uptime.
	static constexpr DWORD MinAssignments = 64;
	static constexpr DWORD MinGrowth = 192;
	static constexpr ULONGLONG ReservationMs = 5000;
	DWORD m_baseline = 0;
	DWORD m_assignments = 0;
	DWORD m_owner = 0;
	std::atomic<ULONGLONG> m_until{0};

public:
	// The monitor lock serializes assignments and reservations. Only the
	// command admission check needs to read the deadline without that lock.
	void Assigned()
	{
		DWORD handles = 0;
		if (!m_baseline && !GetProcessHandleCount(GetCurrentProcess(), &handles))
			return;
		Record(handles);
	}

	void Record(DWORD handles)
	{
		if (!m_baseline)
			m_baseline = handles;
		if (m_assignments != MAXDWORD)
			++m_assignments;
	}

	bool Reserved(ULONGLONG now = GetTickCount64()) const
	{
		return now < m_until.load();
	}

	bool Reserve(DWORD pid, DWORD handles, ULONGLONG now, VDD_IDLE_RESTART& result)
	{
		if (!pid || Reserved(now) || !m_baseline || m_assignments < MinAssignments ||
		    handles < m_baseline || handles - m_baseline < MinGrowth)
			return false;

		result = {sizeof(result), VDD_IDLE_RESTART_VERSION, m_assignments, handles - m_baseline, now + ReservationMs};
		m_owner = pid;
		m_until.store(result.DeadlineTick);
		// Even if the controller dies or PnP fails, do not retry on every
		// disconnect. A healthy host will never reach the growth threshold.
		m_assignments = 0;
		return true;
	}

	bool Cancel(DWORD pid)
	{
		if (!pid || pid != m_owner)
			return false;
		m_owner = 0;
		m_until.store(0);
		return true;
	}
};
}
