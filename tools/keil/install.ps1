# Installs the ESP32 GDB Server debug driver into Keil MDK (uVision):
# copies GdbEsp32.dll to <Keil>\ARM\BIN and registers it in TOOLS.INI.
#   install.ps1                     install (Keil found in the registry or C:\Keil_v5)
#   install.ps1 -KeilPath D:\Keil   install into this Keil folder
#   install.ps1 -Uninstall          remove it again
param(
    [string]$KeilPath = "",
    [switch]$Uninstall,
    [switch]$PauseAtEnd  # Elevated window: keep it open to show the result
)

$ErrorActionPreference = "Stop"
$DllName = "GdbEsp32.dll"
$DriverName = "ESP32 GDB Server (Wi-Fi)"
# Cortex-M CPU DLLs that list the debug drivers
$CpuDlls = @("SARMCM3.DLL", "SARMV8M.DLL")

function Find-Keil {
    if ($KeilPath -ne "") {
        return $KeilPath.TrimEnd("\")
    }
    foreach ($key in @("HKLM:\SOFTWARE\WOW6432Node\Keil\Products\MDK", "HKLM:\SOFTWARE\Keil\Products\MDK")) {
        $item = Get-ItemProperty -Path $key -ErrorAction SilentlyContinue
        if ($item -and $item.Path) {
            # Path is <Keil>\ARM
            $root = Split-Path -Parent ($item.Path.TrimEnd("\"))
            if (Test-Path (Join-Path $root "TOOLS.INI")) {
                return $root
            }
        }
    }
    foreach ($root in @("C:\Keil_v5", "C:\Keil")) {
        if (Test-Path (Join-Path $root "TOOLS.INI")) {
            return $root
        }
    }
    return $null
}

# "x64" or "x86", from the PE header of UV4.exe
function Get-UvArch($root) {
    $exe = Join-Path $root "UV4\UV4.exe"
    if (-not (Test-Path $exe)) {
        return "x64"
    }
    $bytes = [System.IO.File]::ReadAllBytes($exe)
    $pe = [BitConverter]::ToInt32($bytes, 0x3C)
    $machine = [BitConverter]::ToUInt16($bytes, $pe + 4)
    if ($machine -eq 0x14C) { return "x86" }
    return "x64"
}

function Test-Admin {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal($identity)).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-Writable($folder) {
    $probe = Join-Path $folder ("gdbesp32-" + [Guid]::NewGuid().ToString("N") + ".tmp")
    try {
        [System.IO.File]::WriteAllText($probe, "")
        Remove-Item $probe -Force
        return $true
    } catch {
        return $false
    }
}

# TOOLS.INI is ANSI text: Latin-1 keeps every byte as it is
$Latin1 = [System.Text.Encoding]::GetEncoding(28591)

function Read-Ini($path) {
    $text = [System.IO.File]::ReadAllText($path, $Latin1)
    $list = New-Object System.Collections.Generic.List[string]
    $list.AddRange([string[]]($text -split "`r?`n"))
    return ,$list  # The comma: return the list, not its items
}

function Write-Ini($path, $lines) {
    [System.IO.File]::WriteAllText($path, ($lines -join "`r`n"), $Latin1)
}

# Index range of the [ARMADS] section: first line after the header .. last line
function Get-Section($lines, $name) {
    $start = -1
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i].Trim()
        if ($line.StartsWith("[")) {
            if ($start -ge 0) {
                return @($start, ($i - 1))
            }
            if ($line -ieq "[$name]") {
                $start = $i + 1
            }
        }
    }
    if ($start -ge 0) {
        return @($start, ($lines.Count - 1))
    }
    return $null
}

# Removes our TDRV line and its references; returns the number it had (or -1)
function Remove-Driver($lines, $range) {
    $number = -1
    for ($i = $range[1]; $i -ge $range[0]; $i--) {
        if ($lines[$i] -match "^\s*TDRV(\d+)\s*=\s*BIN\\$([regex]::Escape($DllName))") {
            $number = [int]$Matches[1]
            $lines.RemoveAt($i)
            $range[1]--
        }
    }
    if ($number -ge 0) {
        for ($i = $range[0]; $i -le $range[1]; $i++) {
            # ",TDRVn" or "TDRVn," inside "CPUDLLx=SARMCM3.DLL(...)"
            $lines[$i] = $lines[$i] -replace ",TDRV$number(?=[,)])", "" -replace "\(TDRV$number,", "(" -replace "\(TDRV$number\)", "()"
        }
    }
    return $number
}

function Main {
    $root = Find-Keil
    if (-not $root) {
        Write-Host "Keil MDK not found. Run: install.bat -KeilPath <Keil folder, e.g. C:\Keil_v5>" -ForegroundColor Red
        return 1
    }
    $ini = Join-Path $root "TOOLS.INI"
    $bin = Join-Path $root "ARM\BIN"
    Write-Host "Keil: $root"

    if (Get-Process -Name "UV4" -ErrorAction SilentlyContinue) {
        Write-Host "Please close Keil uVision first (it rewrites TOOLS.INI when it exits)." -ForegroundColor Red
        return 1
    }

    if (-not (Test-Writable $root) -or -not (Test-Writable $bin)) {
        if (Test-Admin) {
            Write-Host "Cannot write to $root" -ForegroundColor Red
            return 1
        }
        Write-Host "Administrator rights are needed for $root, asking ..."
        $arguments = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-KeilPath", "`"$root`"", "-PauseAtEnd")
        if ($Uninstall) {
            $arguments += "-Uninstall"
        }
        $process = Start-Process -FilePath "powershell.exe" -ArgumentList $arguments -Verb RunAs -Wait -PassThru
        return $process.ExitCode
    }

    $lines = Read-Ini $ini
    $range = Get-Section $lines "ARMADS"
    if (-not $range) {
        Write-Host "TOOLS.INI has no [ARMADS] section: is MDK-ARM installed in $root ?" -ForegroundColor Red
        return 1
    }

    $backup = "$ini.bak-" + (Get-Date -Format "yyyyMMdd-HHmmss")
    Copy-Item $ini $backup
    $old = Remove-Driver $lines $range

    if ($Uninstall) {
        Write-Ini $ini $lines
        $dll = Join-Path $bin $DllName
        if (Test-Path $dll) {
            Remove-Item $dll -Force
        }
        if ($old -ge 0) {
            Write-Host "Removed (TOOLS.INI backup: $backup)" -ForegroundColor Green
        } else {
            Write-Host "The driver was not registered; nothing to remove." -ForegroundColor Yellow
        }
        return 0
    }

    $arch = Get-UvArch $root
    $source = Join-Path $PSScriptRoot "$arch\$DllName"
    if (-not (Test-Path $source)) {
        Write-Host "$source is missing" -ForegroundColor Red
        return 1
    }

    # Same number as before, otherwise the next free one
    $number = $old
    if ($number -lt 0) {
        $number = 0
        for ($i = $range[0]; $i -le $range[1]; $i++) {
            if ($lines[$i] -match "^\s*TDRV(\d+)\s*=") {
                $number = [Math]::Max($number, [int]$Matches[1] + 1)
            }
        }
    }

    $cpuLines = 0
    for ($i = $range[0]; $i -le $range[1]; $i++) {
        foreach ($cpu in $CpuDlls) {
            # "CPUDLL1=SARMCM3.DLL(TDRV0,...,TDRV19)    # Tool Settings for Cortex-M":
            # the list ends at the first ")", a comment may follow
            $pattern = "^(\s*CPUDLL\d+\s*=\s*$([regex]::Escape($cpu))\s*\()([^)]*)\)"
            $match = [regex]::Match($lines[$i], $pattern, [Text.RegularExpressions.RegexOptions]::IgnoreCase)
            if ($match.Success) {
                $list = $match.Groups[2].Value.Trim()
                $entry = if ($list -eq "") { "TDRV$number" } else { "$list,TDRV$number" }
                $lines[$i] = $match.Groups[1].Value + $entry + ")" + $lines[$i].Substring($match.Length)
                if ($lines[$i] -notmatch "\(([^)]*,)?TDRV$number\)") {
                    Write-Host "Could not register the driver in: $($lines[$i])" -ForegroundColor Red
                    return 1
                }
                $cpuLines++
            }
        }
    }
    if ($cpuLines -eq 0) {
        Write-Host "No Cortex-M CPU entry (SARMCM3.DLL) in [ARMADS] of TOOLS.INI" -ForegroundColor Red
        return 1
    }

    # After the last TDRV line of the section (or at its end)
    $insert = $range[1] + 1
    for ($i = $range[0]; $i -le $range[1]; $i++) {
        if ($lines[$i] -match "^\s*TDRV\d+\s*=") {
            $insert = $i + 1
        }
    }
    while ($insert -gt $range[0] -and $lines[$insert - 1].Trim() -eq "") {
        $insert--
    }
    $lines.Insert($insert, "TDRV$number=BIN\$DllName(`"$DriverName`")")
    Copy-Item $source (Join-Path $bin $DllName) -Force
    Write-Ini $ini $lines

    Write-Host "Installed for $arch uVision as TDRV$number (TOOLS.INI backup: $backup)" -ForegroundColor Green
    Write-Host "Keil: Options for Target > Debug > Use: $DriverName > Settings: enter the debugger's address."
    return 0
}

$code = Main
if ($PauseAtEnd) {
    Read-Host "Press Enter to close"
}
exit $code
