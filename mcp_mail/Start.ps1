[CmdletBinding()]
param([switch]$Check, [switch]$ProbeMcp)
$ErrorActionPreference = 'Stop'
$python = Join-Path $PSScriptRoot '.venv\Scripts\python.exe'
if (-not (Test-Path -LiteralPath $python)) { throw 'Run Install.ps1 first.' }
$arguments = @((Join-Path $PSScriptRoot 'mail_service.py'), '--config', (Join-Path $PSScriptRoot 'config.local.json'))
if ($Check) { $arguments += '--check' }
if ($ProbeMcp) { $arguments += @('--probe-mcp', '30') }
& $python @arguments
exit $LASTEXITCODE
