<#
  Compila a biblioteca arm64 (cerca de 1 hora na primeira vez em um PC de 4 nucleos) e gera o APK em
  android\app\build\outputs\apk\release\app-release.apk
  Precisa: Android SDK com NDK 27.3.13750724 e plataforma 34, JDK 17 ou 21 (JAVA_HOME), CMake e Ninja no PATH.
  Uso: powershell -ExecutionPolicy Bypass -File tools\3_compilar.ps1 [-Jobs 3] [-SoConfigurar]
  -Jobs: conte uns 1,5 a 2 GB de memoria por compilador.
#>
param([int]$Jobs = 2, [string]$Sdk = $(if ($env:ANDROID_HOME) { $env:ANDROID_HOME } else { "$env:LOCALAPPDATA\Android\Sdk" }),
      [string]$Ninja = 'ninja', [switch]$SoConfigurar)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$slash = $Root.Replace('\', '/')
$ndk = "$Sdk\ndk\27.3.13750724"
if (-not (Test-Path $ndk)) { throw "NDK 27.3.13750724 nao encontrado em $Sdk\ndk" }
$ninjaExe = (Get-Command $Ninja).Source
$out = "$Root\out\android"
$d = "$slash/deps"
New-Item -ItemType Directory -Force "$Root\logs" | Out-Null
if (-not (Test-Path "$out\build.ninja")) {
    'configurando (alguns minutos)...'
    cmake -S "$Root\PS2Recomp" -B $out -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninjaExe" `
        "-DCMAKE_TOOLCHAIN_FILE=$ndk\build\cmake\android.toolchain.cmake" `
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static "-DANDROID_CPP_FEATURES=rtti exceptions" `
        -DCMAKE_BUILD_TYPE=Release "-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG" "-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG" `
        "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-Bsymbolic -Wl,--symbol-ordering-file=$slash/tools/hot_order.txt -Wl,--no-warn-symbol-ordering" `
        -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF `
        -DPS2X_ENABLE_SCCACHE=OFF -DPS2X_ENABLE_RUNNER_UNITY_BUILD=ON -DPS2X_RUNNER_UNITY_BUILD_BATCH_SIZE=32 -DPS2X_ENABLE_RUNNER_PCH=ON `
        "-DFETCHCONTENT_SOURCE_DIR_RAYLIB=$d/raylib" "-DFETCHCONTENT_SOURCE_DIR_SSE2NEON=$d/sse2neon" "-DFETCHCONTENT_SOURCE_DIR_ELFIO=$d/elfio" `
        "-DFETCHCONTENT_SOURCE_DIR_FMT=$d/fmt" "-DFETCHCONTENT_SOURCE_DIR_TOML11=$d/toml11" "-DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON=$d/nlohmann_json" `
        -DFETCHCONTENT_FULLY_DISCONNECTED=ON | Out-File "$Root\logs\android_configure.log" -Encoding utf8
    if ($LASTEXITCODE) { throw 'cmake falhou: veja logs\android_configure.log' }
}
if ($SoConfigurar) { 'configurado'; return }
'compilando a biblioteca (veja logs\android_build.log)...'
& $ninjaExe -C $out -j $Jobs ps2EntryRunner | Out-File "$Root\logs\android_build.log" -Encoding utf8
if ($LASTEXITCODE) { throw 'a compilacao falhou: veja logs\android_build.log' }
$jni = "$Root\android\app\src\main\jniLibs\arm64-v8a"
New-Item -ItemType Directory -Force $jni | Out-Null
& "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strip.exe" --strip-unneeded -o "$jni\libps2EntryRunner.so" "$out\ps2xRuntime\libps2EntryRunner.so"
if ($LASTEXITCODE) { throw 'llvm-strip falhou' }
[IO.File]::WriteAllText("$Root\android\local.properties", "sdk.dir=$($Sdk.Replace('\', '/'))`n")
Push-Location "$Root\android"
try { & .\gradlew.bat assembleRelease --no-daemon; if ($LASTEXITCODE) { throw 'o gradle falhou' } } finally { Pop-Location }
"APK: $Root\android\app\build\outputs\apk\release\app-release.apk"
