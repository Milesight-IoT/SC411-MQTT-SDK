param(
  [Parameter(Mandatory = $true)][string]$MosquittoRoot,
  [Parameter(Mandatory = $true)][string]$SqliteRoot,
  [Parameter(Mandatory = $true)][string]$CJsonRoot,
  [Parameter(Mandatory = $true)][string]$OpenSSLRoot,
  [string]$BuildDir = "build/windows-msvc-local"
)

$ErrorActionPreference = "Stop"
$repo = (Resolve-Path (Join-Path $PSScriptRoot ".."))
cmake -S $repo -B (Join-Path $repo $BuildDir) -G Ninja `
  -DSC411_MQTT_SDK_USE_LOCAL_DEPS=ON `
  -DSC411_MQTT_SDK_MOSQUITTO_ROOT=$MosquittoRoot `
  -DSC411_MQTT_SDK_SQLITE_ROOT=$SqliteRoot `
  -DSC411_MQTT_SDK_CJSON_ROOT=$CJsonRoot `
  -DSC411_MQTT_SDK_OPENSSL_ROOT=$OpenSSLRoot
