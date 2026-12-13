$ErrorActionPreference = 'Stop'
$python = Join-Path $PSScriptRoot '.venv\Scripts\python.exe'
if (-not (Test-Path -LiteralPath $python)) {
    python -m venv (Join-Path $PSScriptRoot '.venv')
    if ($LASTEXITCODE -ne 0) { throw 'Could not create the local Python environment.' }
}
$wheel = Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot 'vendor') -Filter 'websocket_client-1.9.0-*.whl' -ErrorAction SilentlyContinue | Select-Object -First 1
if ($wheel) { & $python -m pip install --no-index $wheel.FullName }
else { & $python -m pip install -r (Join-Path $PSScriptRoot 'requirements.txt') }
if ($LASTEXITCODE -ne 0) { throw 'Dependency installation failed. No system Python packages were changed.' }
