<#
.SYNOPSIS
    Збирає набір тестових інструментів для 1С-розробника (TestKit) з уже зібраного bin\Release.

.DESCRIPTION
    Нічого не збирає: бере готові exe/dll з -ReleaseDir, дані — лише з файлів, ЗАКОМІЧЕНИХ у
    tests/data (git ls-files). Особисті ключі (local-keys.json) і будь-що незакомічене в набір
    потрапити не можуть.

    Склад і причини — docs/architecture/build-and-packaging.md, розділ про TestKit.

    Чого свідомо немає:
      - iit_verify: працює лише з чужою EUSignCP.dll (АТ «ІІТ»), яку ми не поширюємо;
      - *_selftest, *_native_host: харнеси гейта, не інструменти для тесту з 1С.

    Будь-який відсутній обов'язковий файл - ПОМИЛКА (exit 1), а не попередження: реліз
    збирається на машині, де є все (1С, UAPKI, тести), тож пропуск означає поломку збірки.

    Емулятори ДПС і підписів шукають тест-дані за шляхом, впаяним під час компіляції
    (HOST_DATA_DIR = тека репозиторію). На чужій машині його немає, тому кожен із них
    запускається через .cmd, що передає --data з теки набору. Каталог провайдерів НКІ
    за замовчуванням - тека exe, тож cm-pkcs12_<arch>.dll лежить поруч.

.PARAMETER ReleaseDir
    Тека з артефактами збірки (за замовчуванням bin\Release поруч зі скриптом).

.PARAMETER Version
    Повна версія компоненти (3.3.0.240) - іде в README і в посилання на документацію тегу.

.PARAMETER OutFile
    Шлях до ZIP. За замовчуванням <ReleaseDir>\SimplyAddinConnect-TestKit.zip.

.PARAMETER Smoke
    Після пакування розпакувати набір у тимчасову теку й прогнати --self-test обох
    UAPKI-емуляторів з КОПІЇ (не з bin\Release), обидві архітектури. Доводить, що набір
    самодостатній: провайдер і тест-дані знаходяться без репозиторію.
#>
[CmdletBinding()]
param(
    [string]$ReleaseDir,
    [Parameter(Mandatory = $true)][string]$Version,
    [string]$OutFile,
    [switch]$Smoke
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Fail ($msg) { Write-Host "`nПОМИЛКА TestKit: $msg" -ForegroundColor Red; exit 1 }
function Write-Ok ($msg) { Write-Host "    OK: $msg" -ForegroundColor Green }

$root = Split-Path $PSScriptRoot -Parent
if (-not $ReleaseDir) { $ReleaseDir = Join-Path $root 'bin\Release' }
if (-not $OutFile)    { $OutFile    = Join-Path $ReleaseDir 'SimplyAddinConnect-TestKit.zip' }
$tag = "v$Version"
$docBase = "https://github.com/VSydorenko/SimplyAddinConnect/blob/$tag/docs/integration-1c"

$archs = @('x64', 'x86')

# Склад: тека набору -> exe-базові імена; ПОТРЕБУЄ UAPKI -> провайдер і дані поруч.
$tools = @(
    @{ Dir = 'ecr-terminal';      Exe = 'ecr_terminal_emulator';  Uapki = $false },
    @{ Dir = 'label-printer';     Exe = 'label_printer_emulator'; Uapki = $false },
    @{ Dir = 'dps-fiscal-server'; Exe = 'prro_fs_emulator';       Uapki = $true  },
    @{ Dir = 'signature-oracle';  Exe = 'uapki_fiscal_emulator';  Uapki = $true  }
)

# ---- перевірка повноти ДО будь-якого копіювання ----
$missing = @()
foreach ($t in $tools) {
    foreach ($a in $archs) {
        $p = Join-Path $ReleaseDir "$($t.Exe)_$a.exe"
        if (-not (Test-Path $p)) { $missing += $p }
    }
}
foreach ($a in $archs) {
    $p = Join-Path $ReleaseDir "cm-pkcs12_$a.dll"
    if (-not (Test-Path $p)) { $missing += $p }
}
$epf = Join-Path $ReleaseDir 'SimplyAddinConnect.epf'
if (-not (Test-Path $epf)) { $missing += $epf }
$notices = Join-Path $root 'THIRD-PARTY-NOTICES.md'
if (-not (Test-Path $notices)) { $missing += $notices }
if ($missing.Count -gt 0) {
    Fail ("бракує файлів:`n  " + ($missing -join "`n  "))
}

# Дані — лише закомічене. Перелік бере git, а не файлова система.
Push-Location $root
try {
    # Службові файли git (.gitattributes тощо) у набір не кладемо.
    $dataFiles = @(git ls-files -- 'tests/data/certs' 'tests/data/test-diia.p12' 'tests/data/prro_fs' |
                   Where-Object { (Split-Path $_ -Leaf) -notlike '.*' })
} finally { Pop-Location }
if (-not ($dataFiles -contains 'tests/data/test-diia.p12')) { Fail 'tests/data/test-diia.p12 не закомічено' }
if (-not ($dataFiles | Where-Object { $_ -like 'tests/data/certs/*' })) { Fail 'tests/data/certs порожній у git' }

# ---- складання ----
$stage = Join-Path ([System.IO.Path]::GetTempPath()) ("sac_kit_" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $stage | Out-Null
try {
    foreach ($t in $tools) {
        $dir = Join-Path $stage $t.Dir
        New-Item -ItemType Directory -Path $dir | Out-Null
        foreach ($a in $archs) {
            Copy-Item (Join-Path $ReleaseDir "$($t.Exe)_$a.exe") $dir
            if ($t.Uapki) {
                Copy-Item (Join-Path $ReleaseDir "cm-pkcs12_$a.dll") $dir
                # ASCII-only: cmd.exe читає .cmd у кодовій сторінці OEM.
                $cmd = "@echo off`r`n" +
                       "rem Launch with test data from this kit (compiled-in default points to the repo).`r`n" +
                       "`"%~dp0$($t.Exe)_$a.exe`" --data `"%~dp0data`" %*`r`n"
                [System.IO.File]::WriteAllText((Join-Path $dir "run_$a.cmd"), $cmd, [System.Text.Encoding]::ASCII)
            }
        }
        if ($t.Uapki) {
            $data = Join-Path $dir 'data'
            New-Item -ItemType Directory -Path (Join-Path $data 'crls') -Force | Out-Null
            foreach ($f in $dataFiles) {
                $rel = $f.Substring('tests/data/'.Length)
                $dst = Join-Path $data ($rel -replace '/', '\')
                New-Item -ItemType Directory -Path (Split-Path $dst -Parent) -Force | Out-Null
                Copy-Item (Join-Path $root ($f -replace '/', '\')) $dst
            }
        }
    }
    $oneC = Join-Path $stage '1c'
    New-Item -ItemType Directory -Path $oneC | Out-Null
    Copy-Item $epf $oneC
    Copy-Item $notices $stage

    $readme = @"
# SimplyAddinConnect $Version — тестові інструменти

Набір для перевірки компоненти з 1С без справжнього обладнання й без сервера ДПС.
Кожна програма є у двох варіантах: ``_x64`` і ``_x86``. Обирайте той, що відповідає
розрядності клієнта 1С.

| Тека | Що це | Як запускати | Опис |
|---|---|---|---|
| ``ecr-terminal/`` | емулятор платіжного термінала ПриватБанку (JSON по TCP) | ``ecr_terminal_emulator_x64.exe [port]`` (за замовчуванням 2000); команди — у консолі, ``help`` | [ecr-privatjson.md]($docBase/ecr-privatjson.md), розділ 6 |
| ``label-printer/`` | емулятор принтера етикеток, захоплює ZPL | ``label_printer_emulator_x64.exe [port]`` | [label_printer.md]($docBase/label_printer.md), розділ 8 |
| ``dps-fiscal-server/`` | імітація фіскального сервера ДПС зі станом і керованими збоями | ``run_x64.cmd [port]`` (за замовчуванням 8099; адреса ``http://127.0.0.1:8099/fs``) | [uapki.md]($docBase/uapki.md), розділ 9.2 |
| ``signature-oracle/`` | HTTP-оракул ЕЦП: перевіряє підпис із 1С і повертає підписану квитанцію | ``run_x64.cmd [port]`` (за замовчуванням 8099) | [uapki.md]($docBase/uapki.md), розділ 9.1 |
| ``1c/`` | тестова зовнішня обробка з кнопками під усі компоненти | відкрити в 1С | — |

Емулятори ДПС і підписів запускайте **через ``run_x64.cmd`` / ``run_x86.cmd``**. Файл
запуску передає тестові дані з теки ``data/`` поруч. Якщо запустити exe напряму, він
шукатиме дані за шляхом машини, на якій його зібрано, і не знайде їх. Бібліотека
провайдера ``cm-pkcs12_*.dll`` мусить лежати поруч з exe. Набір можна копіювати в будь-яку
теку цілими підтеками.

Ключ ``data/test-diia.p12`` — **тестовий**, пароль ``testpassword``. Для бойових
документів він непридатний.
"@
    [System.IO.File]::WriteAllText((Join-Path $stage 'README.md'), $readme, (New-Object System.Text.UTF8Encoding($false)))

    if (Test-Path $OutFile) { Remove-Item $OutFile -Force }
    Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $OutFile -Force
    Write-Ok "TestKit: $OutFile"
}
finally {
    Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
}

# ---- smoke: набір працює без репозиторію ----
if ($Smoke) {
    # Нативні exe можуть писати в stderr: у Windows PowerShell 5.1 за 'Stop' перенаправлений
    # stderr нативної програми стає завершальною помилкою (NativeCommandError) і зупинив би
    # скрипт хибно-червоним. Рішення тут приймаємо лише за $LASTEXITCODE.
    $ErrorActionPreference = 'Continue'
    $probe = Join-Path ([System.IO.Path]::GetTempPath()) ("sac_kit_smoke_" + [guid]::NewGuid().ToString('N').Substring(0, 8))
    Expand-Archive -Path $OutFile -DestinationPath $probe -Force
    try {
        foreach ($t in ($tools | Where-Object { $_.Uapki })) {
            foreach ($a in $archs) {
                $cmd = Join-Path $probe "$($t.Dir)\run_$a.cmd"
                & cmd.exe /c "`"$cmd`" --self-test" | Out-Host
                if ($LASTEXITCODE -ne 0) { Fail "$($t.Dir) $a --self-test з набору: код $LASTEXITCODE" }
                Write-Ok "$($t.Dir) $a --self-test з копії набору"
            }
            # Контроль, що вміє впасти: на машині збірки впаяний HOST_DATA_DIR ІСНУЄ, тож
            # зелений прогін сам по собі не доводить, що дані беруться з набору. З порожньою
            # текою даних емулятор мусить упасти — інакше --data ігнорується.
            $empty = Join-Path $probe "_empty_data_$($t.Dir)"
            New-Item -ItemType Directory -Path $empty | Out-Null
            & (Join-Path $probe "$($t.Dir)\$($t.Exe)_x64.exe") --data $empty --self-test *> $null
            if ($LASTEXITCODE -eq 0) { Fail "$($t.Dir): з порожнім --data self-test зелений — дані беруться не з набору" }
            Write-Ok "$($t.Dir): з порожнім --data падає (код $LASTEXITCODE) — дані беруться з набору"
        }
    }
    finally {
        Remove-Item $probe -Recurse -Force -ErrorAction SilentlyContinue
    }
}
exit 0
