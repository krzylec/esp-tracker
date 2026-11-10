# PC agent for the ESP Tracker "PC" app, no Python needed (Windows PowerShell 5.1 is built in).
# Sends one line per second over the board's USB port:  PC {"cpu":12,"ram":43,...}
# Run it with tools\pc_agent.bat (double click). Options: -DryRun prints the lines instead of sending them.
param([switch]$DryRun, [string]$Port = "")

$ErrorActionPreference = "Stop"
$LhmUrl = "http://localhost:8085/data.json"   # optional LibreHardwareMonitor web server: only used for the CPU temperature

$script:lastPorts = ""
$script:cachedPort = $null
function Find-BoardPortCheap {
    # called every second while waiting: the (slow) PnP query only runs when the set of COM ports changes
    $now = ([System.IO.Ports.SerialPort]::GetPortNames() | Sort-Object) -join ","
    if ($now -ne $script:lastPorts) {
        $script:lastPorts = $now
        $script:cachedPort = if ($now) { Find-BoardPort } else { $null }
    }
    return $script:cachedPort
}

function Find-BoardPort {
    # the board is a USB Serial/JTAG device: VID 303A, PID 1001
    $dev = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
           Where-Object { $_.PNPDeviceID -like 'USB\VID_303A&PID_1001*' -and $_.Name -match '\((COM\d+)\)' } | Select-Object -First 1
    if ($dev -and $dev.Name -match '\((COM\d+)\)') { return $Matches[1] }
    return $null
}

function Open-Board($name) {
    $sp = New-Object System.IO.Ports.SerialPort $name, 115200, 'None', 8, 'One'
    $sp.DtrEnable = $false      # never toggle DTR/RTS: on this chip they can reset the board
    $sp.RtsEnable = $false
    $sp.WriteTimeout = 2000
    $sp.NewLine = "`n"
    $sp.Open()
    return $sp
}

# performance counters are created once and read every second (cheap)
$cpuCtr = New-Object System.Diagnostics.PerformanceCounter "Processor", "% Processor Time", "_Total"
[void]$cpuCtr.NextValue()
$netCtrs = @()
try {
    $cat = New-Object System.Diagnostics.PerformanceCounterCategory "Network Interface"
    foreach ($inst in $cat.GetInstanceNames()) {
        if ($inst -match 'Loopback|isatap|Teredo') { continue }
        $netCtrs += ,@((New-Object System.Diagnostics.PerformanceCounter "Network Interface", "Bytes Sent/sec", $inst),
                       (New-Object System.Diagnostics.PerformanceCounter "Network Interface", "Bytes Received/sec", $inst))
    }
} catch { }
$hostName = $env:COMPUTERNAME.Substring(0, [Math]::Min(20, $env:COMPUTERNAME.Length))
$hasNvidia = [bool](Get-Command nvidia-smi -ErrorAction SilentlyContinue)
$diskPct = 0

function Get-GpuStats {
    if (-not $hasNvidia) { return $null }
    try {
        $o = & nvidia-smi --query-gpu=utilization.gpu,temperature.gpu,memory.used,memory.total --format=csv,noheader,nounits 2>$null
        $p = ($o | Select-Object -First 1).Split(',') | ForEach-Object { [double]($_.Trim()) }
        return @{ gpu = [int]$p[0]; gtemp = [int]$p[1]; vram = [int][Math]::Round(100 * $p[2] / $p[3]) }
    } catch { return $null }
}

function Get-CpuTemp {
    try {
        $j = Invoke-RestMethod -Uri $LhmUrl -TimeoutSec 1
        $stack = New-Object System.Collections.Stack; $stack.Push($j)
        while ($stack.Count) {
            $n = $stack.Pop()
            if ($n.Type -eq 'Temperature' -or $n.Text -match 'CPU Package|Core \(Tctl') {
                if ($n.Value -match '([\d\.,]+)') { return [int][double]($Matches[1] -replace ',', '.') }
            }
            if ($n.Children) { foreach ($c in $n.Children) { $stack.Push($c) } }
        }
    } catch { }
    return $null
}

function New-Sample($tick) {
    $os = Get-CimInstance Win32_OperatingSystem
    $totalGb = $os.TotalVisibleMemorySize / 1MB
    $usedGb = ($os.TotalVisibleMemorySize - $os.FreePhysicalMemory) / 1MB
    $up = 0.0; $dn = 0.0
    foreach ($c in $netCtrs) { $up += $c[0].NextValue(); $dn += $c[1].NextValue() }
    if ($tick % 30 -eq 0) {
        $d = New-Object System.IO.DriveInfo "C"
        $script:diskPct = [int][Math]::Round(100 * ($d.TotalSize - $d.AvailableFreeSpace) / $d.TotalSize)
    }
    $s = [ordered]@{
        cpu = [int][Math]::Round($cpuCtr.NextValue()); ram = [int][Math]::Round(100 * $usedGb / $totalGb)
        ramgb = [Math]::Round($usedGb, 1); ramtot = [Math]::Round($totalGb, 1)
        up = [Math]::Round($up / 1024, 1); dn = [Math]::Round($dn / 1024, 1); disk = $diskPct; host = $hostName
    }
    if ($tick % 2 -eq 0) { $script:gpuCache = Get-GpuStats; if ($tick % 6 -eq 0) { $script:tempCache = Get-CpuTemp } }
    if ($script:gpuCache) { $s.gpu = $script:gpuCache.gpu; $s.gtemp = $script:gpuCache.gtemp; $s.vram = $script:gpuCache.vram }
    if ($null -ne $script:tempCache) { $s.ctemp = $script:tempCache }
    return "PC " + ($s | ConvertTo-Json -Compress)
}

$sp = $null
$tick = 0
Write-Host "ESP Tracker PC agent (Ctrl+C to stop)"
try {
    while ($true) {
        if (-not $DryRun -and (-not $sp -or -not $sp.IsOpen)) {
            $name = if ($Port) { $Port } else { Find-BoardPortCheap }
            if (-not $name) { $tick++; if ($tick % 60 -eq 1) { Write-Host "waiting for the board on USB..." }; Start-Sleep -Seconds 1; continue }
        }
        $line = New-Sample $tick
        $tick++
        if ($DryRun) { Write-Host $line }
        else {
            try {
                if (-not $sp -or -not $sp.IsOpen) {
                    $name = if ($Port) { $Port } else { Find-BoardPortCheap }
                    if (-not $name) { if ($tick % 30 -eq 1) { Write-Host "waiting for the board on USB..." }; Start-Sleep -Seconds 1; continue }
                    $sp = Open-Board $name
                    Write-Host "connected to $name"
                }
                $sp.WriteLine($line)
            } catch {
                Write-Host "port lost ($($_.Exception.Message)): retrying"
                try { if ($sp) { $sp.Close(); $sp.Dispose() } } catch { }
                $sp = $null
                Start-Sleep -Seconds 2
                continue
            }
        }
        Start-Sleep -Milliseconds 1000
    }
} finally {
    if ($sp) { try { $sp.Close() } catch { } }
}
