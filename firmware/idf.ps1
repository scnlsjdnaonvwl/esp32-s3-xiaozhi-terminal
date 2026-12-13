# Run from PowerShell, for example:
# .\idf.ps1 -Action Ports
# .\idf.ps1 -Action FlashMonitor -Port COM5
# -Baud controls flashing speed; the console monitor uses 115200 baud.
[CmdletBinding()]
param(
    [ValidateSet('Build', 'Flash', 'Monitor', 'FlashMonitor', 'Menuconfig', 'MergeBin', 'Ports')]
    [string]$Action = 'Build',
    [string]$Port = '',
    [ValidateRange(9600, 2000000)]
    [int]$Baud = 460800,
    [string]$IdfPath = '',
    [string]$ToolsPath = '',
    [string]$PythonExe = ''
)

$ErrorActionPreference = 'Stop'
$projectRoot = $PSScriptRoot
$buildRoot = Join-Path $projectRoot 'build'
$needsPort = $Action -in @('Flash', 'Monitor', 'FlashMonitor')
if ($needsPort -and [string]::IsNullOrWhiteSpace($Port)) {
    throw 'Specify -Port COMx. Run .\idf.ps1 -Action Ports to list ports; no port is selected automatically.'
}
if (-not [string]::IsNullOrWhiteSpace($Port)) {
    if ($Port -notmatch '^COM[0-9]+$') {
        throw 'The port must be an explicit Windows COM name, for example -Port COM5.'
    }
    $Port = $Port.ToUpperInvariant()
}

if ([string]::IsNullOrWhiteSpace($IdfPath)) {
    if ($env:IDF_PATH -and (Test-Path -LiteralPath (Join-Path $env:IDF_PATH 'tools\idf.py'))) {
        $IdfPath = $env:IDF_PATH
    } else {
        $IdfPath = 'D:\esp\.espressif\v6.1\esp-idf'
    }
}
$idfPy = Join-Path $IdfPath 'tools\idf.py'
if (-not (Test-Path -LiteralPath $idfPy -PathType Leaf)) {
    throw "ESP-IDF was not found at '$IdfPath'. Supply -IdfPath with an existing ESP-IDF installation."
}
$IdfPath = (Resolve-Path -LiteralPath $IdfPath).Path

if ([string]::IsNullOrWhiteSpace($ToolsPath)) {
    if ($env:IDF_TOOLS_PATH -and (Test-Path -LiteralPath $env:IDF_TOOLS_PATH -PathType Container)) {
        $ToolsPath = $env:IDF_TOOLS_PATH
    } else {
        $ToolsPath = 'C:\Espressif\tools'
    }
}
if (-not (Test-Path -LiteralPath $ToolsPath -PathType Container)) {
    throw "ESP-IDF tools were not found at '$ToolsPath'. Supply -ToolsPath."
}
$ToolsPath = (Resolve-Path -LiteralPath $ToolsPath).Path

# The component manager requires ESP_IDF_VERSION even when idf.py is called directly.
$versionText = Get-Content -LiteralPath (Join-Path $IdfPath 'tools\cmake\version.cmake') -Raw
$versionParts = foreach ($part in @('MAJOR', 'MINOR', 'PATCH')) {
    if ($versionText -notmatch "set\(IDF_VERSION_$part\s+(\d+)\)") {
        throw "Cannot read the ESP-IDF $part version from version.cmake."
    }
    $Matches[1]
}
$idfMajorMinor = '{0}.{1}' -f $versionParts[0], $versionParts[1]

if ([string]::IsNullOrWhiteSpace($PythonExe)) {
    $pythonCandidates = @()
    if ($env:IDF_PYTHON_ENV_PATH) {
        $pythonCandidates += Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
    }
    $pythonCandidates += Join-Path $ToolsPath "python\v$idfMajorMinor\venv\Scripts\python.exe"
    $PythonExe = $pythonCandidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
}
if (-not $PythonExe -or -not (Test-Path -LiteralPath $PythonExe -PathType Leaf)) {
    throw 'The ESP-IDF Python environment was not found. Supply -PythonExe with its python.exe.'
}
$PythonExe = (Resolve-Path -LiteralPath $PythonExe).Path

# EIM uses a flat tools directory. Traditional IDF installations use tools\ underneath it.
$toolStorage = $ToolsPath
if (-not (Test-Path -LiteralPath (Join-Path $toolStorage 'xtensa-esp-elf')) -and
    (Test-Path -LiteralPath (Join-Path $toolStorage 'tools\xtensa-esp-elf'))) {
    $toolStorage = Join-Path $ToolsPath 'tools'
}
$manifest = Get-Content -LiteralPath (Join-Path $IdfPath 'tools\tools.json') -Raw | ConvertFrom-Json
$pathEntries = @(Split-Path -Parent $PythonExe)
$toolExecutables = @{
    'cmake' = 'cmake.exe'
    'ninja' = 'ninja.exe'
    'xtensa-esp-elf' = 'xtensa-esp32s3-elf-gcc.exe'
    'xtensa-esp32s3-elf' = 'xtensa-esp32s3-elf-gcc.exe'
    'riscv32-esp-elf' = 'riscv32-esp-elf-gcc.exe'
}
foreach ($toolName in @('cmake', 'ninja', 'xtensa-esp-elf', 'xtensa-esp32s3-elf', 'riscv32-esp-elf', 'esp-rom-elfs')) {
    $tool = $manifest.tools | Where-Object { $_.name -eq $toolName } | Select-Object -First 1
    if (-not $tool) {
        continue
    }
    # Prefer the recommended version, then other supported versions listed by this IDF.
    # An installation directory alone is insufficient: the expected executable must exist.
    $versions = @($tool.versions | Where-Object { $_.status -eq 'recommended' }) +
        @($tool.versions | Where-Object { $_.status -eq 'supported' })
    foreach ($version in $versions) {
        $versionDirectory = Join-Path (Join-Path $toolStorage $toolName) $version.name
        if (-not (Test-Path -LiteralPath $versionDirectory -PathType Container)) {
            continue
        }
        $versionPaths = @()
        foreach ($segments in $tool.export_paths) {
            $exportDirectory = $versionDirectory
            foreach ($segment in $segments) {
                if ($segment) {
                    $exportDirectory = Join-Path $exportDirectory $segment
                }
            }
            if (Test-Path -LiteralPath $exportDirectory -PathType Container) {
                $versionPaths += $exportDirectory
            }
        }
        if ($toolExecutables.ContainsKey($toolName)) {
            $executable = $toolExecutables[$toolName]
            $executableFound = @($versionPaths | Where-Object {
                Test-Path -LiteralPath (Join-Path $_ $executable) -PathType Leaf
            }).Count -gt 0
            if (-not $executableFound) {
                continue
            }
        } elseif ($versionPaths.Count -eq 0) {
            continue
        }
        $pathEntries += $versionPaths
        if ($toolName -eq 'esp-rom-elfs') {
            $env:ESP_ROM_ELF_DIR = $versionPaths[0]
        }
        break
    }
}

# These assignments affect only this PowerShell process. No installer or activation script runs.
$env:IDF_PATH = $IdfPath
$env:IDF_TOOLS_PATH = $ToolsPath
$env:ESP_IDF_VERSION = $idfMajorMinor
$env:IDF_VERSION = $versionParts -join '.'
$env:PYTHONUTF8 = '1'
$env:PYTHONDONTWRITEBYTECODE = '1'
$env:IDF_CCACHE_ENABLE = '0'
$env:IDF_COMPONENT_LOCAL_STORAGE_URL = 'file://' + $ToolsPath
$pythonScripts = Split-Path -Parent $PythonExe
if ((Split-Path -Leaf $pythonScripts) -eq 'Scripts') {
    $env:IDF_PYTHON_ENV_PATH = Split-Path -Parent $pythonScripts
}
$env:PATH = (($pathEntries | Select-Object -Unique) -join ';') + ';' + $env:PATH

foreach ($requiredCommand in @('cmake', 'ninja', 'xtensa-esp32s3-elf-gcc')) {
    $command = Get-Command -Name $requiredCommand -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if (-not $command) {
        throw "Required tool '$requiredCommand' is missing from PATH. Check -ToolsPath '$ToolsPath' and the installed versions listed in '$IdfPath\tools\tools.json'. No tools are installed automatically."
    }
    Write-Host "${requiredCommand}: $($command.Source)"
}

function Invoke-IdfCommand {
    param([string[]]$Arguments)
    $idfArguments = @('-C', $projectRoot, '-B', $buildRoot) + $Arguments
    & $PythonExe $idfPy @idfArguments
    if ($LASTEXITCODE -ne 0) {
        throw "idf.py failed with exit code $LASTEXITCODE."
    }
}

Push-Location -LiteralPath $projectRoot
try {
    Invoke-IdfCommand -Arguments @('--version')
    Write-Host "Project: $projectRoot"
    Write-Host "Build: $buildRoot"
    switch ($Action) {
        'Ports' {
            $portsCode = @'
from serial.tools import list_ports
ports = sorted(list_ports.comports(), key=lambda port: port.device)
for port in ports:
    print(f'{port.device:12} {port.description} | {port.hwid}')
if not ports:
    print('No serial ports found. Connect the board with a data-capable USB cable and try again.')
'@
            & $PythonExe -c $portsCode
            if ($LASTEXITCODE -ne 0) {
                throw "Serial port enumeration failed with exit code $LASTEXITCODE."
            }
        }
        'Build' { Invoke-IdfCommand -Arguments @('build') }
        'Flash' { Invoke-IdfCommand -Arguments @('-p', $Port, '-b', "$Baud", 'flash') }
        'Monitor' { Invoke-IdfCommand -Arguments @('-p', $Port, 'monitor', '--monitor-baud', '115200') }
        'FlashMonitor' {
            Invoke-IdfCommand -Arguments @('-p', $Port, '-b', "$Baud", 'flash', 'monitor', '--monitor-baud', '115200')
        }
        'Menuconfig' { Invoke-IdfCommand -Arguments @('menuconfig') }
        'MergeBin' {
            $firmwareDirectory = Join-Path $projectRoot 'firmware'
            New-Item -ItemType Directory -Path $firmwareDirectory -Force | Out-Null
            $mergedBin = Join-Path $firmwareDirectory 'esp32s3_n16r8_test_merged.bin'
            Invoke-IdfCommand -Arguments @('merge-bin', '--format', 'raw', '--flash-offset', '0x0', '-o', $mergedBin)
            Write-Host "Merged firmware: $mergedBin"
            Write-Host 'Flash the merged raw image at address 0x0 (ESP32-S3, flash size 16 MB).'
            $examplePort = if ($Port) { $Port } else { 'COMx' }
            Write-Host "Alternative command (replace COMx with the board port):"
            Write-Host "& '$PythonExe' -m esptool --chip esp32s3 --port $examplePort --baud $Baud write-flash --flash-size 16MB 0x0 '$mergedBin'"
        }
    }
} finally {
    Pop-Location
}
