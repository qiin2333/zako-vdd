#include "MonitorState.h"

std::map<IDDCX_MONITOR, MonitorHdrSettings> s_MonitorHdrSettingsMap;
std::mutex s_HdrSettingsMutex;
