# Observe an existing Atrium process without starting, stopping or reconfiguring it.
# Run once at idle and again during the same interaction on a fixed display/GPU.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][int]$ProcessId,
    [ValidateRange(3, 600)][int]$Samples = 30,
    [string]$OutputPath = 'test-results/desktop.json'
)
$ErrorActionPreference = 'Stop'
$process = Get-Process -Id $ProcessId
if ($process.ProcessName -notin 'Atrium', 'Atrium.Settings') { throw 'Choose an Atrium or Atrium.Settings process.' }
if (!('AtriumMeasure.Gui' -as [type])) {
    Add-Type -Namespace AtriumMeasure -Name Gui -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern uint GetGuiResources(System.IntPtr process, uint flags);
'@
}
$filter = "Name LIKE 'pid[_]$ProcessId[_]%'"
function Get-ThreadCounters {
    # Raw counters use cumulative switches. Reading every thread each second
    # would disturb the idle workload and can take several seconds on a busy PC.
    $byId = @{}
    foreach ($thread in Get-CimInstance Win32_PerfRawData_PerfProc_Thread -Filter "IDProcess=$ProcessId" -ErrorAction SilentlyContinue) {
        $byId[$thread.IDThread] = $thread
    }
    $byId
}
$before = Get-ThreadCounters
$process.Refresh()
$startCpu = $process.TotalProcessorTime.TotalMilliseconds
$watch = [Diagnostics.Stopwatch]::StartNew()
$data = for ($i = 0; $i -lt $Samples; $i++) {
    Start-Sleep -Milliseconds 1000
    $process.Refresh()
    if ($process.HasExited) { throw 'Process exited during measurement.' }
    $engines = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUEngine -Filter $filter -ErrorAction SilentlyContinue
    $memory = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory -Filter $filter -ErrorAction SilentlyContinue
    [pscustomobject]@{
        elapsedMs = $watch.ElapsedMilliseconds
        privateBytes = $process.PrivateMemorySize64
        workingSet = $process.WorkingSet64
        handles = $process.HandleCount
        gdi = [AtriumMeasure.Gui]::GetGuiResources($process.Handle, 0)
        user = [AtriumMeasure.Gui]::GetGuiResources($process.Handle, 1)
        busiestGpuEnginePercent = if ($engines) { ($engines | Measure-Object UtilizationPercentage -Maximum).Maximum }
        gpuDedicatedBytes = if ($memory) { ($memory | Measure-Object DedicatedUsage -Sum).Sum }
        gpuSharedBytes = if ($memory) { ($memory | Measure-Object SharedUsage -Sum).Sum }
    }
}
$cpu = $process.TotalProcessorTime.TotalMilliseconds - $startCpu
$watch.Stop()
$rates = foreach ($thread in (Get-ThreadCounters).Values) {
    $start = $before[$thread.IDThread]
    if ($start -and $thread.Timestamp_Sys100NS -gt $start.Timestamp_Sys100NS -and $thread.ContextSwitchesPersec -ge $start.ContextSwitchesPersec) {
        1e7 * ($thread.ContextSwitchesPersec - $start.ContextSwitchesPersec) / ($thread.Timestamp_Sys100NS - $start.Timestamp_Sys100NS)
    }
}
$result = [ordered]@{
    process = $process.ProcessName
    os = [Environment]::OSVersion.Version.ToString()
    gpu = @(Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue |
        Select-Object Name, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution, CurrentRefreshRate)
    cpuMsPerSecond = [math]::Round($cpu / $watch.Elapsed.TotalSeconds, 2)
    persistentThreadSwitchesPerSecond = if ($null -ne $rates) { [math]::Round(($rates | Measure-Object -Sum).Sum, 2) }
    samples = $data
}
$parent = Split-Path $OutputPath
if ($parent) { $null = New-Item -ItemType Directory -Force -Path $parent }
$result | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $OutputPath
Write-Host "$Samples samples, $($result.cpuMsPerSecond) CPU ms/s. Saved $OutputPath."
