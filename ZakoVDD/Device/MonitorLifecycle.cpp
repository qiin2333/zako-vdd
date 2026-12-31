#include "..\Driver.h"
#include "..\Core\DriverState.h"
#include "..\Edid\Edid.h"
#include "..\Edid\EdidLuminance.h"
#include "..\Logging\Logger.h"
#include "..\Util\StringConversion.h"
#include "DisplayModeHelpers.h"
#include "IndirectDeviceContext.h"
#include "IndirectDeviceContextWrapper.h"
#include "MonitorState.h"

#include <algorithm>
#include <climits>
#include <exception>
#include <sstream>
#include <tuple>
#include <vector>
#include <utility>

using namespace std;
using namespace Microsoft::IndirectDisp;

void CreateTargetMode2(IDDCX_TARGET_MODE2 &Mode, UINT Width, UINT Height, UINT VSyncNum, UINT VSyncDen);

bool IndirectDeviceContext::CreateMonitor(unsigned int index, const GUID *pClientGuid, float maxNits, float minNits, float maxFALL, float widthCm, float heightCm)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
	if (m_IdleRestart.Reserved())
		return false;
	if (VddEdid::UseDefaultLuminanceIfInvalid(maxNits, minNits, maxFALL))
	{
		VDD_LOG_WARNING("Invalid monitor luminance parameters; using defaults (max=1000, min=0.0001, MaxFALL=1000 nits)");
	}

	const MonitorCreationParams requested = {
		pClientGuid != nullptr, pClientGuid ? *pClientGuid : GUID{},
		maxNits, minNits, maxFALL, widthCm, heightCm};
	bool reuse;
	if (!PrepareMonitorLocked(index, requested, reuse))
	{
		VDD_LOG_ERROR_STREAM("Cannot replace monitor " << index << ": previous monitor is still present");
		return false;
	}
	if (reuse)
		return true;

	wstring logMessage = L"Creating Monitor: " + to_wstring(index + 1);
	string narrowLogMessage = WStringToString(logMessage);
	VDD_LOG_INFO(narrowLogMessage.c_str());

	VDD_LOG_DEBUG_LAZY([&]() -> string
	{
		stringstream ss;
		ss << "Monitor " << (index + 1) << " HDR settings - MaxNits: " << maxNits << ", MaxFALL: " << maxFALL << ", MinNits: " << minNits;
		if (widthCm > 0 && heightCm > 0)
		{
			ss << ", Physical size: " << widthCm << " x " << heightCm << " cm";
		}
		return ss.str();
	});

	WDF_OBJECT_ATTRIBUTES Attr;
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IndirectDeviceContextWrapper);

	BYTE freeSyncMinHz = 48;
	BYTE freeSyncMaxHz = 60;
	vector<tuple<int, int, int, int>> descriptionModes;
	{
		lock_guard<mutex> dataLock(g_DataMutex);
		descriptionModes = monitorModes;
		float maxHz = 0.0f;
		for (const auto &m : monitorModes)
		{
			int num = get<2>(m);
			int den = get<3>(m);
			if (den > 0)
			{
				float hz = static_cast<float>(num) / static_cast<float>(den);
				if (hz > maxHz)
				{
					maxHz = hz;
				}
			}
		}
		int rounded = static_cast<int>(maxHz + 0.5f);
		if (rounded < freeSyncMinHz)
		{
			rounded = freeSyncMinHz;
		}
		if (rounded > 255)
		{
			rounded = 255;
		}
		freeSyncMaxHz = static_cast<BYTE>(rounded);
	}

	// Keep each connector's description alive until departure, even if
	// another monitor is created with the same client GUID.
	auto edid = s_KnownMonitorEdid;
	if (edid.size() < 128 || edid.size() > UINT_MAX)
	{
		VDD_LOG_ERROR("Invalid monitor EDID size");
		return false;
	}
	if (pClientGuid)
		ModifyEdidSerialNumber(edid, *pClientGuid);
	UpdateEdidHdrMetadata(edid, maxNits, minNits, maxFALL);
	UpdateEdidFreeSyncRange(edid, freeSyncMinHz, freeSyncMaxHz);
	if (widthCm > 0 || heightCm > 0)
		UpdateEdidPhysicalSize(edid, widthCm, heightCm);
	edid[127] = CalculateEdidChecksum(edid);

	IDDCX_MONITOR_INFO MonitorInfo = {};
	MonitorInfo.Size = sizeof(MonitorInfo);
	MonitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
	MonitorInfo.ConnectorIndex = index;
	MonitorInfo.MonitorDescription.Size = sizeof(MonitorInfo.MonitorDescription);
	MonitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
	MonitorInfo.MonitorDescription.DataSize = static_cast<UINT>(edid.size());
	MonitorInfo.MonitorDescription.pData = edid.data();

	if (pClientGuid != nullptr)
	{
		MonitorInfo.MonitorContainerId = *pClientGuid;
		VDD_LOG_DEBUG_STREAM("Using client-provided GUID as container ID for monitor " << (index + 1));
	}
	else
	{
		CoCreateGuid(&MonitorInfo.MonitorContainerId);
		VDD_LOG_DEBUG("Created container ID");
	}

	IDARG_IN_MONITORCREATE MonitorCreate = {};
	MonitorCreate.ObjectAttributes = &Attr;
	MonitorCreate.pMonitorInfo = &MonitorInfo;

	std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
	const auto newMonitor = CreateAndArriveMonitorLocked(index, MonitorCreate, std::move(edid));
	if (!newMonitor)
		return false;

	m_MonitorCreationParams[index] = requested;
	m_MonitorDescriptionModes[index] = descriptionModes;
	m_PendingMonitorModeRecreation.erase(index);

	{
		lock_guard<mutex> hdrLock(s_HdrSettingsMutex);
		MonitorHdrSettings hdrSettings;
		hdrSettings.maxNits = maxNits;
		hdrSettings.minNits = minNits;
		hdrSettings.maxFALL = maxFALL;
		s_MonitorHdrSettingsMap[newMonitor] = hdrSettings;
	}

	VDD_LOG_DEBUG("Monitor arrival successfully reported.");
	return true;
}

// Called with the lifecycle mutex held. A connector number alone does not
// identify a client. A failed departure may also have stopped its worker.
bool IndirectDeviceContext::PrepareMonitorLocked(unsigned int index, const MonitorCreationParams &requested, bool &reuse)
{
	reuse = false;
	const auto monitor = m_Monitors.find(index);
	if (monitor == m_Monitors.end())
		return true;
	if (!monitor->second.arrived)
		return false;

	const auto previous = m_MonitorCreationParams.find(index);
	if (!monitor->second.retryDeparture && previous != m_MonitorCreationParams.end())
	{
		const auto &current = previous->second;
		reuse = current.hasClientGuid == requested.hasClientGuid &&
		        (!requested.hasClientGuid || IsEqualGUID(current.clientGuid, requested.clientGuid)) &&
		        current.maxNits == requested.maxNits && current.minNits == requested.minNits &&
		        current.maxFALL == requested.maxFALL && current.widthCm == requested.widthCm &&
		        current.heightCm == requested.heightCm;
	}
	return reuse || DestroyMonitor(index);
}

IDDCX_MONITOR IndirectDeviceContext::CreateAndArriveMonitorLocked(unsigned int index, IDARG_IN_MONITORCREATE &create, std::vector<BYTE> edid)
{
	// A duplicate command can follow a failed departure. Never overwrite the
	// original handle or its EDID. Allocate the registration before taking
	// ownership of a WDF object.
	auto inserted = m_Monitors.emplace(index, MonitorRegistration{nullptr, ++m_NextMonitorGeneration, false, std::move(edid)});
	if (!inserted.second)
	{
		VDD_LOG_DEBUG("Ignoring duplicate monitor creation");
		return nullptr;
	}

	auto &registration = inserted.first->second;
	IDARG_OUT_MONITORCREATE created = {};
	NTSTATUS status;
	try
	{
		status = IddCxMonitorCreate(m_Adapter, &create, &created);
		if (NT_SUCCESS(status) && created.MonitorObject)
		{
			registration.handle = created.MonitorObject;
			auto *context = WdfObjectGet_IndirectDeviceContextWrapper(registration.handle);
			context->pContext = this;
			context->monitorGeneration = registration.generation;
			IDARG_OUT_MONITORARRIVAL arrival = {};
			status = m_callbacks.Register(registration.handle, registration.generation)
				? IddCxMonitorArrival(registration.handle, &arrival) : STATUS_UNSUCCESSFUL;
			if (NT_SUCCESS(status))
			{
				registration.arrived = true;
				return registration.handle;
			}
		}
	}
	catch (...)
	{
		if (registration.handle)
		{
			m_callbacks.Remove(registration.handle, registration.generation);
			WdfObjectDelete(registration.handle);
		}
		m_Monitors.erase(inserted.first);
		throw;
	}

	// Arrival failed before IddCx took ownership. There is no departure to
	// report for this object. Release it while the EDID is still alive.
	const bool failedArrival = registration.handle != nullptr;
	if (failedArrival)
	{
		m_callbacks.Remove(registration.handle, registration.generation);
		WdfObjectDelete(registration.handle);
	}
	m_Monitors.erase(inserted.first);
	stringstream error;
	error << (failedArrival ? "Failed to report monitor arrival" : "Failed to create monitor")
	      << " (index " << index << ", status 0x" << hex << status << ")";
	VDD_LOG_ERROR(error.str().c_str());
	return nullptr;
}

bool IndirectDeviceContext::DestroyMonitor(unsigned int index)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
	std::unique_lock<std::recursive_timed_mutex> lock(m_monitorsMutex);

	auto monIt = m_Monitors.find(index);
	if (monIt == m_Monitors.end())
	{
		m_MonitorCreationParams.erase(index);
		m_MonitorDescriptionModes.erase(index);
		m_PendingMonitorModeRecreation.erase(index);
		return true;
	}

	// The recursive mutex permits an inline callback from IddCx. Close
	// admission before stopping any worker, and roll it back on failure.
	auto &registration = monIt->second;
	if (!registration.arrived)
		return false;
	registration.arrived = false;
	const auto hMonitor = registration.handle;
	bool departed = false;
	try
	{
		// Detach while callbacks are excluded. The lifecycle mutex pins this
		// registration, but callbacks on other monitors can now proceed.
		auto worker = DetachProcessorLocked(hMonitor);
		m_DepartingGeneration.store(registration.generation);
		lock.unlock();
		if (RetireProcessor(std::move(worker), hMonitor, DestroyJoinTimeoutMs) &&
		    WaitForProcessorRetirement(hMonitor, DestroyJoinTimeoutMs))
			departed = DepartMonitor(index, hMonitor);
	}
	catch (...)
	{
		VDD_LOG_ERROR("Exception while stopping a monitor");
	}
	if (!lock.owns_lock())
		lock.lock();
	m_DepartingGeneration.store(0);
	if (!departed)
	{
		registration.arrived = true;
		registration.retryDeparture = true;
		VDD_LOG_WARNING_STREAM("Monitor " << index << " departure incomplete; retaining monitor for a later retry");
		return false;
	}
	// From this point no cleanup failure can make the old handle live again.
	m_callbacks.Remove(hMonitor, registration.generation);
	m_Monitors.erase(monIt);
	ReleaseCursorEventLocked(hMonitor, true);
	CleanupDepartedMonitorLocked(index, hMonitor);
	return true;
}

bool IndirectDeviceContext::DepartMonitor(unsigned int index, IDDCX_MONITOR hMonitor)
{
	constexpr int maxRetries = 3;
	for (int attempt = 1; attempt <= maxRetries; ++attempt)
	{
		const NTSTATUS status = IddCxMonitorDeparture(hMonitor);
		if (NT_SUCCESS(status))
			return true;

		stringstream errorStream;
		errorStream << "Monitor " << index << " departure failed on attempt " << attempt
		            << "/" << maxRetries << ". Status: 0x" << hex << status;
		VDD_LOG_WARNING(errorStream.str().c_str());
		if (attempt < maxRetries)
			Sleep(100);
	}
	return false;
}

void IndirectDeviceContext::CleanupDepartedMonitorLocked(unsigned int index, IDDCX_MONITOR hMonitor)
{
	// IddCxMonitorDeparture has destroyed the IDDCX_MONITOR. It is now safe to
	// discard all bookkeeping keyed by the former handle.
	{
		lock_guard<mutex> hdrLock(s_HdrSettingsMutex);
		if (s_MonitorHdrSettingsMap.erase(hMonitor) > 0)
		{
			VDD_LOG_DEBUG("Cleaned up HDR settings for monitor");
		}
	}

	m_CommittedTargetModes.erase(hMonitor);
	m_CommittedTargetHdrStates.erase(hMonitor);

	m_MonitorCreationParams.erase(index);
	m_MonitorDescriptionModes.erase(index);
	m_PendingMonitorModeRecreation.erase(index);
	VDD_LOG_INFO_STREAM("Monitor departed successfully (Index: " << index << ")");
}

bool IndirectDeviceContext::DestroyAllMonitors()
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	VDD_LOG_INFO("Destroying all monitors.");
	bool allDestroyed = true;
	vector<unsigned int> indices;
	for (const auto &pair : m_Monitors)
	{
		indices.push_back(pair.first);
	}
	// Also cancel retries for monitors whose previous creation failed.
	for (const auto &pair : m_MonitorCreationParams)
	{
		if (m_Monitors.count(pair.first) == 0)
		{
			indices.push_back(pair.first);
		}
	}
	for (unsigned int idx : indices)
	{
		if (!DestroyMonitor(idx))
			allDestroyed = false;
		if (!m_Monitors.empty())
		{
			Sleep(50);
		}
	}
	return allDestroyed;
}

IndirectDeviceContext::MonitorRecreationResult IndirectDeviceContext::RecreateAllMonitors()
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	vector<unsigned int> monitorIndices;
	monitorIndices.reserve(m_MonitorCreationParams.size());
	for (const auto &pair : m_MonitorCreationParams)
	{
		monitorIndices.push_back(pair.first);
	}

	MonitorRecreationResult result = {monitorIndices.size(), 0};
	for (unsigned int index : monitorIndices)
	{
		if (RecreateMonitor(index))
		{
			++result.recreated;
		}
	}

	VDD_LOG_INFO_STREAM("RecreateAllMonitors: re-enumerated " << result.recreated << "/"
	                    << result.expected << " monitor(s)");
	return result;
}

bool IndirectDeviceContext::RecreateMonitor(unsigned int index)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	auto paramsIt = m_MonitorCreationParams.find(index);
	if (paramsIt == m_MonitorCreationParams.end())
	{
		VDD_LOG_ERROR_STREAM("RecreateMonitor: creation parameters missing for monitor index=" << index);
		return false;
	}

	const MonitorCreationParams params = paramsIt->second;
	VDD_LOG_INFO_STREAM("RecreateMonitor: re-enumerating monitor index=" << index
	                    << " so Windows reparses its monitor description");

	if (!DestroyMonitor(index))
	{
		m_PendingMonitorModeRecreation.insert(index);
		VDD_LOG_ERROR_STREAM("RecreateMonitor: departure failed for monitor index=" << index);
		return false;
	}
	// DestroyMonitor clears creation and retry state. Preserve both until
	// CreateMonitor successfully reports arrival, including exceptional exits.
	m_MonitorCreationParams[index] = params;
	m_PendingMonitorModeRecreation.insert(index);
	Sleep(100);

	const GUID *pClientGuid = params.hasClientGuid ? &params.clientGuid : nullptr;
	CreateMonitor(index,
	              pClientGuid,
	              params.maxNits,
	              params.minNits,
	              params.maxFALL,
	              params.widthCm,
	              params.heightCm);

	const bool recreated = m_Monitors.count(index) > 0;
	if (!recreated)
	{
		VDD_LOG_ERROR_STREAM("RecreateMonitor: failed to re-enumerate monitor index=" << index);
	}
	return recreated;
}

bool IndirectDeviceContext::UpdateTargetModesWithinDescription(unsigned int index, const vector<tuple<int, int, int, int>> &modes)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	if (!IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorUpdateModes2))
	{
		return false;
	}

	auto monIt = m_Monitors.find(index);
	auto descIt = m_MonitorDescriptionModes.find(index);
	if (monIt == m_Monitors.end() || monIt->second.handle == nullptr ||
	    descIt == m_MonitorDescriptionModes.end() || descIt->second.empty() || modes.empty())
	{
		return false;
	}

	// Windows only offers modes that are also in the monitor description it
	// parsed on arrival, and that parse fixed the preferred mode (index 0).
	// If both still hold, a target-mode update is enough and the monitor does
	// not have to depart and arrive again.
	const auto &description = descIt->second;
	if (description.front() != modes.front())
	{
		return false;
	}
	for (const auto &mode : modes)
	{
		if (std::find(description.begin(), description.end(), mode) == description.end())
		{
			return false;
		}
	}

	vector<IDDCX_TARGET_MODE2> targetModes(modes.size());
	for (size_t i = 0; i < modes.size(); ++i)
	{
		CreateTargetMode2(targetModes[i],
			static_cast<UINT>(get<0>(modes[i])),
			static_cast<UINT>(get<1>(modes[i])),
			static_cast<UINT>(get<2>(modes[i])),
			static_cast<UINT>(get<3>(modes[i])));
	}

	IDARG_IN_UPDATEMODES2 inArgs = {};
	inArgs.Reason = IDDCX_UPDATE_REASON_OTHER;
	inArgs.TargetModeCount = static_cast<UINT>(targetModes.size());
	inArgs.pTargetModes = targetModes.data();

	NTSTATUS status = IddCxMonitorUpdateModes2(monIt->second.handle, &inArgs);
	if (!NT_SUCCESS(status))
	{
		VDD_LOG_WARNING_STREAM("RefreshMonitorModes: in-place target-mode update failed for monitor index=" << index
		                       << " status=0x" << hex << status << dec << "; re-creating the monitor instead");
		return false;
	}

	VDD_LOG_INFO_STREAM("RefreshMonitorModes: monitor index=" << index << " already describes all " << modes.size()
	                    << " modes; updated target modes without re-creation");
	return true;
}

int IndirectDeviceContext::RefreshMonitorModes(bool refreshMonitorDescription, bool reuseLiveDescriptions)
{
	vector<tuple<int, int, int, int>> localModes;
	{
		lock_guard<mutex> dataLock(g_DataMutex);
		localModes = monitorModes;
	}

	if (localModes.empty())
	{
		VDD_LOG_WARNING("RefreshMonitorModes: monitorModes is empty, refusing to push");
		return 0;
	}

	int refreshed = 0;
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
	if (refreshMonitorDescription || !m_PendingMonitorModeRecreation.empty())
	{
		vector<unsigned int> monitorIndices;
		if (refreshMonitorDescription)
		{
			monitorIndices.reserve(m_MonitorCreationParams.size());
			for (const auto &pair : m_MonitorCreationParams)
			{
				monitorIndices.push_back(pair.first);
			}
		}
		else
		{
			monitorIndices.assign(m_PendingMonitorModeRecreation.begin(), m_PendingMonitorModeRecreation.end());
		}

		// Updating target modes cannot add a mode that is absent from the
		// monitor-description list cached by Windows. Callers request this
		// path only when that description must be republished, unless they
		// allow reuse of a live description that already covers every mode.
		int updatedInPlace = 0;
		for (unsigned int index : monitorIndices)
		{
			// Departure failures can leave an arrived monitor with its workers
			// stopped. Finish recreating it instead of accepting an in-place update.
			if (reuseLiveDescriptions && m_PendingMonitorModeRecreation.count(index) == 0 &&
			    UpdateTargetModesWithinDescription(index, localModes))
			{
				++refreshed;
				++updatedInPlace;
				continue;
			}
			if (RecreateMonitor(index))
			{
				++refreshed;
			}
		}

		VDD_LOG_INFO_STREAM("RefreshMonitorModes: published " << localModes.size() << " modes to " << refreshed << "/"
		                    << monitorIndices.size() << " monitor(s); " << (refreshed - updatedInPlace)
		                    << " re-enumerated, " << updatedInPlace << " updated in place");
		return refreshed;
	}

	if (!IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorUpdateModes2))
	{
		VDD_LOG_WARNING("RefreshMonitorModes: IddCxMonitorUpdateModes2 not available on this OS");
		return -1;
	}

	vector<IDDCX_TARGET_MODE2> targetModes(localModes.size());
	for (size_t i = 0; i < localModes.size(); ++i)
	{
		CreateTargetMode2(targetModes[i],
			static_cast<UINT>(get<0>(localModes[i])),
			static_cast<UINT>(get<1>(localModes[i])),
			static_cast<UINT>(get<2>(localModes[i])),
			static_cast<UINT>(get<3>(localModes[i])));
	}

	for (const auto &pair : m_Monitors)
	{
		if (pair.second.handle == nullptr)
		{
			continue;
		}

		IDARG_IN_UPDATEMODES2 inArgs = {};
		inArgs.Reason = IDDCX_UPDATE_REASON_OTHER;
		inArgs.TargetModeCount = static_cast<UINT>(targetModes.size());
		inArgs.pTargetModes = targetModes.data();

		NTSTATUS status = IddCxMonitorUpdateModes2(pair.second.handle, &inArgs);
		if (NT_SUCCESS(status))
		{
			++refreshed;
			VDD_LOG_DEBUG_STREAM("RefreshMonitorModes: monitor index=" << pair.first
			                     << " status=0x" << hex << status << " modeCount=" << dec << targetModes.size());
		}
		else
		{
			m_PendingMonitorModeRecreation.insert(pair.first);
			VDD_LOG_WARNING_STREAM("RefreshMonitorModes: monitor index=" << pair.first
			                       << " status=0x" << hex << status << " modeCount=" << dec << targetModes.size());
		}
	}

	VDD_LOG_INFO_STREAM("RefreshMonitorModes: updated target modes for " << refreshed << "/"
	                    << m_Monitors.size() << " monitor(s) with " << targetModes.size() << " modes");
	return refreshed;
}
