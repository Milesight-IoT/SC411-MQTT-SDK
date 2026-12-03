[CmdletBinding()]
param(
  [string]$SourceRoot = "$PSScriptRoot/../build/independent/sources",
  [string]$BuildRoot = "$PSScriptRoot/../build/independent/build",
  [string]$InstallRoot = "$PSScriptRoot/../build/independent/install",
  [string]$OpenSSLRoot = "$PSScriptRoot/../build/independent/openssl-prefix"
)

$ErrorActionPreference = 'Stop'
$sourceRoot = [IO.Path]::GetFullPath($SourceRoot)
$buildRoot = [IO.Path]::GetFullPath($BuildRoot)
$installRoot = [IO.Path]::GetFullPath($InstallRoot).Replace('\', '/')
$opensslRoot = [IO.Path]::GetFullPath($OpenSSLRoot).Replace('\', '/')
$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
$ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
if (-not $cmake -or -not $ninja) {
  $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
  $vsInstall = if (Test-Path -LiteralPath $vswhere) {
    (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
  } else { $null }
  if ($vsInstall) {
    $vsCmake = Join-Path $vsInstall 'Common7\IDE\CommonExtensions\Microsoft\CMake'
    if (-not $cmake) { $cmake = Join-Path $vsCmake 'CMake\bin\cmake.exe' }
    if (-not $ninja) { $ninja = Join-Path $vsCmake 'Ninja\ninja.exe' }
  }
}
if (-not $cmake -or -not $ninja -or -not (Test-Path $cmake) -or -not (Test-Path $ninja)) { throw 'CMake and Ninja are required. Run from the MSVC x64 developer environment.' }
$env:PATH = ((Split-Path $ninja) + ';' + $env:PATH)

$mosquittoCommit = '99fa50f30e325609394c324c8ff71cfbbe95d8ab'
$cjsonCommit = 'c859b25da02955fef659d658b8f324b5cde87be3'
$sqliteVersion = '3530400'
$sqliteUrl = "https://www.sqlite.org/2026/sqlite-amalgamation-$sqliteVersion.zip"
$sqliteSha256 = '1E71DDF93849C6A6ECF58B827C0692073D2DD7EE40196158068F7B29F422E87D'

function Invoke-Native([string]$File, [string[]]$Arguments) {
  & $File @Arguments
  if ($LASTEXITCODE -ne 0) { throw "Command failed ($LASTEXITCODE): $File $($Arguments -join ' ')" }
}
function Ensure-Source([string]$Path, [string]$Url, [string]$Commit) {
  if (-not (Test-Path "$Path/.git")) { Invoke-Native git @('clone', '--filter=blob:none', $Url, $Path) }
  Invoke-Native git @('-C', $Path, 'fetch', '--depth=1', 'origin', $Commit)
  Invoke-Native git @('-C', $Path, 'checkout', '--detach', $Commit)
}
function Configure-Build([string]$Name, [string]$Source, [string]$Build, [string]$Install, [string[]]$Options) {
  New-Item -ItemType Directory -Force -Path $Build | Out-Null
  Invoke-Native -File $cmake -Arguments (@('-S', $Source, '-B', $Build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_POLICY_VERSION_MINIMUM=3.5', '-DCMAKE_MAKE_PROGRAM=ninja.exe') + $Options)
  Invoke-Native -File $cmake -Arguments @('--build', $Build, '--target', 'install')
}
New-Item -ItemType Directory -Force -Path $sourceRoot, $buildRoot, $installRoot | Out-Null

$cjsonSource = Join-Path $sourceRoot 'cJSON'
$cjsonBuild = Join-Path $buildRoot 'cJSON'
$cjsonInstall = (Join-Path $installRoot 'cjson').Replace('\', '/')
Ensure-Source $cjsonSource 'https://github.com/DaveGamble/cJSON.git' $cjsonCommit
Configure-Build 'cJSON' $cjsonSource $cjsonBuild $cjsonInstall @(
  '-DBUILD_SHARED_LIBS=OFF', '-DENABLE_CJSON_TEST=OFF', '-DENABLE_CJSON_UTILS=OFF',
  '-DENABLE_CJSON_UNINSTALL=OFF', ('-DCMAKE_INSTALL_PREFIX=' + $cjsonInstall)
)

$sqliteInstall = (Join-Path $installRoot 'sqlite').Replace('\', '/')
New-Item -ItemType Directory -Force -Path $sqliteInstall | Out-Null
$sqliteZip = Join-Path $sourceRoot "sqlite-amalgamation-$sqliteVersion.zip"
if (-not (Test-Path $sqliteZip)) { Invoke-WebRequest -Uri $sqliteUrl -OutFile $sqliteZip }
$actualSqliteHash = (Get-FileHash $sqliteZip -Algorithm SHA256).Hash
if ($actualSqliteHash -ne $sqliteSha256) { throw "SQLite archive SHA256 mismatch: $actualSqliteHash" }
$sqliteExtract = Join-Path $buildRoot "sqlite-$sqliteVersion"
if (-not (Test-Path (Join-Path $sqliteExtract "sqlite-amalgamation-$sqliteVersion/sqlite3.c"))) {
  if (Test-Path $sqliteExtract) { throw "SQLite extraction directory is incomplete: $sqliteExtract" }
  Expand-Archive -LiteralPath $sqliteZip -DestinationPath $sqliteExtract
}
Copy-Item -LiteralPath (Join-Path $sqliteExtract "sqlite-amalgamation-$sqliteVersion/sqlite3.c") -Destination $sqliteInstall -Force
Copy-Item -LiteralPath (Join-Path $sqliteExtract "sqlite-amalgamation-$sqliteVersion/sqlite3.h") -Destination $sqliteInstall -Force

if (-not (Test-Path (Join-Path $opensslRoot 'include/openssl/ssl.h'))) {
  throw "OpenSSL prefix is missing: $opensslRoot. Build the independent OpenSSL prefix first."
}
$mosqSource = Join-Path $sourceRoot 'mosquitto'
$mosqBuild = Join-Path $buildRoot 'mosquitto'
$mosqInstall = (Join-Path $installRoot 'mosquitto').Replace('\', '/')
Ensure-Source $mosqSource 'https://github.com/eclipse-mosquitto/mosquitto.git' $mosquittoCommit
Configure-Build 'Mosquitto' $mosqSource $mosqBuild $mosqInstall @(
  '-DWITH_TLS=ON', '-DWITH_BROKER=ON', '-DWITH_CLIENTS=OFF', '-DWITH_APPS=OFF',
  '-DWITH_PLUGINS=OFF', '-DWITH_TESTS=OFF', '-DWITH_DOCS=OFF', '-DWITH_WEBSOCKETS=OFF',
  '-DWITH_SOCKS=OFF', '-DWITH_SRV=OFF', '-DWITH_LIB_CPP=OFF', '-DWITH_STATIC_LIBRARIES=OFF',
  '-DWITH_THREADING=OFF', '-DWITH_TLS_PSK=OFF', '-DWITH_CTRL_SHELL=OFF', '-DWITH_HTTP_API=OFF',
  ('-DCMAKE_INSTALL_PREFIX=' + $mosqInstall), ('-DCMAKE_PREFIX_PATH=' + $cjsonInstall + ';' + $opensslRoot),
  '-DcJSON_DIR=' + (Join-Path $cjsonInstall 'lib/cmake/cJSON'), '-DOPENSSL_ROOT_DIR=' + $opensslRoot
)

$licenseRoot = Join-Path $installRoot 'licenses'
New-Item -ItemType Directory -Force -Path (Join-Path $licenseRoot 'mosquitto'), (Join-Path $licenseRoot 'cjson') | Out-Null
Copy-Item "$mosqSource/LICENSE.txt", "$mosqSource/NOTICE.md", "$mosqSource/edl-v10", "$mosqSource/epl-v20" (Join-Path $licenseRoot 'mosquitto') -Force
Copy-Item "$cjsonSource/LICENSE" (Join-Path $licenseRoot 'cjson') -Force

$manifest = [ordered]@{
  generator = 'Ninja'; configuration = 'Release'; architecture = 'MSVC x64'
  mosquitto_commit = $mosquittoCommit; cjson_commit = $cjsonCommit; sqlite_version = $sqliteVersion
  mosquitto_root = $mosqInstall; cjson_root = $cjsonInstall; sqlite_root = $sqliteInstall; openssl_root = $opensslRoot
  mosquitto_executable = (Join-Path $mosqInstall 'sbin/mosquitto.exe')
  sqlite_archive_sha256 = $actualSqliteHash
  sqlite_sha256 = (Get-FileHash (Join-Path $sqliteInstall 'sqlite3.c') -Algorithm SHA256).Hash
}
$manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $installRoot 'manifest.json') -Encoding UTF8
Write-Output ("Independent dependencies ready: " + $installRoot)
Write-Output ($manifest | ConvertTo-Json -Compress)
