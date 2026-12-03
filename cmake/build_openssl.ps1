[CmdletBinding()]
param(
    [string]$Version = '3.5.10',
    [string]$Sha256 = '809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03',
    [string]$PerlPath = '',
    [string]$VsInstallPath = '',
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'

$sdkRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$independentRoot = Join-Path $sdkRoot 'build\independent'
$sourceArchive = Join-Path $independentRoot "openssl-$Version.tar.gz"
$sourceParent = Join-Path $independentRoot "openssl-$Version-src"
$sourceRoot = Join-Path $sourceParent "openssl-$Version"
$installRoot = Join-Path $independentRoot 'openssl-prefix'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsRoot = if ($VsInstallPath) {
    $VsInstallPath
} elseif ($env:VSINSTALLDIR) {
    $env:VSINSTALLDIR.TrimEnd('\', '/')
} elseif (Test-Path -LiteralPath $vswhere) {
    (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1)
} else {
    ''
}
if (-not $vsRoot -or -not (Test-Path -LiteralPath $vsRoot)) {
    throw 'Visual Studio C++ x64 installation not found. Pass -VsInstallPath or run from an MSVC x64 developer shell.'
}
$vcvars = Join-Path $vsRoot 'VC\Auxiliary\Build\vcvars64.bat'
$localStrawberryPerl = Join-Path $independentRoot 'strawberry\perl\bin\perl.exe'
$perl = if ($PerlPath) { $PerlPath } elseif (Test-Path $localStrawberryPerl) { $localStrawberryPerl } else { 'C:\Program Files\Git\usr\bin\perl.exe' }
$nmake = Get-ChildItem (Join-Path $vsRoot 'VC\Tools\MSVC') -Recurse -Filter nmake.exe -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match 'Hostx64\\x64' } | Select-Object -First 1
$rc = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter rc.exe -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match '\\x64\\rc.exe$' } | Select-Object -Last 1
$tar = (Get-Command tar.exe -ErrorAction Stop).Source

if (-not (Test-Path $vcvars)) { throw "MSVC x64 environment script not found: $vcvars" }
if (-not (Test-Path $perl)) {
    throw "Perl not found. Provide Strawberry Perl at $localStrawberryPerl or Git for Windows Perl."
}
if ($null -eq $nmake) { throw 'MSVC x64 nmake.exe not found.' }
if ($null -eq $rc) { throw 'Windows SDK x64 rc.exe not found.' }
New-Item -ItemType Directory -Force -Path $independentRoot | Out-Null

$archiveUrl = "https://github.com/openssl/openssl/releases/download/openssl-$Version/openssl-$Version.tar.gz"
if (-not (Test-Path $sourceArchive)) {
    Write-Host "Downloading $archiveUrl"
    & curl.exe -L --fail --silent --show-error --output $sourceArchive $archiveUrl
    if ($LASTEXITCODE -ne 0) { throw "OpenSSL source download failed with exit code $LASTEXITCODE" }
}

$actualSha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $sourceArchive).Hash.ToLowerInvariant()
if ($actualSha256 -ne $Sha256.ToLowerInvariant()) {
    throw "OpenSSL source SHA-256 mismatch. Expected $Sha256, got $actualSha256"
}

if (-not (Test-Path (Join-Path $sourceRoot 'Configure'))) {
    New-Item -ItemType Directory -Force -Path $sourceParent | Out-Null
    & $tar -xzf $sourceArchive -C $sourceParent
    if ($LASTEXITCODE -ne 0) { throw "OpenSSL source extraction failed with exit code $LASTEXITCODE" }
}

$nasm = Get-Command nasm.exe -ErrorAction SilentlyContinue
$configureOptions = 'shared'
if ($null -eq $nasm) {
    $configureOptions += ' no-asm'
    Write-Host 'NASM not found; configuring OpenSSL with no-asm.'
} else {
    Write-Host "Using NASM: $($nasm.Source)"
}

New-Item -ItemType Directory -Force -Path $installRoot | Out-Null

$perlDir = Split-Path -Parent $perl
$nmakeDir = Split-Path -Parent $nmake.FullName
$rcDir = Split-Path -Parent $rc.FullName
$command = @(
    "call `"$vcvars`"",
    "set `"PATH=$perlDir;$nmakeDir;$rcDir;%PATH%`"",
    "cd /d `"$sourceRoot`"",
    "perl Configure VC-WIN64A $configureOptions --prefix=`"$installRoot`" --openssldir=`"$(Join-Path $installRoot 'ssl')`"",
    'nmake build_libs apps\openssl.exe',
    $(if ($SkipTests) { $null } else { 'nmake test' })
) | Where-Object { $_ }
$commandLine = $command -join ' && '
Write-Host "Building OpenSSL $Version for MSVC x64"
& cmd.exe /d /s /c $commandLine
if ($LASTEXITCODE -ne 0) { throw "OpenSSL build/install failed with exit code $LASTEXITCODE" }

New-Item -ItemType Directory -Force -Path (Join-Path $installRoot 'bin'), (Join-Path $installRoot 'lib'), (Join-Path $installRoot 'include'), (Join-Path $installRoot 'licenses\openssl') | Out-Null
Copy-Item (Join-Path $sourceRoot 'include\openssl') (Join-Path $installRoot 'include') -Recurse -Force
Copy-Item (Join-Path $sourceRoot 'libcrypto.lib'), (Join-Path $sourceRoot 'libssl.lib'), (Join-Path $sourceRoot 'libcrypto_static.lib'), (Join-Path $sourceRoot 'libssl_static.lib') (Join-Path $installRoot 'lib') -Force
Copy-Item (Join-Path $sourceRoot 'libcrypto-3-x64.dll'), (Join-Path $sourceRoot 'libssl-3-x64.dll') (Join-Path $installRoot 'bin') -Force
if (Test-Path (Join-Path $sourceRoot 'apps\openssl.exe')) { Copy-Item (Join-Path $sourceRoot 'apps\openssl.exe') (Join-Path $installRoot 'bin') -Force }
Copy-Item (Join-Path $sourceRoot 'LICENSE.txt') (Join-Path $installRoot 'licenses\openssl') -Force

$required = @(
    (Join-Path $installRoot 'lib\libcrypto.lib'),
    (Join-Path $installRoot 'lib\libssl.lib'),
    (Join-Path $installRoot 'bin\libcrypto-3-x64.dll'),
    (Join-Path $installRoot 'bin\libssl-3-x64.dll'),
    (Join-Path $installRoot 'include\openssl\ssl.h')
)
foreach ($path in $required) {
    if (-not (Test-Path $path)) { throw "OpenSSL install output missing: $path" }
}

Write-Host "OpenSSL $Version installed at $installRoot"
Write-Host "Source archive SHA-256: $actualSha256"
Write-Host "Source license: $(Join-Path $sourceRoot 'LICENSE.txt')"
Get-ChildItem -LiteralPath (Join-Path $installRoot 'bin') -Filter '*.dll' | Select-Object -ExpandProperty FullName
Get-ChildItem -LiteralPath (Join-Path $installRoot 'lib') -Filter '*.lib' | Select-Object -ExpandProperty FullName
