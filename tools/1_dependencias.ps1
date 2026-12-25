<#
  Baixa as bibliotecas de terceiros em deps\ e aplica o ajuste de Android do raylib. Precisa de git.
  Uso: powershell -ExecutionPolicy Bypass -File tools\1_dependencias.ps1
#>
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$deps = Join-Path $Root 'deps'
New-Item -ItemType Directory -Force $deps | Out-Null
$list = @(
    @('raylib',        'https://github.com/raysan5/raylib.git',          '5.5'),
    @('elfio',         'https://github.com/serge1/ELFIO.git',            'Release_3.12'),
    @('fmt',           'https://github.com/fmtlib/fmt.git',              '12.1.0'),
    @('toml11',        'https://github.com/ToruNiina/toml11.git',        'v4.4.0'),
    @('nlohmann_json', 'https://github.com/nlohmann/json.git',           'v3.11.3'),
    @('sse2neon',      'https://github.com/DLTcollab/sse2neon.git',      '92f6de174717aef09033ad21568d5bb9e5470404')
)
foreach ($d in $list) {
    $dir = Join-Path $deps $d[0]
    if (Test-Path "$dir\.git") { "$($d[0]): ok"; continue }
    git clone --quiet -c core.autocrlf=false $d[1] $dir
    if ($LASTEXITCODE) { throw "git clone falhou: $($d[1])" }
    git -C $dir -c advice.detachedHead=false checkout --quiet $d[2]
    if ($LASTEXITCODE) { throw "versao nao encontrada: $($d[0]) $($d[2])" }
    "$($d[0]): $($d[2])"
}
$raylib = Join-Path $deps 'raylib'
if (-not (Select-String -Path "$raylib\src\platforms\rcore_android.c" -Pattern 'AMOTION_EVENT_AXIS_LTRIGGER' -Quiet)) {
    git -C $raylib apply --ignore-whitespace "$Root\patches\raylib-5.5-android.patch"
    if ($LASTEXITCODE) { throw 'o patch do raylib nao aplicou' }
    'raylib: patch aplicado'
}
