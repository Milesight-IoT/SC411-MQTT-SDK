param([string]$Python = "$PSScriptRoot/../build/independent/native-python-verify/Scripts/python.exe")

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/..").Path
$metadata = Get-Content -Raw -LiteralPath "$root/pyproject.toml"
if ($metadata -notmatch '(?m)^version\s*=\s*"([^"]+)"') { throw "Python SDK version is missing" }
$sdkWheelName = "sc411_mqtt_sdk-$($Matches[1])-py3-none-any.whl"
$deps = Join-Path $root 'build/independent'
$stage = Join-Path $deps 'install'
$manifest = Get-Content -Raw -LiteralPath "$stage/manifest.json" | ConvertFrom-Json
$mosquitto = Join-Path $stage 'mosquitto'
$cjson = Join-Path $stage 'cjson'
$crypto = $manifest.openssl_root
if (-not $crypto -or -not (Test-Path -LiteralPath $crypto)) {
    $crypto = Join-Path $deps 'openssl-prefix'
}
$build = Join-Path $deps 'demo-windows-x64'
$package = Join-Path $deps 'SC411-MQTT-Demo-windows-x64'
$zip = "$package.zip"
$pythonPackage = Join-Path $deps "SC411-MQTT-Demo-python"
$pythonZip = "$pythonPackage.zip"
$cmakeCmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
$ninjaCmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
if (-not $cmakeCmd -or -not $ninjaCmd) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vsInstall = if (Test-Path -LiteralPath $vswhere) {
        (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
    } else { $null }
    if ($vsInstall) {
        $vsCmake = Join-Path $vsInstall 'Common7\IDE\CommonExtensions\Microsoft\CMake'
        $env:PATH = "$vsCmake\CMake\bin;$vsCmake\Ninja;$env:PATH"
    }
}

function Invoke-Checked([string]$Program, [string[]]$Argument) {
    & $Program @Argument
    if ($LASTEXITCODE -ne 0) { throw "$Program returned $LASTEXITCODE" }
}

$cmake = (Get-Command cmake.exe).Source
$Python = (Resolve-Path -LiteralPath $Python).Path
Invoke-Checked $cmake @(
    '-S', "$root/examples/cpp", '-B', $build, '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release', '-DSC411_MQTT_SDK_BUILD_TESTS=OFF',
    '-DSC411_MQTT_SDK_USE_LOCAL_DEPS=ON',
    "-DSC411_MQTT_SDK_MOSQUITTO_ROOT=$mosquitto",
    "-DSC411_MQTT_SDK_MOSQUITTO_LIBRARY=$mosquitto/lib/mosquitto.lib",
    "-DSC411_MQTT_SDK_MOSQUITTO_COMMON_LIBRARY=$mosquitto/lib/mosquitto_common.lib",
    "-DSC411_MQTT_SDK_CJSON_ROOT=$cjson",
    "-DSC411_MQTT_SDK_CJSON_LIBRARY=$cjson/lib/cjson.lib",
    "-DSC411_MQTT_SDK_SQLITE_ROOT=$stage/sqlite",
    "-DSC411_MQTT_SDK_OPENSSL_ROOT=$crypto"
)
Invoke-Checked $cmake @('--build', $build, '--clean-first', '--target', 'sc411_demo')

$extracted = Join-Path $deps 'demo-zip-verify'
$pythonExtracted = Join-Path $deps 'demo-python-zip-verify'
Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $package, $extracted, $pythonPackage, $pythonExtracted
New-Item -ItemType Directory -Force $package, "$package/licenses" | Out-Null
$files = @(
    "$build/sc411_demo.exe",
    "$mosquitto/bin/mosquitto.dll",
    "$mosquitto/bin/mosquitto_common.dll",
    "$crypto/bin/libcrypto-3-x64.dll",
    "$crypto/bin/libssl-3-x64.dll",
    "$root/examples/python/config.example.json",
    "$root/examples/openapi.json"
)
Copy-Item -LiteralPath $files -Destination $package -Force
Copy-Item -LiteralPath "$root/examples/DEMO.md" -Destination "$package/README.md" -Force
$licenses = @('mosquitto', 'openssl', 'cjson', 'THIRD_PARTY_NOTICES.txt')
foreach ($name in $licenses) {
    $target = "$package/licenses/$name"
    if ((Get-Item -LiteralPath "$stage/licenses/$name").PSIsContainer) {
        New-Item -ItemType Directory -Force $target | Out-Null
        Get-ChildItem -LiteralPath "$stage/licenses/$name" -File | Copy-Item -Destination $target -Force
    } else {
        Copy-Item -LiteralPath "$stage/licenses/$name" -Destination $target -Force
    }
}
$archiveFiles = @($files | ForEach-Object { Join-Path $package (Split-Path $_ -Leaf) })
$archiveFiles += "$package/README.md", "$package/licenses"
Compress-Archive -LiteralPath $archiveFiles -DestinationPath $zip -Force
Expand-Archive -LiteralPath $zip -DestinationPath $extracted -Force

$wheel = @(Get-ChildItem -LiteralPath "$deps/python-wheels" -Filter $sdkWheelName -File)
if ($wheel.Count -ne 1) { throw "Expected one native Python SDK wheel" }
$mqttWheel = @(Get-ChildItem -LiteralPath "$deps/python-wheels" -Filter 'paho_mqtt-*-py3-none-any.whl' -File)
if ($mqttWheel.Count -ne 1) { throw "Expected one Paho MQTT wheel" }
New-Item -ItemType Directory -Force "$pythonPackage/sc411_demo" | Out-Null
Get-ChildItem -LiteralPath "$root/examples/python/sc411_demo" -Filter '*.py' -File |
    Copy-Item -Destination "$pythonPackage/sc411_demo" -Force
Copy-Item -LiteralPath $wheel[0].FullName, $mqttWheel[0].FullName, "$root/examples/python/config.example.json",
    "$root/examples/python/README.md", "$root/examples/openapi.json" -Destination $pythonPackage -Force
$pythonFiles = @('sc411_demo', 'config.example.json', 'README.md', 'openapi.json', $wheel[0].Name, $mqttWheel[0].Name) |
    ForEach-Object { Join-Path $pythonPackage $_ }
Compress-Archive -LiteralPath $pythonFiles -DestinationPath $pythonZip -Force
Expand-Archive -LiteralPath $pythonZip -DestinationPath $pythonExtracted -Force
$demoEnv = Join-Path $deps 'demo-python-verify-venv'
Invoke-Checked $Python @('-m', 'venv', $demoEnv)
$demoPython = Join-Path $demoEnv 'Scripts/python.exe'
Invoke-Checked $demoPython @('-m', 'pip', 'install', '--no-index', '--find-links', $pythonExtracted,
    '--force-reinstall', (Join-Path $pythonExtracted $wheel[0].Name))

$brokerStage = Join-Path $deps 'demo-test-broker'
New-Item -ItemType Directory -Force $brokerStage | Out-Null
Copy-Item -LiteralPath (@("$mosquitto/sbin/mosquitto.exe") + $files[1..4]) -Destination $brokerStage -Force
$broker = "$brokerStage/mosquitto.exe"
$testPath = $env:PATH
try {
    $env:PATH = "$env:SystemRoot/System32;$env:SystemRoot"
    Invoke-Checked $Python @(
        "$root/tests/demo_smoke.py", '--cpp-demo', "$extracted/sc411_demo.exe",
        '--python-module', "$pythonExtracted/sc411_demo/__main__.py", '--python', $demoPython, '--mosquitto', $broker
    )
} finally {
    $env:PATH = $testPath
}
Get-FileHash -Algorithm SHA256 -LiteralPath $zip, $pythonZip
