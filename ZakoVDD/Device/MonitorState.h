#pragma once

#include <map>
#include <mutex>

#include "..\Driver.h"

struct MonitorHdrSettings
{
	float maxNits;
	float minNits;
	float maxFALL;
};

extern std::map<IDDCX_MONITOR, MonitorHdrSettings> s_MonitorHdrSettingsMap;
extern std::mutex s_HdrSettingsMutex;
