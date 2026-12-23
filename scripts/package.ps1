# Arma el paquete de release en dist/: tests, APK, exe, zip y SHA-256.
#   .\scripts\package.ps1 [-BuildDir <carpeta de CMake>]
#
# Firma (opcional; sin la del APK el paquete sale marcado NO-PUBLICAR):
#   APK: SIDEGLASS_KEYSTORE, SIDEGLASS_KEYSTORE_PASSWORD, SIDEGLASS_KEY_ALIAS, SIDEGLASS_KEY_PASSWORD
#        (o android/keystore.properties).
#   Exe: SIDEGLASS_SIGN_THUMBPRINT, huella de un certificado del almacén de Windows.
param([string]$BuildDir = "")

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $root "host\build" }
$version = (Get-Content (Join-Path $root "VERSION") -TotalCount 1).Trim()

function Invoke-Checked([string]$exe, [string[]]$arguments) {
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "Falló: $exe $($arguments -join ' ') (código $LASTEXITCODE)" }
}

if (-not $env:JAVA_HOME -or $env:JAVA_HOME -notmatch "17") {
    $jdk = Get-ChildItem "C:\Program Files\Microsoft" -Directory -Filter "jdk-17*" -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($jdk) { $env:JAVA_HOME = $jdk.FullName }
}

# 1. Tests del host (también generan el ejecutable que usa el test de interoperabilidad de Kotlin).
Invoke-Checked cmake @("-S", (Join-Path $root "host"), "-B", $BuildDir, "-G", "Visual Studio 17 2022", "-A", "x64")
Invoke-Checked cmake @("--build", $BuildDir, "--config", "Release", "--target", "sideglass_tests")
Invoke-Checked ctest @("--test-dir", $BuildDir, "-C", "Release", "--output-on-failure")

# 2. Android: tests, lint y APKs.
$apkDir = Join-Path $root "android\app\build\outputs\apk"
if (Test-Path "$apkDir\release") { Remove-Item "$apkDir\release" -Recurse -Force }
$env:SIDEGLASS_INTEROP_EXE = Join-Path $BuildDir "Release\sideglass_tests.exe"
Invoke-Checked (Join-Path $root "android\gradlew.bat") @(
    "-p", (Join-Path $root "android"), "--console=plain",
    "testDebugUnitTest", "lintDebug", "assembleDebug", "assembleRelease")

$releaseApk = "$apkDir\release\app-release.apk"
$apkSigned = Test-Path $releaseApk
$apk = if ($apkSigned) { $releaseApk } else { "$apkDir\debug\app-debug.apk" }

# 3. Exe. El APK va suelto en el zip: así se puede borrar después de instalarlo.
Invoke-Checked cmake @("-S", (Join-Path $root "host"), "-B", $BuildDir, "-DSIDEGLASS_APK=$($apk -replace '\\','/')",
    "-DSIDEGLASS_TEST_DOWNLOADS=")
Invoke-Checked cmake @("--build", $BuildDir, "--config", "Release", "--target", "SideGlass")
$exe = Join-Path $BuildDir "Release\SideGlass.exe"

# 4. Juntar en dist/ (se vacía: solo queda lo de esta corrida).
$dist = Join-Path $root "dist"
if (Test-Path $dist) { Remove-Item $dist -Recurse -Force }
$stage = Join-Path $dist "SideGlass"
New-Item -ItemType Directory -Path $stage -Force | Out-Null
Copy-Item $exe $stage
Copy-Item $apk (Join-Path $stage "SideGlass.apk")
foreach ($f in "README.md", "CHANGELOG.md", "LICENSE", "THIRD_PARTY_NOTICES.md") {
    Copy-Item (Join-Path $root $f) $stage
}

$exeSigned = $false
if ($env:SIDEGLASS_SIGN_THUMBPRINT) {
    $signtool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" |
        Sort-Object FullName | Select-Object -Last 1
    if (-not $signtool) { throw "No encontré signtool.exe (Windows SDK)." }
    Invoke-Checked $signtool.FullName @("sign", "/sha1", $env:SIDEGLASS_SIGN_THUMBPRINT, "/fd", "SHA256",
        "/tr", "http://timestamp.digicert.com", "/td", "SHA256", (Join-Path $stage "SideGlass.exe"))
    $exeSigned = $true
}

# Sin la firma del APK no se publica: la versión siguiente no se podría instalar encima.
# Sin la del exe sí: Windows solo muestra el aviso de SmartScreen.
$mark = if ($apkSigned) { "" } else { "-NO-PUBLICAR" }
$apkName = if ($apkSigned) { "SideGlass-$version.apk" } else { "SideGlass-$version-debug.apk" }
Copy-Item $apk (Join-Path $dist $apkName)
# Sueltos además de en el zip: quien baja solo el APK también los recibe.
foreach ($f in "LICENSE", "THIRD_PARTY_NOTICES.md") { Copy-Item (Join-Path $root $f) $dist }

if (-not $apkSigned) {
    $warning = "ESTE PAQUETE NO ESTÁ LISTO PARA PUBLICAR: la app Android es de depuración (firmada con la clave de debug de esta máquina)."
    Set-Content (Join-Path $stage "AVISO-NO-PUBLICAR.txt") $warning -Encoding utf8
    Write-Warning $warning
}
if (-not $exeSigned) {
    Set-Content (Join-Path $stage "LEEME-SMARTSCREEN.txt") -Encoding utf8 -Value @(
        "SideGlass.exe todavía no tiene firma digital, así que Windows puede mostrar un aviso azul de SmartScreen.",
        "Para abrirlo: «Más información» y después «Ejecutar de todas formas».",
        "Podés comprobar la descarga comparándola con SHA256SUMS.txt.")
    Write-Warning "SideGlass.exe no tiene firma digital: Windows va a mostrar un aviso de SmartScreen."
}

$zip = Join-Path $dist "SideGlass-$version-windows-x64$mark.zip"
Compress-Archive -Path "$stage\*" -DestinationPath $zip -Force
Remove-Item $stage -Recurse -Force

$sums = Get-ChildItem $dist -File | ForEach-Object {
    "$((Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower())  $($_.Name)"
}
[System.IO.File]::WriteAllLines((Join-Path $dist "SHA256SUMS.txt"), [string[]]$sums)
Get-ChildItem $dist | Select-Object Name, Length
$sums
