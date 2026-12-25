<#
  Traduz o executavel da SUA copia do Bloody Roar 4 (NTSC-U, SLUS-20795) para C++. O resultado e uma traducao do
  programa do jogo: fica so no seu PC, nao publique (o .gitignore ja o deixa de fora).
  Uso: powershell -ExecutionPolicy Bypass -File tools\2_gerar_jogo.ps1 -Iso "D:\Bloody Roar 4.iso" [-Recomp caminho\ps2_recomp.exe]
  Sem -Recomp, compila o ps2_recomp.exe (Visual Studio 2022 com C++ e CMake).
  -Continuar: usa o game\output que ja existe (se parou depois da traducao).
#>
param([Parameter(Mandatory)][string]$Iso, [string]$Recomp = '', [switch]$Continuar)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$game = Join-Path $Root 'game'
$runtime = Join-Path $Root 'PS2Recomp\ps2xRuntime'
$runner = Join-Path $runtime 'src\runner'
New-Item -ItemType Directory -Force "$game\iso", "$game\output", "$Root\logs", $runner | Out-Null

& "$PSScriptRoot\iso_extract.ps1" -Iso $Iso -Out "$game\iso" -Only 'SLUS_207.95'
$sha = (Get-FileHash "$game\iso\SLUS_207.95" -Algorithm SHA256).Hash.ToLower()
if ($sha -ne '6d998e509aa036d8a6b20dc8edf7a32f499103e45eddd52626400a6fd155c2cd') {
    throw "Este SLUS_207.95 nao e o da versao americana original (SHA-256 $sha)"
}

$utf8 = New-Object Text.UTF8Encoding $false
if (-not $Continuar) {
    if (-not $Recomp) {
        $build = "$Root\PS2Recomp\out\build"
        $Recomp = "$build\ps2xRecomp\Release\ps2_recomp.exe"
        if (-not (Test-Path $Recomp)) {
            cmake -S "$Root\PS2Recomp" -B $build -G 'Visual Studio 17 2022' -A x64 -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_TEST=OFF `
                -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_RUNTIME=OFF | Out-File "$Root\logs\recomp_configure.log" -Encoding utf8
            if ($LASTEXITCODE) { throw 'cmake falhou: veja logs\recomp_configure.log' }
            cmake --build $build --config Release --target ps2_recomp | Out-File "$Root\logs\recomp_build.log" -Encoding utf8
            if ($LASTEXITCODE) { throw 'a compilacao falhou: veja logs\recomp_build.log' }
        }
    }

    $slash = $Root.Replace('\', '/')
    $toml = [IO.File]::ReadAllText("$game\config\config.toml").Replace('@ROOT@\\game\\config\\', "$slash/game/config/").Replace('@ROOT@', $slash)
    [IO.File]::WriteAllText("$game\config\config.local.toml", $toml, $utf8)
    'traduzindo o executavel (alguns minutos)...'
    & $Recomp "$game\config\config.local.toml" | Out-File "$Root\logs\ps2_recomp.log" -Encoding utf8
    if ($LASTEXITCODE) { throw "ps2_recomp falhou ($LASTEXITCODE): veja logs\ps2_recomp.log" }
}

'copiando e ajustando...'
robocopy "$game\output" $runner *.cpp /NFL /NDL /NJH /NJS /NP /MT:8 | Out-Null
if ($LASTEXITCODE -ge 8) { throw 'a copia falhou' }
Copy-Item "$game\output\*.h" "$runtime\include" -Force
# Leituras do contador COP0 Count atualizam o relogio antes (de fix_cop0_count.ps1 do bloody-roar4-recomp)
$pattern = '(?m)^(\s*)SET_GPR_S32\(ctx, (\d+), \(int32_t\)ctx->cop0_count\);[ \t]*(?=\r?$)'
$fix = '$1{ extern void ps2UpdateCop0Count(R5900Context *); ps2UpdateCop0Count(ctx); SET_GPR_S32(ctx, $2, (int32_t)ctx->cop0_count); }'
$files = @(findstr.exe /M /L /C:"(int32_t)ctx->cop0_count);" "$runner\*.cpp")
foreach ($path in $files) {
    $text = [IO.File]::ReadAllText($path)
    [IO.File]::WriteAllText($path, [regex]::Replace($text, $pattern, $fix), $utf8)
}
"COP0 Count: $($files.Count) arquivos"

# 16:9 que liga e desliga (patch de paul_met para SLUS-20795: lui 0x3FAA -> 0x3FE3 em 0x115768)
$f = "$runner\FUN_001156d8_0x1156d8.cpp"
$c = [IO.File]::ReadAllText($f)
$from = 'SET_GPR_S32(ctx, 1, (int32_t)((uint32_t)16298 << 16));'
if (-not $c.Contains($from)) { throw 'instrucao do widescreen nao encontrada' }
$c = "extern uint32_t g_br4ProjectionHi;`n" + $c.Replace($from, 'SET_GPR_S32(ctx, 1, (int32_t)((uint32_t)g_br4ProjectionHi << 16)); // 16:9 = 0x3FE3 (paul_met)')
[IO.File]::WriteAllText($f, $c, $utf8)
Copy-Item "$game\overrides\bloody_roar4_overrides.cpp" $runner -Force
"pronto: $((Get-ChildItem $runner -Filter *.cpp).Count) arquivos. Proximo: tools\3_compilar.ps1"
