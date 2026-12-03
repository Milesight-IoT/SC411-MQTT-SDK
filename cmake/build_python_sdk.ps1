param([string]$Python = "python")

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/..").Path
$metadata = Get-Content -Raw -LiteralPath "$root/pyproject.toml"
if ($metadata -notmatch '(?m)^version\s*=\s*"([^"]+)"') { throw "Python SDK version is missing" }
$sdkWheelName = "sc411_mqtt_sdk-$($Matches[1])-py3-none-any.whl"
$build = Join-Path $root 'build/independent'
$wheels = Join-Path $build 'python-wheels'
New-Item -ItemType Directory -Force -Path $wheels | Out-Null

function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program returned $LASTEXITCODE" }
}

Invoke-Checked $Python @('-m', 'pip', 'wheel', '--no-deps', '--wheel-dir', $wheels, $root)
Invoke-Checked $Python @('-m', 'pip', 'download', '--only-binary=:all:', '--no-deps',
    '--dest', $wheels, 'paho-mqtt==2.1.0')
$wheel = @(Get-ChildItem -LiteralPath $wheels -Filter $sdkWheelName -File)
if ($wheel.Count -ne 1) { throw "Expected one native Python SDK wheel in $wheels" }

$testEnv = Join-Path $build 'native-python-verify'
Invoke-Checked $Python @('-m', 'venv', $testEnv)
$wheelPython = if ($env:OS -eq 'Windows_NT' -or $IsWindows) { "$testEnv/Scripts/python.exe" } else { "$testEnv/bin/python" }
Invoke-Checked $wheelPython @('-m', 'pip', 'install', '--no-index', '--find-links', $wheels,
    '--force-reinstall', $wheel[0].FullName)
Invoke-Checked $wheelPython @('-I', '-c', 'import sc411_mqtt_sdk as sdk; print(sdk.Client.__module__)')
Get-FileHash -Algorithm SHA256 -LiteralPath $wheel[0].FullName
