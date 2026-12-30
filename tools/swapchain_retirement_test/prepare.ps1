$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$outputDir = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Path $outputDir -Force | Out-Null

# Compile production method bodies directly; the C++ harness supplies the
# context members and drives the worker thread with real events.
function Extract([string]$path, [string]$start, [string]$end, [string]$output) {
    $text = [IO.File]::ReadAllText((Join-Path $repoRoot $path)).Replace("`r`n", "`n")
    $first = $text.IndexOf($start)
    if ($first -lt 0) { throw "Missing start marker in $path" }
    $last = if ($end) { $text.IndexOf($end, $first) } else { $text.Length }
    if ($last -lt $first) { throw "Missing end marker in $path" }
    $text.Substring($first, $last - $first) | Set-Content -LiteralPath (Join-Path $outputDir $output) -Encoding utf8
}

$driver = 'Virtual Display Driver (HDR)/ZakoVDD/Driver.cpp'
$header = 'Virtual Display Driver (HDR)/ZakoVDD/Driver.h'
Extract $header 'struct MonitorRegistration' 'std::map<unsigned int, MonitorCreationParams> m_MonitorCreationParams' 'registration.inc'
Extract $driver 'IDDCX_MONITOR IndirectDeviceContext::CreateAndArriveMonitorLocked(' 'bool IndirectDeviceContext::DestroyMonitor(' 'arrival.inc'
Extract $driver 'bool IndirectDeviceContext::DestroyMonitor(' 'bool IndirectDeviceContext::DepartMonitorLocked(' 'destroy.inc'
Extract $driver 'std::unique_lock<std::recursive_timed_mutex> IndirectDeviceContext::LockForMonitorCallback(' 'void IndirectDeviceContext::StartSwapChainLocked(' 'assign.inc'
Extract $driver 'void IndirectDeviceContext::UpdateMonitorHdrMetadata(' 'void IndirectDeviceContext::UnassignSwapChain(' 'hdr.inc'
Extract $driver 'VirtualDisplayDriverEvtIddCxMonitorSetDefaultHdrMetadata(' '_Use_decl_annotations_' 'hdr_callback.inc'
Extract $driver 'struct MonitorHdrSettings' '// Static map to store HDR settings' 'hdr_settings.inc'
Extract $driver 'SwapChainProcessor::~SwapChainProcessor()' 'void SwapChainProcessor::PublishModeMetadata(' 'stop.inc'
Extract $driver 'void IndirectDeviceContext::UnassignSwapChain(' 'bool IndirectDeviceContext::DestroyAllMonitors(' 'retirement.inc'
