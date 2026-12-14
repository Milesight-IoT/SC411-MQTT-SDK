param([string]$Python = "python")

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/..").Path
$deps = Join-Path $root 'build/independent'
$stage = Join-Path $deps 'install'
$crypto = (Get-Content -Raw -LiteralPath "$stage/manifest.json" | ConvertFrom-Json).openssl_root
if (-not $crypto -or -not (Test-Path -LiteralPath $crypto)) {
    $crypto = Join-Path $deps 'openssl-prefix'
}
$native = Join-Path $deps 'sdk'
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
$cmake = (Get-Command cmake.exe -ErrorAction Stop).Source
$ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
$Python = (Get-Command $Python -ErrorAction Stop).Source

function Invoke-Checked([string]$Program, [string[]]$Argument) {
    & $Program @Argument
    if ($LASTEXITCODE -ne 0) { throw "$Program returned $LASTEXITCODE" }
}

function Find-Artifact([string]$Directory, [string]$Name) {
    $files = @(Get-ChildItem -LiteralPath $Directory -Recurse -File -Filter $Name)
    if ($files.Count -ne 1) { throw "Expected one $Name in $Directory; found $($files.Count)" }
    $files[0].FullName
}

$mosquitto = Join-Path $stage 'mosquitto'
$cjson = Join-Path $stage 'cjson'
$broker = Find-Artifact $mosquitto 'mosquitto.exe'
$openssl = Find-Artifact "$crypto/bin" 'openssl.exe'
$runtimeFiles = @(
    (Find-Artifact $mosquitto 'mosquitto.dll')
    (Find-Artifact $mosquitto 'mosquitto_common.dll')
    (Find-Artifact "$crypto/bin" 'libcrypto-3-x64.dll')
    (Find-Artifact "$crypto/bin" 'libssl-3-x64.dll')
)
$env:PATH = (($runtimeFiles | ForEach-Object { Split-Path $_ } | Select-Object -Unique) -join ';') + ';' + $env:PATH

$flags = @(
    '-DSC411_MQTT_SDK_USE_LOCAL_DEPS=ON'
    "-DSC411_MQTT_SDK_MOSQUITTO_ROOT=$mosquitto"
    "-DSC411_MQTT_SDK_MOSQUITTO_LIBRARY=$(Find-Artifact $mosquitto 'mosquitto.lib')"
    "-DSC411_MQTT_SDK_MOSQUITTO_COMMON_LIBRARY=$(Find-Artifact $mosquitto 'mosquitto_common.lib')"
    "-DSC411_MQTT_SDK_CJSON_ROOT=$cjson"
    "-DSC411_MQTT_SDK_CJSON_LIBRARY=$(Find-Artifact $cjson 'cjson.lib')"
    "-DSC411_MQTT_SDK_SQLITE_ROOT=$stage/sqlite"
    "-DSC411_MQTT_SDK_OPENSSL_ROOT=$crypto"
)

Invoke-Checked $cmake (@('-S', $root, '-B', $native, '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=Release', "-DSC411_MQTT_SDK_NATIVE_SMOKE_MOSQUITTO=$broker",
    "-DSC411_MQTT_SDK_NATIVE_SMOKE_OPENSSL=$openssl") + $flags)
Invoke-Checked $cmake @('--build', $native, '--clean-first')
Invoke-Checked $ctest @('--test-dir', $native, '--output-on-failure')
$runner = Join-Path $root 'tests/run_native_smoke.py'
$licenseDir = Join-Path $stage 'licenses'
$versionLine = & $openssl version
if ($LASTEXITCODE -ne 0 -or $versionLine -notmatch '^OpenSSL (\d+\.\d+\.\d+) ') {
    throw 'Cannot determine independent OpenSSL version'
}
$version = $Matches[1]
$sslSource = Join-Path $deps "openssl-$version-src/openssl-$version"
New-Item -ItemType Directory -Force -Path "$licenseDir/openssl" | Out-Null
Copy-Item -LiteralPath "$sslSource/LICENSE.txt" -Destination "$licenseDir/openssl" -Force
if (Test-Path -LiteralPath "$sslSource/NOTICE") {
    Copy-Item -LiteralPath "$sslSource/NOTICE" -Destination "$licenseDir/openssl" -Force
}
@'
SQLite's official core is dedicated to the public domain by its contributors.
https://sqlite.org/copyright.html

The applicable libmosquitto components use the Eclipse Distribution License 1.0.
See the Mosquitto notices for separately licensed third-party components.
'@ | Set-Content -LiteralPath "$licenseDir/THIRD_PARTY_NOTICES.txt" -Encoding utf8

& "$PSScriptRoot/build_python_sdk.ps1" -Python $Python
$wheelPython = Join-Path $deps 'native-python-verify/Scripts/python.exe'
Invoke-Checked $wheelPython @('-m', 'unittest', 'discover', '-s', "$root/tests",
    '-p', 'python_storage_test.py')
$wheelSmoke = @($runner, '--exe', $wheelPython, '--script', "$root/tests/python_smoke.py", '--mosquitto', $broker)
foreach ($case in @('success', 'protocol', 'dual-push', 'aws-s3', 'general')) {
    Write-Host "Python MQTT: $case"
    Invoke-Checked $Python ($wheelSmoke + @('--scenario', $case))
}
foreach ($case in @('success', 'bad-ca', 'bad-hostname', 'https-s3', 'burst')) {
    Write-Host "Python TLS: $case"
    Invoke-Checked $Python ($wheelSmoke + @('--openssl', $openssl, '--scenario', $case))
}
