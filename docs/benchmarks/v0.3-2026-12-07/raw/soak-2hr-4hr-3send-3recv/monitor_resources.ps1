param(
    [int]$IntervalSeconds = 30,
    [int]$DurationMinutes = 120,
    [string]$OutDir = $PSScriptRoot
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Continue"

if (-not (Test-Path -LiteralPath $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}

$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$csvPath = Join-Path $OutDir "soak_2hr_$stamp.csv"
$summaryPath = Join-Path $OutDir "soak_2hr_${stamp}_summary.txt"
$logicalCores = [math]::Max(1, [Environment]::ProcessorCount)

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;

public static class GuiResProbe {
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern IntPtr OpenProcess(uint dwDesiredAccess, bool bInheritHandle, uint dwProcessId);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool CloseHandle(IntPtr hObject);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern uint GetGuiResources(IntPtr hProcess, uint uiFlags);

    public static void Read(uint processId, out uint gdi, out uint user) {
        gdi = 0;
        user = 0;
        IntPtr h = OpenProcess(0x1000, false, processId); // PROCESS_QUERY_LIMITED_INFORMATION
        if (h == IntPtr.Zero) return;
        try {
            gdi = GetGuiResources(h, 0);  // GR_GDIOBJECTS
            user = GetGuiResources(h, 1); // GR_USEROBJECTS
        } finally {
            CloseHandle(h);
        }
    }
}
"@

function Resolve-ProcessRole {
    param(
        [int]$ProcId,
        [string]$ProcName
    )
    $cim = Get-CimInstance Win32_Process -Filter "ProcessId = $ProcId" -ErrorAction SilentlyContinue
    $cmd = if ($cim -and $cim.CommandLine) { [string]$cim.CommandLine } else { "" }

    if ($ProcName -eq "spout-put") {
        if ($cmd -match "--sender-worker") {
            return "sender-worker"
        }
        return "gui"
    }

    if ($ProcName -eq "spout-put-receiver") {
        $debugLog = Join-Path $env:LOCALAPPDATA "SpoutPut\logs\spout-put-debug.log"
        if (Test-Path -LiteralPath $debugLog) {
            $match = Select-String -LiteralPath $debugLog -Pattern "pid=$ProcId\b" -ErrorAction SilentlyContinue | Select-Object -Last 1
            if ($match) {
                $line = $match.Line
                $cardLabel = ""
                if ($line -match "card=(\d+)") {
                    $cardLabel = "card$($Matches[1])"
                }
                $codecLabel = ""
                if ($line -match "note=([^\s]+card-\d+-[^\s]+\.log)") {
                    $cardLogPath = $Matches[1]
                    if (Test-Path -LiteralPath $cardLogPath) {
                        $decodeMatch = Select-String -LiteralPath $cardLogPath -Pattern "\[Decode\] codec=([^\s]+)" -ErrorAction SilentlyContinue | Select-Object -First 1
                        if ($decodeMatch) {
                            $codecLabel = $decodeMatch.Matches[0].Groups[1].Value
                        }
                    }
                }
                if ($cardLabel -and $codecLabel) {
                    return "receiver-$cardLabel-$codecLabel"
                }
                if ($cardLabel) {
                    return "receiver-$cardLabel"
                }
            }
        }
        return "receiver-worker"
    }

    return $ProcName
}

function Get-PrivateWorkingSetMap {
    $map = @{}
    try {
        $result = Get-Counter '\Process(spout-put*)\ID Process','\Process(spout-put*)\Working Set - Private' -ErrorAction Stop
        $pidByInst = @{}
        $pwsByInst = @{}
        foreach ($s in $result.CounterSamples) {
            $lastSlash = $s.Path.LastIndexOf('\')
            if ($lastSlash -le 0) { continue }
            $instKey = $s.Path.Substring(0, $lastSlash).ToLowerInvariant()
            $counterName = $s.Path.Substring($lastSlash + 1).ToLowerInvariant()
            if ($counterName -eq "id process") {
                $pidByInst[$instKey] = [int]$s.CookedValue
            } elseif ($counterName -eq "working set - private") {
                $pwsByInst[$instKey] = [double]$s.CookedValue
            }
        }
        foreach ($instKey in $pidByInst.Keys) {
            if ($pwsByInst.ContainsKey($instKey)) {
                $map[$pidByInst[$instKey]] = [math]::Round($pwsByInst[$instKey] / 1MB, 2)
            }
        }
    } catch {
        # Ignore transient counter read misses
    }
    return $map
}

function Compute-SlopeMbPerHour {
    param(
        [object[]]$Points,
        [string]$ValueProperty
    )
    $valid = @($Points | Where-Object { $_.$ValueProperty -ne "" -and $null -ne $_.$ValueProperty })
    if ($valid.Count -lt 2) {
        return $null
    }
    $n = $valid.Count
    $sumX = 0.0; $sumY = 0.0; $sumXX = 0.0; $sumXY = 0.0
    foreach ($pt in $valid) {
        $x = [double]$pt.ElapsedMin / 60.0
        $y = [double]$pt.$ValueProperty
        $sumX += $x
        $sumY += $y
        $sumXX += ($x * $x)
        $sumXY += ($x * $y)
    }
    $denom = ($n * $sumXX) - ($sumX * $sumX)
    if ([math]::Abs($denom) -lt 1e-12) {
        return 0.0
    }
    return [math]::Round((($n * $sumXY) - ($sumX * $sumY)) / $denom, 2)
}

$totalSamples = [int][math]::Ceiling(($DurationMinutes * 60) / $IntervalSeconds)
$roleCache = @{}
$prevSampleByPid = @{}
$historyByPid = @{}

$utf8NoBom = [System.Text.UTF8Encoding]::new($false)
$writer = [System.IO.StreamWriter]::new($csvPath, $false, $utf8NoBom)
$writer.AutoFlush = $true

$startTime = Get-Date

try {
    $writer.WriteLine("Timestamp,ElapsedMin,PID,ProcessName,Role,PrivWS_MB,WS_MB,PrivBytes_MB,PeakWS_MB,Handles,Threads,GdiObjects,UserObjects,CpuTotalSec,CpuUserSec,CpuKernelSec,CpuDeltaSec,CpuCorePct,CpuSysPct")

    for ($sample = 0; $sample -le $totalSamples; $sample++) {
        $now = Get-Date
        $tsStr = $now.ToString("yyyy-MM-dd HH:mm:ss")
        $elapsedMin = [math]::Round(($now - $startTime).TotalMinutes, 2)

        $procs = @(Get-Process -Name "spout-put","spout-put-receiver" -ErrorAction SilentlyContinue | Sort-Object ProcessName, Id)
        $privWsMap = Get-PrivateWorkingSetMap

        $sampleRows = @()
        foreach ($proc in $procs) {
            $procId = [int]$proc.Id
            $procName = [string]$proc.ProcessName

            if (-not $roleCache.ContainsKey($procId)) {
                $roleCache[$procId] = Resolve-ProcessRole -ProcId $procId -ProcName $procName
            }
            $role = $roleCache[$procId]

            $privWsMb = if ($privWsMap.ContainsKey($procId)) { $privWsMap[$procId] } else { "" }
            $wsMb = [math]::Round($proc.WorkingSet64 / 1MB, 2)
            $privBytesMb = [math]::Round($proc.PrivateMemorySize64 / 1MB, 2)
            $peakWsMb = [math]::Round($proc.PeakWorkingSet64 / 1MB, 2)
            $handles = [int]$proc.HandleCount
            $threads = [int]$proc.Threads.Count

            $cpuTotalSec = 0.0
            $cpuUserSec = 0.0
            $cpuKernelSec = 0.0
            try {
                $cpuTotalSec = [math]::Round($proc.TotalProcessorTime.TotalSeconds, 3)
                $cpuUserSec = [math]::Round($proc.UserProcessorTime.TotalSeconds, 3)
                $cpuKernelSec = [math]::Round($proc.PrivilegedProcessorTime.TotalSeconds, 3)
            } catch {
                if ($null -ne $proc.CPU) {
                    $cpuTotalSec = [math]::Round([double]$proc.CPU, 3)
                }
            }

            [uint32]$gdi = 0
            [uint32]$user = 0
            [GuiResProbe]::Read([uint32]$procId, [ref]$gdi, [ref]$user)

            $cpuDeltaSec = ""
            $cpuCorePct = ""
            $cpuSysPct = ""
            if ($prevSampleByPid.ContainsKey($procId)) {
                $prev = $prevSampleByPid[$procId]
                $dtSec = ($now - $prev.Time).TotalSeconds
                if ($dtSec -gt 0.5 -and $cpuTotalSec -ge $prev.CpuTotalSec) {
                    $delta = $cpuTotalSec - $prev.CpuTotalSec
                    $cpuDeltaSec = [math]::Round($delta, 3)
                    $cpuCorePct = [math]::Round(($delta / $dtSec) * 100.0, 2)
                    $cpuSysPct = [math]::Round(($delta / ($dtSec * $logicalCores)) * 100.0, 2)
                }
            }
            $prevSampleByPid[$procId] = @{ Time = $now; CpuTotalSec = $cpuTotalSec }

            $csvLine = "$tsStr,$elapsedMin,$procId,$procName,$role,$privWsMb,$wsMb,$privBytesMb,$peakWsMb,$handles,$threads,$gdi,$user,$cpuTotalSec,$cpuUserSec,$cpuKernelSec,$cpuDeltaSec,$cpuCorePct,$cpuSysPct"
            $writer.WriteLine($csvLine)

            $rowObj = [PSCustomObject]@{
                Timestamp    = $tsStr
                ElapsedMin   = $elapsedMin
                PID          = $procId
                ProcessName  = $procName
                Role         = $role
                PrivWS_MB    = $privWsMb
                WS_MB        = $wsMb
                PrivBytes_MB = $privBytesMb
                PeakWS_MB    = $peakWsMb
                Handles      = $handles
                Threads      = $threads
                GdiObjects   = $gdi
                UserObjects  = $user
                CpuTotalSec  = $cpuTotalSec
                CpuUserSec   = $cpuUserSec
                CpuKernelSec = $cpuKernelSec
                CpuDeltaSec  = $cpuDeltaSec
                CpuCorePct   = $cpuCorePct
                CpuSysPct    = $cpuSysPct
            }
            if (-not $historyByPid.ContainsKey($procId)) {
                $historyByPid[$procId] = [System.Collections.Generic.List[object]]::new()
            }
            $historyByPid[$procId].Add($rowObj)
            $sampleRows += $rowObj
        }

        if ($sample -eq 0) {
            Write-Output "Started 2-hour monitor: Interval=${IntervalSeconds}s, TotalSamples=$($totalSamples + 1), LogicalCores=$logicalCores, Start=$($startTime.ToString('yyyy-MM-dd HH:mm:ss'))"
            Write-Output "CSV: $csvPath"
            Write-Output "Summary: $summaryPath"
            Write-Output "Sample 0 ($($sampleRows.Count) processes):"
            ($sampleRows | Select-Object PID, ProcessName, Role, PrivWS_MB, PrivBytes_MB, Handles, Threads, GdiObjects, UserObjects, CpuTotalSec, CpuUserSec, CpuKernelSec | Format-Table -AutoSize | Out-String).TrimEnd() | Write-Output
        }

        if ($sample -lt $totalSamples) {
            $nextAt = $startTime.AddSeconds(($sample + 1) * $IntervalSeconds)
            $sleepMs = [int][math]::Ceiling(($nextAt - (Get-Date)).TotalMilliseconds)
            if ($sleepMs -gt 0) {
                Start-Sleep -Milliseconds $sleepMs
            }
        }
    }
} finally {
    if ($writer) {
        $writer.Flush()
        $writer.Dispose()
    }
}

$endTime = Get-Date
$summaryLines = [System.Collections.Generic.List[string]]::new()
$summaryLines.Add("Spout Put 2-Hour Resource Soak Summary")
$summaryLines.Add("Window: $($startTime.ToString('yyyy-MM-dd HH:mm:ss')) -> $($endTime.ToString('yyyy-MM-dd HH:mm:ss')) ($([math]::Round(($endTime - $startTime).TotalMinutes, 2)) min) | LogicalCores: $logicalCores")
$summaryLines.Add("Interval: ${IntervalSeconds}s | CSV: $csvPath")
$summaryLines.Add("")

$totalCpuBurn = 0.0
$totalUserBurn = 0.0
$totalKernelBurn = 0.0
$totalAvgSysPct = 0.0

$summaryTable = foreach ($procId in ($historyByPid.Keys | Sort-Object)) {
    $pts = @($historyByPid[$procId])
    if ($pts.Count -eq 0) { continue }
    $first = $pts[0]
    $last = $pts[$pts.Count - 1]
    $warmup = @($pts | Where-Object { $_.ElapsedMin -ge 10.0 })
    $slopePts = if ($warmup.Count -ge 2) { $warmup } else { $pts }
    $postWarmupFirst = if ($warmup.Count -ge 1) { $warmup[0] } else { $first }

    $privMin = ($pts | Measure-Object -Property PrivBytes_MB -Minimum).Minimum
    $privMax = ($pts | Measure-Object -Property PrivBytes_MB -Maximum).Maximum
    $validPws = @($pts | Where-Object { $_.PrivWS_MB -ne "" })
    $pwsFirst = if ($first.PrivWS_MB -ne "") { $first.PrivWS_MB } else { "n/a" }
    $pwsLast = if ($last.PrivWS_MB -ne "") { $last.PrivWS_MB } else { "n/a" }
    $pwsMin = if ($validPws.Count -gt 0) { ($validPws | Measure-Object -Property PrivWS_MB -Minimum).Minimum } else { "n/a" }
    $pwsMax = if ($validPws.Count -gt 0) { ($validPws | Measure-Object -Property PrivWS_MB -Maximum).Maximum } else { "n/a" }

    $privSlope = Compute-SlopeMbPerHour -Points $slopePts -ValueProperty "PrivBytes_MB"
    $pwsSlope = Compute-SlopeMbPerHour -Points $slopePts -ValueProperty "PrivWS_MB"

    $cpuBurn = [math]::Round([double]$last.CpuTotalSec - [double]$first.CpuTotalSec, 2)
    $userBurn = [math]::Round([double]$last.CpuUserSec - [double]$first.CpuUserSec, 2)
    $kernelBurn = [math]::Round([double]$last.CpuKernelSec - [double]$first.CpuKernelSec, 2)
    $totalCpuBurn += $cpuBurn
    $totalUserBurn += $userBurn
    $totalKernelBurn += $kernelBurn

    $validCore = @($pts | Where-Object { $_.CpuCorePct -ne "" })
    $validSys = @($pts | Where-Object { $_.CpuSysPct -ne "" })
    $avgCorePct = if ($validCore.Count -gt 0) { [math]::Round(($validCore | Measure-Object -Property CpuCorePct -Average).Average, 2) } else { 0.0 }
    $peakCorePct = if ($validCore.Count -gt 0) { [math]::Round(($validCore | Measure-Object -Property CpuCorePct -Maximum).Maximum, 2) } else { 0.0 }
    $avgSysPct = if ($validSys.Count -gt 0) { [math]::Round(($validSys | Measure-Object -Property CpuSysPct -Average).Average, 2) } else { 0.0 }
    $totalAvgSysPct += $avgSysPct

    [PSCustomObject]@{
        PID            = $procId
        Role           = $last.Role
        Samples        = $pts.Count
        Priv_Start_End = "$($first.PrivBytes_MB)->$($last.PrivBytes_MB)"
        Priv_Min_Max   = "$privMin-$privMax"
        Priv_Slope_MBh = if ($null -ne $privSlope) { $privSlope } else { "n/a" }
        PWS_Start_End  = "$pwsFirst->$pwsLast"
        PWS_Slope_MBh  = if ($null -ne $pwsSlope) { $pwsSlope } else { "n/a" }
        Warmup_Priv    = $postWarmupFirst.PrivBytes_MB
        Handles_SE     = "$($first.Handles)->$($last.Handles)"
        Gdi_User_SE    = "$($first.GdiObjects)/$($first.UserObjects)->$($last.GdiObjects)/$($last.UserObjects)"
        CpuBurn_Sec    = $cpuBurn
        Cpu_UK_Sec     = "$userBurn/$kernelBurn"
        AvgCorePct     = $avgCorePct
        PeakCorePct    = $peakCorePct
        AvgSysPct      = $avgSysPct
    }
}

$tableText = ($summaryTable | Format-Table -AutoSize | Out-String).TrimEnd()
$summaryLines.Add($tableText)
$summaryLines.Add("")
$summaryLines.Add("Totals across all tracked processes: CpuBurn=$([math]::Round($totalCpuBurn, 2))s (User=$([math]::Round($totalUserBurn, 2))s / Kernel=$([math]::Round($totalKernelBurn, 2))s) | CombinedAvgSysCPU=$([math]::Round($totalAvgSysPct, 2))%")
$summaryLines | Set-Content -LiteralPath $summaryPath -Encoding UTF8

Write-Output ""
Write-Output ($summaryLines -join "`n")
