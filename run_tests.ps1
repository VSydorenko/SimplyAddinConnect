<#
    run_tests.ps1 — оркестратор тестування ЕЦП-стеку UAPKI (без 1С).

    Рівні:
      L0  — статичні інваріанти постачання (dumpbin): рівно 3 експорти головної DLL;
            самодостатній провайдер cm-pkcs12 (7 експортів, лише системні залежності);
            python-ctypes smoke provider_info (SKIP, якщо немає python).
      L1  — uapki_selftest.exe: JSON-сценарії напряму через статичне крипто-ядро
            (tests/scenarios/*.json), кожен — окремий процес у тимч. робочому каталозі.
        L0.6 — wire_selftest.exe: device-facing ядро (framer/classifier/DeviceSession
            над LoopbackTransport + TCP-echo смоук). Не залежить від UAPKI —
            збирається завжди при BUILD_TESTS=ON. Задокументовані [SKIP] (напр.
            ComRoundtrip: потрібна пара com0com) — це НЕ FAIL.
        L0.9 — ssi_emulator_selftest.exe: емулятор термінала SSI проти еталона живого прогону.
        L0.10 — acquiring_operation_selftest.exe: життєвий цикл фінансової операції.
        L0.11 — journal_selftest.exe: файл журналу компоненти (місце, частини, чужі файли).
        L0.12 — живі прогони терміналів (python, ОБОВ'ЯЗКОВИЙ: без нього FAIL, бо це єдина звірка консольних
            емуляторів із терміналом): самоперевірка порівняння й польові комплекти проти емуляторів, запис
            яких compare-live-run.py звіряє з еталоном. Три прогони йдуть одночасно.
        L0.13 — hiding_selftest.exe: приховування даних журналу на прикладах tests/data/journal/hiding-cases.json.
        L0.14 — check-hiding-cases.py: ті самі приклади з боку git (python, ОБОВ'ЯЗКОВИЙ: без нього FAIL).
        L0.15 — check-report-args.py: кожен нелітеральний фрагмент повідомлень переглянуто
                (tests/data/journal/report-args.json; python, ОБОВ'ЯЗКОВИЙ: без нього FAIL).
      L2/L3 — native_host.exe: e2e поверх ГОЛОВНОЇ DLL через IComponentBase (кейси 1..4, 6
            і 10 — вибір ключа за сертифікатом у двоключовому контейнері), крос-валідація
            ПРРО (кейс 5) — лише за наявності еталонів, реальні контейнери КНЕДП (кейс 7)
            і купинний jks (кейс 11, доказ зняття пастки 4161 через SELECT_KEY за certId) —
            лише за наявності tests/data/local-keys.json (особистий КЕП, поза git).
            Усі три — SKIP (exit 3), не PASS, якщо вхідних даних немає.
      L4-iit — незалежний арбітр: наш купинний підпис (кейс 8) очима нативної EUSignCP.dll
            (iit_verify_x86.exe — ціль збирається лише в x86, але це ОКРЕМИЙ процес, тож
            запускається й з x64-прогону через WOW64; обидві архітектури лягають у спільний
            bin/Release). SKIP тут буває не через архітектуру, а коли iit_verify_x86.exe
            відсутній або арбітр не піднявся (exit 3 — немає EUSignCP.dll чи сховища довіри).
            Негативний контроль — еталон ЦЗО з ТЕСТОВИМ ЦСК мусить бути ВІДХИЛЕНИЙ саме з
            code=51 ("Сертифікат не знайдено"); без нього зелений позитив може означати, що
            арбітр не піднявся й завжди каже "валідно".

    Запуск:  powershell -ExecutionPolicy Bypass -File run_tests.ps1 [x64|x86] [-NoUapki]
    Дефолт архітектури — x64. Ненульовий код виходу, якщо будь-що впало.

    Режим -NoUapki: збирає/ганяє лише ядро без крипто-стеку (core_selftest L0.5 +
    wire_selftest L0.6). Провайдер (L0.2), L1, L2/L3 та L4-iit → SKIP (не FAIL); збірка
    БЕЗ -DBUILD_WITH_UAPKI=ON. Головна DLL без UAPKI все одно експортує рівно 3
    символи (L0.1 лишається активним).

    Тестові дані (tests/data) — read-only вхід; сценарії пишуть лише в тимч. каталог.
#>

[CmdletBinding()]
param(
    [ValidateSet('x64', 'x86')]
    [string]$Arch = 'x64',
    [switch]$NoUapki
)

$ErrorActionPreference = 'Continue'

# --- У корінь репозиторію (стійкість до cwd) ---
$Root = Split-Path -Parent $MyInvocation.MyCommand.Definition
Set-Location $Root

# --- Похідні від архітектури значення ---
if ($Arch -eq 'x86') { $ArchSuffix = '_x86'; $CmakePlatform = 'Win32' }
else                 { $ArchSuffix = '_x64'; $CmakePlatform = 'x64'   }

$BinRelease   = Join-Path $Root 'bin/Release'
$MainDll      = Join-Path $BinRelease "SimplyAddinConnectWin$ArchSuffix.dll"
$ProviderName = "cm-pkcs12$ArchSuffix"
$ProviderDll  = Join-Path $BinRelease "$ProviderName.dll"
$SelfTestExe  = Join-Path $BinRelease "uapki_selftest$ArchSuffix.exe"
$ProviderContractExe = Join-Path $BinRelease ("provider_contract_selftest" + $ArchSuffix + ".exe")
$NativeHostExe= Join-Path $BinRelease "native_host$ArchSuffix.exe"
$CoreSelftestExe = Join-Path $BinRelease ("core_selftest" + $ArchSuffix + ".exe")
$WireSelftestExe = Join-Path $BinRelease ("wire_selftest" + $ArchSuffix + ".exe")
$EcrSelftestExe  = Join-Path $BinRelease ("ecr_privatjson_selftest" + $ArchSuffix + ".exe")
$SsiSelftestExe  = Join-Path $BinRelease ("ecr_ssijson_selftest" + $ArchSuffix + ".exe")
$SsiEmuSelftestExe = Join-Path $BinRelease ("ssi_emulator_selftest" + $ArchSuffix + ".exe")
$OperationSelftestExe = Join-Path $BinRelease ("acquiring_operation_selftest" + $ArchSuffix + ".exe")
$JournalSelftestExe = Join-Path $BinRelease ("journal_selftest" + $ArchSuffix + ".exe")
$HidingSelftestExe = Join-Path $BinRelease ("hiding_selftest" + $ArchSuffix + ".exe")
$EcrNativeHostExe= Join-Path $BinRelease ("ecr_native_host" + $ArchSuffix + ".exe")
$LabelSelftestExe = Join-Path $BinRelease ("label_printer_selftest" + $ArchSuffix + ".exe")
$LabelNativeHostExe = Join-Path $BinRelease ("label_native_host" + $ArchSuffix + ".exe")
$PrroFsStateExe = Join-Path $BinRelease ("prro_fs_state_selftest" + $ArchSuffix + ".exe")
$PrroFsEmulatorExe = Join-Path $BinRelease ("prro_fs_emulator" + $ArchSuffix + ".exe")
$DataDir      = Join-Path $Root 'tests/data'
$ScenDir      = Join-Path $Root 'tests/scenarios'
# Особистий КЕП розробника (поза git). Оголошено на рівні скрипта, бо на нього посилаються
# деталі SKIP і в блоці L2/L3 (кейс 7), і в L4-iit (кейс 8) — гілки, що виконуються незалежно.
$LocalKeysJson = Join-Path $DataDir 'local-keys.json'

# --- Збір результатів для підсумкової таблиці ---
$Results = New-Object System.Collections.Generic.List[object]
function Add-Result {
    param([string]$Level, [string]$Name, [string]$Status, [string]$Detail = '')
    $Results.Add([pscustomobject]@{ Level = $Level; Name = $Name; Status = $Status; Detail = $Detail })
    $color = switch ($Status) { 'PASS' { 'Green' } 'FAIL' { 'Red' } 'SKIP' { 'Yellow' } 'BLOCKED' { 'Red' } default { 'Gray' } }
    $line = "  [{0,-7}] {1,-4} {2}" -f $Status, $Level, $Name
    if ($Detail) { $line += "  — $Detail" }
    Write-Host $line -ForegroundColor $color
}

function Section([string]$Title) {
    Write-Host ''
    Write-Host "==== $Title ====" -ForegroundColor Cyan
}

$modeLabel = if ($NoUapki) { 'без UAPKI (core+wire)' } else { 'повний (UAPKI L0-L3 + wire L0.6)' }
Write-Host "run_tests: архітектура=$Arch, режим=$modeLabel, корінь=$Root" -ForegroundColor White

# --- Свіжість артефактів: гейт НЕ перезбирає ---
# run_tests ганяє те, що вже лежить у bin/Release. Якщо джерела новіші за головну DLL,
# зелений результат стосується СТАРОГО коду — і це найдорожчий різновид хибно-зеленого:
# він не падає й нічим себе не виявляє. Тому попередження, а не FAIL: прогін на свідомо
# раніше зібраному артефакті — легітимний сценарій (напр. гейт релізу на тому самому ZIP,
# що йде назовні), і забороняти його не можна. Рішення лишається за тим, хто запускає.
if (Test-Path $MainDll) {
    $dllTime = (Get-Item $MainDll).LastWriteTimeUtc
    $srcDirs = @('src', 'tests', 'CMake', 'include') |
        ForEach-Object { Join-Path $Root $_ } | Where-Object { Test-Path $_ }
    $newest = Get-ChildItem -Path $srcDirs -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Extension -in '.cpp', '.h', '.hpp', '.cmake', '.txt' } |
        Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    if ($newest -and $newest.LastWriteTimeUtc -gt $dllTime) {
        $lagMin = [int]([math]::Round(($newest.LastWriteTimeUtc - $dllTime).TotalMinutes))
        Write-Host ''
        Write-Host "УВАГА: джерела новіші за зібрану DLL на $lagMin хв — гейт перевіряє СТАРИЙ код." -ForegroundColor Yellow
        Write-Host ("    найновіше: {0}" -f $newest.FullName.Substring($Root.Length + 1)) -ForegroundColor Yellow
        Write-Host ("    DLL:       {0}" -f $MainDll.Substring($Root.Length + 1)) -ForegroundColor Yellow
        Write-Host "    run_tests НЕ перезбирає. Якщо це не навмисно — спершу build_project.ps1." -ForegroundColor Yellow
        Write-Host ''
    }
}

# =====================================================================
# ЕТАП 0 (L0): статичні інваріанти постачання через dumpbin
# =====================================================================
Section 'ЕТАП 0 (L0): dumpbin-інваріанти постачання'

# --- Пошук dumpbin у VS BuildTools/Community/... ---
$DumpBin = $null
$vsRoots = @(
    "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022",
    "${env:ProgramFiles}\Microsoft Visual Studio\2022"
)
$hostArch = if ($Arch -eq 'x86') { 'Hostx86' } else { 'Hostx64' }
$dumpArch = if ($Arch -eq 'x86') { 'x86' } else { 'x64' }
foreach ($vr in $vsRoots) {
    if (-not (Test-Path $vr)) { continue }
    $cand = Get-ChildItem -Path $vr -Recurse -Filter 'dumpbin.exe' -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\$hostArch\\$dumpArch\\dumpbin\.exe$" } |
            Select-Object -First 1
    if (-not $cand) {
        $cand = Get-ChildItem -Path $vr -Recurse -Filter 'dumpbin.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
    }
    if ($cand) { $DumpBin = $cand.FullName; break }
}

function Get-Exports([string]$dll) {
    # Повертає масив імен експортованих символів
    $out = & $DumpBin /nologo /EXPORTS $dll 2>$null
    $names = @()
    foreach ($ln in $out) {
        # рядок таблиці: "     1    0 00011D90 SymbolName"
        if ($ln -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)\s*$') {
            $names += $Matches[1]
        }
    }
    return $names
}

function Get-Dependents([string]$dll) {
    $out = & $DumpBin /nologo /DEPENDENTS $dll 2>$null
    $deps = @()
    foreach ($ln in $out) {
        if ($ln -match '^\s+(\S+\.dll)\s*$') { $deps += $Matches[1] }
    }
    return $deps
}

if (-not $DumpBin) {
    Add-Result 'L0' 'dumpbin' 'SKIP' 'dumpbin.exe не знайдено (VS BuildTools?) — L0-перевірки експортів пропущено'
}
else {
    Write-Host "  dumpbin: $DumpBin" -ForegroundColor DarkGray

    # --- L0.1: головна DLL — рівно 3 експорти ---
    if (-not (Test-Path $MainDll)) {
        Add-Result 'L0' 'main-dll-exports' 'FAIL' "немає файлу: $MainDll"
    }
    else {
        $exp = Get-Exports $MainDll
        $need = @('GetClassObject', 'DestroyObject', 'GetClassNames')
        $missing = $need | Where-Object { $exp -notcontains $_ }
        $extra   = $exp  | Where-Object { $need -notcontains $_ }
        if ($missing.Count -eq 0 -and $extra.Count -eq 0) {
            Add-Result 'L0' 'main-dll-exports' 'PASS' 'рівно 3: GetClassObject/DestroyObject/GetClassNames'
        }
        else {
            $d = @()
            if ($missing) { $d += "відсутні: $($missing -join ',')" }
            if ($extra)   { $d += "зайві: $($extra -join ',')" }
            Add-Result 'L0' 'main-dll-exports' 'FAIL' ($d -join '; ')
        }
    }

    # --- L0.2: провайдер — 7 обовʼязкових експортів, лише системні залежності ---
    if ($NoUapki) {
        Add-Result 'L0' 'provider-exports' 'SKIP' 'режим -NoUapki: провайдер cm-pkcs12 не збирається'
    }
    elseif (-not (Test-Path $ProviderDll)) {
        Add-Result 'L0' 'provider-exports' 'FAIL' "немає файлу: $ProviderDll"
    }
    else {
        $pexp = Get-Exports $ProviderDll
        $needP = @('provider_info', 'provider_init', 'provider_deinit', 'provider_open',
                   'provider_close', 'block_free', 'bytearray_free')
        $missP = $needP | Where-Object { $pexp -notcontains $_ }
        # захист від витоку символів (CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS/.def-регресія)
        $leak = $pexp | Where-Object { $_ -match '^(uapki|uapkic|uapkif|asn1|ba_|byte_|parson|BA_|EVP_)' }
        if ($missP.Count -eq 0 -and $leak.Count -eq 0) {
            Add-Result 'L0' 'provider-exports' 'PASS' "$($pexp.Count) експортів (7 обовʼязкових на місці, витоку немає)"
        }
        else {
            $d = @()
            if ($missP) { $d += "відсутні: $($missP -join ',')" }
            if ($leak)  { $d += "витік символів: $($leak.Count)" }
            Add-Result 'L0' 'provider-exports' 'FAIL' ($d -join '; ')
        }

        # залежності провайдера — лише системні
        $deps = Get-Dependents $ProviderDll
        $bad = $deps | Where-Object { $_ -match '^(uapki|uapkic|uapkif)' }
        if ($bad.Count -eq 0) {
            Add-Result 'L0' 'provider-imports' 'PASS' "залежності системні: $($deps -join ', ')"
        }
        else {
            Add-Result 'L0' 'provider-imports' 'FAIL' "несистемні залежності: $($bad -join ', ')"
        }
    }
}

# --- L0.3: python ctypes smoke provider_info ---
$python = (Get-Command python -ErrorAction SilentlyContinue)
if (-not $python) { $python = (Get-Command py -ErrorAction SilentlyContinue) }
# Розрядність python має збігатися з архітектурою провайдера: 64-біт python не
# може завантажити 32-біт DLL (WinError 193) — це середовищне обмеження, а не
# дефект провайдера, тож при розбіжності — SKIP, а не FAIL.
$pyBits = $null
# Розрядність python. БЕЗ рядкових літералів у -c: під Windows PowerShell 5.1 (саме нею
# запускається `powershell -File run_tests.ps1`) вкладені подвійні лапки в аргументі
# нативного виклику зʼїдаються, і `struct.calcsize("P")` ламався → $pyBits порожній →
# guard розрядності не спрацьовував і x86-смоук падав WinError 193. c_void_p лапок не має.
if ($python) { $pyBits = "$(& $python.Source -c 'import ctypes;print(ctypes.sizeof(ctypes.c_void_p)*8)' 2>$null)".Trim() }
$wantBits = if ($Arch -eq 'x86') { '32' } else { '64' }
if (-not $python) {
    Add-Result 'L0' 'py-provider_info' 'SKIP' 'python не в PATH'
}
elseif (-not (Test-Path $ProviderDll)) {
    Add-Result 'L0' 'py-provider_info' 'SKIP' "немає провайдера: $ProviderDll"
}
elseif ($pyBits -and ($pyBits -ne $wantBits)) {
    Add-Result 'L0' 'py-provider_info' 'SKIP' "python $pyBits-біт не може завантажити $Arch-провайдер (потрібен $wantBits-біт python)"
}
else {
    $pySmoke = @'
import sys, ctypes, ctypes.util
dll = sys.argv[1]
lib = ctypes.CDLL(dll)
fn = lib.provider_info            # cm_provider_info_f(CM_JSON_PCHAR* out) -> int
fn.restype = ctypes.c_int
fn.argtypes = [ctypes.POINTER(ctypes.c_char_p)]
out = ctypes.c_char_p()
rc = fn(ctypes.byref(out))
info = out.value.decode('utf-8', 'replace') if out.value else ''
if rc != 0:
    print("provider_info rc=%d" % rc); sys.exit(1)
if 'PKCS12' not in info and 'pkcs12' not in info and 'provider' not in info.lower():
    print("provider_info без очікуваного вмісту: %s" % info[:120]); sys.exit(1)
print("provider_info OK: %s" % info[:120])
sys.exit(0)
'@
    $tmpPy = Join-Path ([System.IO.Path]::GetTempPath()) ("prov_smoke_" + [guid]::NewGuid().ToString('N').Substring(0,8) + '.py')
    Set-Content -Path $tmpPy -Value $pySmoke -Encoding UTF8
    $so = & $python.Source $tmpPy $ProviderDll 2>&1
    $ok = ($LASTEXITCODE -eq 0)
    Remove-Item $tmpPy -ErrorAction SilentlyContinue
    if ($ok) { Add-Result 'L0' 'py-provider_info' 'PASS' ("$so".Trim()) }
    else     { Add-Result 'L0' 'py-provider_info' 'FAIL' ("$so".Trim()) }
}

# =====================================================================
# ЕТАП 1 (build): наявність тестових exe; за потреби — конфіг+збірка
# =====================================================================
Section 'ЕТАП 1 (build): тестові виконувані файли'

# У режимі -NoUapki потрібні лише ядрові exe (core+wire); UAPKI-стек не збирається.
if ($NoUapki) {
    $haveExes = (Test-Path $CoreSelftestExe) -and (Test-Path $WireSelftestExe)
    $exeLabel = 'core_selftest.exe та wire_selftest.exe'
}
else {
    $haveExes = (Test-Path $SelfTestExe) -and (Test-Path $NativeHostExe)
    $exeLabel = 'uapki_selftest.exe та native_host.exe'
}
if ($haveExes) {
    Add-Result 'build' 'test-exes' 'PASS' "$exeLabel вже зібрані"
}
else {
    # Список опцій CMake: під -NoUapki НЕ форсуємо BUILD_WITH_UAPKI (провайдер/крипто-ядро
    # свідомо не збираються), лише BUILD_TESTS — core_selftest+wire_selftest збираються завжди.
    $cmakeArgs = @('-S', $Root, '-B', $null, '-A', $CmakePlatform, '-DBUILD_TESTS=ON')
    if (-not $NoUapki) { $cmakeArgs += '-DBUILD_WITH_UAPKI=ON' }
    $buildDir = Join-Path $Root "build_$Arch"
    $cmakeArgs[3] = $buildDir
    $uapkiNote = if ($NoUapki) { 'BUILD_TESTS=ON (без UAPKI)' } else { 'BUILD_WITH_UAPKI=ON, BUILD_TESTS=ON' }
    Write-Host "  Тестові exe відсутні — конфігурую+збираю build_$Arch ($uapkiNote)..." -ForegroundColor Yellow
    & cmake @cmakeArgs | Out-Host
    & cmake --build $buildDir --config Release | Out-Host

    if ($NoUapki) { $haveExes = (Test-Path $CoreSelftestExe) -and (Test-Path $WireSelftestExe) }
    else          { $haveExes = (Test-Path $SelfTestExe) -and (Test-Path $NativeHostExe) }
    if ($haveExes) {
        Add-Result 'build' 'test-exes' 'PASS' 'зібрано'
    }
    else {
        Add-Result 'build' 'test-exes' 'BLOCKED' `
            "exe ($exeLabel) не зʼявилися після збірки. Перевірте, що конфіг пройшов з $uapkiNote і що add_subdirectory(tests) виконався (у виводі CMake має бути 'Test suite enabled')."
    }
}

# =====================================================================
# ЕТАП 0.5 (L0.5): core_selftest — L1-харнес ядра AddInNative (без 1С, без UAPKI)
# Проходить незалежно від -WithUAPKI: не потребує провайдера чи крипто-екзешників.
# =====================================================================
Section 'ЕТАП 0.5 (L0.5): core_selftest ядра'

if (-not (Test-Path $CoreSelftestExe)) {
    Add-Result 'L0.5' 'core_selftest' 'FAIL' `
        "немає core_selftest.exe: $CoreSelftestExe — зберіть з -WithTests (core_selftest збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("core_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $CoreSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $lastLine = ($txt -split "`n" | Where-Object { $_ -match '===' } | Select-Object -Last 1)
        Add-Result 'L0.5' 'core_selftest' 'PASS' ("$lastLine".Trim())
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L0.5' 'core_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.6 (L0.6): wire_selftest — device-facing ядро (framer/classifier/session).
# Не залежить від -WithUAPKI: збирається завжди при BUILD_TESTS=ON. Задокументовані
# [SKIP]-рядки (напр. ComRoundtrip — потрібна пара com0com) — це НЕ FAIL: критерій
# лише exit-код 0 (усі активні CHECK — PASS).
# =====================================================================
Section 'ЕТАП 0.6 (L0.6): wire_selftest device-ядра'

if (-not (Test-Path $WireSelftestExe)) {
    Add-Result 'L0.6' 'wire_selftest' 'FAIL' `
        "немає wire_selftest.exe: $WireSelftestExe — зберіть з -WithTests (wire_selftest збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("wire_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $WireSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    $nSkipLines = ([regex]::Matches($txt, '\[SKIP\]')).Count
    if ($p.ExitCode -eq 0) {
        $lastLine = ($txt -split "`n" | Where-Object { $_ -match '===' } | Select-Object -Last 1)
        $detail = "$lastLine".Trim()
        if ($nSkipLines -gt 0) { $detail += "  (задокументованих SKIP: $nSkipLines)" }
        Add-Result 'L0.6' 'wire_selftest' 'PASS' $detail
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L0.6' 'wire_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.7 (L0.7): ecr_privatjson_selftest — драйвер термінала ПриватБанку
# (кодек/класифікатор/емулятор/transport-e2e). Не залежить від UAPKI: збирається
# завжди при BUILD_TESTS=ON. Критерій — exit-код 0 (усі CHECK — PASS).
# =====================================================================
Section 'ЕТАП 0.7 (L0.7): ecr_privatjson_selftest пілотного драйвера'

if (-not (Test-Path $EcrSelftestExe)) {
    Add-Result 'L0.7' 'ecr_privatjson_selftest' 'FAIL' `
        "немає ecr_privatjson_selftest.exe: $EcrSelftestExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("ecr_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $EcrSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L0.7' 'ecr_privatjson_selftest' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L0.7' 'ecr_privatjson_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.8 (L0.8): ecr_ssijson_selftest — кадрувальник, кодек, класифікатор, суми
# й чек SSI JSON на еталоні живого прогону. Не залежить від UAPKI. Критерій — exit-код 0.
# =====================================================================
Section 'ЕТАП 0.8 (L0.8): ecr_ssijson_selftest кодека SSI JSON'

if (-not (Test-Path $SsiSelftestExe)) {
    Add-Result 'L0.8' 'ecr_ssijson_selftest' 'FAIL' `
        "немає ecr_ssijson_selftest.exe: $SsiSelftestExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("ssi_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $SsiSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L0.8' 'ecr_ssijson_selftest' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L0.8' 'ecr_ssijson_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.9 (L0.9): ssi_emulator_selftest — емулятор термінала SSI проти еталона
# живого прогону і його методи керування. Не залежить від UAPKI. Критерій — exit-код 0.
# =====================================================================
Section 'ЕТАП 0.9 (L0.9): ssi_emulator_selftest емулятора термінала SSI'

if (-not (Test-Path $SsiEmuSelftestExe)) {
    Add-Result 'L0.9' 'ssi_emulator_selftest' 'FAIL' `
        "немає ssi_emulator_selftest.exe: $SsiEmuSelftestExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("ssi_emu_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $SsiEmuSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L0.9' 'ssi_emulator_selftest' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L0.9' 'ssi_emulator_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.10 (L0.10): acquiring_operation_selftest — життєвий цикл фінансової операції
# (слот, покоління, операції з невідомою долею) на підставних портах. Не залежить від UAPKI. Критерій — exit-код 0.
# =====================================================================
Section 'ЕТАП 0.10 (L0.10): acquiring_operation_selftest життєвого циклу операції'

if (-not (Test-Path $OperationSelftestExe)) {
    Add-Result 'L0.10' 'acquiring_operation_selftest' 'FAIL' `
        "немає acquiring_operation_selftest.exe: $OperationSelftestExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("operation_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $OperationSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L0.10' 'acquiring_operation_selftest' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L0.10' 'acquiring_operation_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.11 (L0.11): journal_selftest — файл журналу компоненти. Не залежить від UAPKI.
# [SKIP] — немає прав на мережевий диск, символьне посилання чи заборону ACL; критерій — exit-код 0.
# =====================================================================
Section 'ЕТАП 0.11 (L0.11): journal_selftest журналу компоненти'

if (-not (Test-Path $JournalSelftestExe)) {
    Add-Result 'L0.11' 'journal_selftest' 'FAIL' `
        "немає journal_selftest.exe: $JournalSelftestExe — зберіть з -WithTests (journal_selftest збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("journal_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $JournalSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    $nSkipLines = ([regex]::Matches($txt, '\[SKIP\]')).Count
    if ($p.ExitCode -eq 0) {
        $lastLine = ($txt -split "`n" | Where-Object { $_ -match '===' } | Select-Object -Last 1)
        $detail = "$lastLine".Trim()
        if ($nSkipLines -gt 0) { $detail += "  (задокументованих SKIP: $nSkipLines)" }
        Add-Result 'L0.11' 'journal_selftest' 'PASS' $detail
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L0.11' 'journal_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.12 (L0.12): живі прогони терміналів — порівняння запису й емулятори проти еталонів.
# Польовий комплект проходить сценарій проти консольного емулятора, запис звіряється з прогоном
# справжнього термінала: tools/check-kits.py. Не залежить від UAPKI. Критерій — exit-код 0.
# =====================================================================
Section 'ЕТАП 0.12 (L0.12): емулятори терміналів проти еталонів живих прогонів'

$LiveRuns = @(
    @{ Name = 'live-run-selftest'; Exe = $null; Args = @('scripts/live-run-selftest.py') },
    @{ Name = 'check-kits privat'; Exe = "ecr_terminal_emulator$ArchSuffix.exe"; Args = @('tools/check-kits.py', 'privat') },
    @{ Name = 'check-kits ssi';    Exe = "ssi_terminal_emulator$ArchSuffix.exe"; Args = @('tools/check-kits.py', 'ssi') })
$livePython = (Get-Command python -ErrorAction SilentlyContinue)
if (-not $livePython) { $livePython = (Get-Command py -ErrorAction SilentlyContinue) }
$liveStarted = @()
foreach ($run in $LiveRuns) {
    if (-not $livePython) {
        Add-Result 'L0.12' $run.Name 'FAIL' 'немає python у PATH: без нього нічим звірити емулятори терміналів з еталонами живих прогонів. Встановіть Python 3'
        continue
    }
    $liveArgs = $run.Args
    if ($run.Exe) {
        $exe = Join-Path $BinRelease $run.Exe
        if (-not (Test-Path $exe)) { Add-Result 'L0.12' $run.Name 'FAIL' "немає $exe — зберіть з -WithTests"; continue }
        $liveArgs = $liveArgs + "`"$exe`""
    }
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ('live_run_' + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $livePython.Source -ArgumentList $liveArgs -NoNewWindow -PassThru `
            -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $null = $p.Handle        # без цього ExitCode після WaitForExit порожній
    $liveStarted += @{ Name = $run.Name; Process = $p; Out = $outF }
}
foreach ($run in $liveStarted) {
    $run.Process.WaitForExit()
    $txt = "$(Get-Content -Raw -Encoding UTF8 $run.Out)"
    if ($run.Process.ExitCode -eq 0) {
        Add-Result 'L0.12' $run.Name 'PASS' "усі перевірки пройшли (PASS: $(([regex]::Matches($txt, '(?m)^PASS ')).Count))"
        $txt -split "`n" | Where-Object { $_ -match '^(Немає еталона|Свідома відмінність)' } | ForEach-Object { Write-Host "      $_" -ForegroundColor DarkGray }
    }
    else {
        $fails = [regex]::Matches($txt, '(?ms)^FAIL .*?(?=^PASS |^FAIL |^ЗБОЇВ|\z)') | ForEach-Object { $_.Value.Trim() }
        Add-Result 'L0.12' $run.Name 'FAIL' "exit=$($run.Process.ExitCode) $($fails -join ' | ') $(Get-Content -Raw -Encoding UTF8 "$($run.Out).err")"
    }
    Remove-Item $run.Out, "$($run.Out).err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 0.13 (L0.13) і 0.14 (L0.14): приховування даних журналу - один набір прикладів, C++ і Python.
# ЕТАП 0.15 (L0.15): перелік переглянутих повідомлень - новий нелітеральний аргумент без запису червоніє.
# Не залежать від UAPKI. Без exe, без python, без файла прикладів чи з порожнім cases - FAIL. Критерій - exit-код 0.
# =====================================================================
Section 'ЕТАП 0.13 (L0.13), 0.14 (L0.14), 0.15 (L0.15): приховування даних журналу'

$hidingPython = (Get-Command python -ErrorAction SilentlyContinue)
if (-not $hidingPython) { $hidingPython = (Get-Command py -ErrorAction SilentlyContinue) }
$HidingRuns = @(
    @{ Level = 'L0.13'; Name = 'hiding_selftest'; File = $HidingSelftestExe; Args = @('tests/data/journal/hiding-cases.json')
       Missing = "немає hiding_selftest.exe: $HidingSelftestExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)" },
    @{ Level = 'L0.14'; Name = 'check-hiding-cases'; File = "$($hidingPython.Source)"; Args = @('scripts/check-hiding-cases.py')
       Missing = 'немає python у PATH: приклади приховування з боку git не перевірено. Встановіть Python 3' },
    @{ Level = 'L0.15'; Name = 'check-report-args'; File = "$($hidingPython.Source)"; Args = @('scripts/check-report-args.py')
       Missing = 'немає python у PATH: перелік переглянутих повідомлень не перевірено. Встановіть Python 3' })
foreach ($run in $HidingRuns) {
    $p = $null    # exe, що не запустився, не сміє дістати exit попереднього
    if (-not $run.File -or -not (Test-Path $run.File)) { Add-Result $run.Level $run.Name 'FAIL' $run.Missing; continue }
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ('hiding_' + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $run.File -ArgumentList $run.Args -WorkingDirectory $Root `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = "$(Get-Content -Raw -Encoding UTF8 $outF)"
    $done = ([regex]::Matches($txt, '(?m)^(виконано|expect\.git:) .*$') | ForEach-Object { $_.Value.Trim() }) -join '; '
    if ($p -and $p.ExitCode -eq 0) { Add-Result $run.Level $run.Name 'PASS' $done }
    else {
        $fails = ([regex]::Matches($txt, '(?m)^(\[FAIL\]|FAIL) .*$') | ForEach-Object { $_.Value.Trim() }) -join ' | '
        Add-Result $run.Level $run.Name 'FAIL' "exit=$($p.ExitCode) $done $fails $(Get-Content -Raw -Encoding UTF8 "$outF.err")"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 2-ecr (L2-ecr): ecr_native_host — БПО-фасади еквайрингу через ГОЛОВНУ DLL
# (LoadLibraryW+GetClassObject → IComponentBase) проти in-process емуляторів термінала.
# Не залежить від UAPKI: проходить і в режимі -NoUapki (потребує головну DLL + exe з
# -WithTests). Критерій — exit-код 0 (усі CHECK — PASS).
# =====================================================================
Section 'ЕТАП 2-ecr (L2-ecr): ecr_native_host БПО-фасадів еквайрингу через DLL'

if (-not (Test-Path $MainDll)) {
    Add-Result 'L2-ecr' 'ecr_native_host' 'BLOCKED' "немає головної DLL: $MainDll — зберіть build_project.ps1"
}
elseif (-not (Test-Path $EcrNativeHostExe)) {
    Add-Result 'L2-ecr' 'ecr_native_host' 'BLOCKED' `
        "немає ecr_native_host.exe: $EcrNativeHostExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("ecr_native_host_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $EcrNativeHostExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L2-ecr' 'ecr_native_host' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L2-ecr' 'ecr_native_host' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП L-p1: label_printer_selftest — драйвер принтера етикеток (ZPL).
# Кодек ^GF/штрихкоди/растр GDI+/генератор/транспорти/e2e проти LabelEmulator.
# Не залежить від UAPKI: збирається завжди при BUILD_TESTS=ON. Критерій — exit 0
# (усі CHECK — [PASS]).
# =====================================================================
Section 'ЕТАП L-p1: label_printer_selftest драйвера принтера етикеток'

if (-not (Test-Path $LabelSelftestExe)) {
    Add-Result 'L-p1' 'label_printer_selftest' 'FAIL' `
        "немає label_printer_selftest.exe: $LabelSelftestExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("label_selftest_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $LabelSelftestExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L-p1' 'label_printer_selftest' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L-p1' 'label_printer_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП L-p3: label_native_host — компонента LabelPrinter через ГОЛОВНУ DLL
# (LoadLibraryW+GetClassObject → IComponentBase) проти in-process LabelEmulator.
# Не залежить від UAPKI: проходить і в режимі -NoUapki (потребує головну DLL + exe
# з -WithTests). Критерій — exit-код 0 (усі CHECK — PASS).
# =====================================================================
Section 'ЕТАП L-p3: label_native_host компоненти LabelPrinter через DLL'

if (-not (Test-Path $MainDll)) {
    Add-Result 'L-p3' 'label_native_host' 'BLOCKED' "немає головної DLL: $MainDll — зберіть build_project.ps1"
}
elseif (-not (Test-Path $LabelNativeHostExe)) {
    Add-Result 'L-p3' 'label_native_host' 'BLOCKED' `
        "немає label_native_host.exe: $LabelNativeHostExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("label_native_host_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $LabelNativeHostExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L-p3' 'label_native_host' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L-p3' 'label_native_host' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП L-f1: prro_fs_state_selftest — чиста логіка імітації фіскального сервера ДПС
# (стан, нумерація, підсумки, збої) і диспозиції MiniHttpServer. Без UAPKI: збирається
# завжди при BUILD_TESTS=ON і проходить у -NoUapki. Критерій — exit 0.
# Опис рівня: docs/integration-1c/uapki.md §9.2.
# =====================================================================
Section 'ЕТАП L-f1: prro_fs_state_selftest імітації ДПС'

if (-not (Test-Path $PrroFsStateExe)) {
    Add-Result 'L-f1' 'prro_fs_state_selftest' 'FAIL' `
        "немає prro_fs_state_selftest.exe: $PrroFsStateExe — зберіть з -WithTests (збирається завжди при BUILD_TESTS=ON, без UAPKI)"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("prro_fs_state_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $PrroFsStateExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L-f1' 'prro_fs_state_selftest' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L-f1' 'prro_fs_state_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 2 (L1): uapki_selftest на кожному сценарії (окремий процес)
# =====================================================================
Section 'ЕТАП 2 (L1): uapki_selftest сценарії'

$WorkDir = Join-Path ([System.IO.Path]::GetTempPath()) ("sac_tests_" + [guid]::NewGuid().ToString('N').Substring(0,8))
$cleanup = @()

if ($NoUapki) {
    Add-Result 'L1' 'uapki_selftest' 'SKIP' 'режим -NoUapki: крипто-стек UAPKI не збирається'
}
elseif (-not (Test-Path $SelfTestExe)) {
    Add-Result 'L1' 'uapki_selftest' 'SKIP' 'немає uapki_selftest.exe (див. ЕТАП 1)'
}
elseif (-not (Test-Path $ProviderDll)) {
    Add-Result 'L1' 'uapki_selftest' 'SKIP' "немає провайдера $ProviderDll"
}
else {
    New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
    $cleanup += $WorkDir
    # Робочий каталог: read-only дані + провайдер поруч (сценарії мають dir="./")
    Copy-Item -Path (Join-Path $DataDir '*') -Destination $WorkDir -Recurse -Force
    Copy-Item -Path $ProviderDll -Destination $WorkDir -Force
    # Копії сценаріїв у робочий каталог; для x86 — підмінити ім'я провайдера
    $wScen = Join-Path $WorkDir 'scenarios'
    New-Item -ItemType Directory -Force -Path $wScen | Out-Null
    Get-ChildItem -Path $ScenDir -Filter '*.json' | ForEach-Object {
        $txt = [System.IO.File]::ReadAllText($_.FullName)
        if ($Arch -eq 'x86') { $txt = $txt -replace 'cm-pkcs12_x64', 'cm-pkcs12_x86' }
        # UTF-8 БЕЗ BOM: parson не парсить JSON із BOM на початку, а Set-Content -Encoding UTF8
        # у Windows PowerShell 5.1 додав би BOM (усі сценарії тоді падали б exit=2).
        [System.IO.File]::WriteAllText((Join-Path $wScen $_.Name), $txt, (New-Object System.Text.UTF8Encoding($false)))
    }

    $scenarios = Get-ChildItem -Path $wScen -Filter '*.json' | Sort-Object Name
    foreach ($sc in $scenarios) {
        $p = Start-Process -FilePath $SelfTestExe -ArgumentList "`"$($sc.FullName)`"" `
                -WorkingDirectory $WorkDir -NoNewWindow -Wait -PassThru `
                -RedirectStandardOutput (Join-Path $WorkDir "$($sc.BaseName).out") `
                -RedirectStandardError  (Join-Path $WorkDir "$($sc.BaseName).err")
        $outTxt = ''
        $outFile = Join-Path $WorkDir "$($sc.BaseName).out"
        if (Test-Path $outFile) { $outTxt = Get-Content -Raw $outFile }
        if ($p.ExitCode -eq 0) {
            Add-Result 'L1' $sc.Name 'PASS' (($outTxt -split "`n" | Where-Object { $_ -match '====' } | Select-Object -Last 1))
        }
        else {
            $fails = ($outTxt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
            Add-Result 'L1' $sc.Name 'FAIL' "exit=$($p.ExitCode) $fails"
        }
    }
}

# =====================================================================
# ЕТАП L1.5: provider_contract_selftest — КОНТРАКТ провайдера НКІ.
# Ідемпотентність provider_init і облік посилань, напряму через LoadLibraryW.
# Крипто-ядро не лінкується; без -WithUAPKI файлу провайдера немає -> exit 3 (SKIP).
# =====================================================================
Section 'ЕТАП L1.5: provider_contract_selftest контракту провайдера'

if (-not (Test-Path $ProviderContractExe)) {
    Add-Result 'L1.5' 'provider_contract_selftest' 'BLOCKED' `
        "немає provider_contract_selftest.exe: $ProviderContractExe — зберіть з -WithTests"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("pcs_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $ProviderContractExe `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 3) {
        Add-Result 'L1.5' 'provider_contract_selftest' 'SKIP' 'немає файлу провайдера (збірка без -WithUAPKI)'
    }
    elseif ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L1.5' 'provider_contract_selftest' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L1.5' 'provider_contract_selftest' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП L-f2: prro_fs_emulator --self-test — протокол імітації фіскального сервера ДПС:
# сценарії споживача (зміна, обриви до/після реєстрації, збої, формати відповідей) без 1С.
# Потребує UAPKI (підпис квитанцій і перевірка CMS): без -WithUAPKI — SKIP, не FAIL.
# Опис рівня: docs/integration-1c/uapki.md §9.2.
# =====================================================================
Section 'ЕТАП L-f2: prro_fs_emulator --self-test (протокол ДПС)'

if ($NoUapki) {
    Add-Result 'L-f2' 'prro_fs_emulator' 'SKIP' 'режим -NoUapki: крипто-стек UAPKI не збирається'
}
elseif (-not (Test-Path $PrroFsEmulatorExe)) {
    Add-Result 'L-f2' 'prro_fs_emulator' 'FAIL' `
        "немає prro_fs_emulator.exe: $PrroFsEmulatorExe — зберіть build_project.ps1 -WithUAPKI -WithTests"
}
else {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("prro_fs_emu_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $PrroFsEmulatorExe -ArgumentList @('--self-test') `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = ''
    if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
    if ($p.ExitCode -eq 0) {
        $nPassLines = ([regex]::Matches($txt, '\[PASS\]')).Count
        Add-Result 'L-f2' 'prro_fs_emulator' 'PASS' "усі CHECK пройшли (PASS: $nPassLines)"
    }
    else {
        $fails = ($txt -split "`n" | Where-Object { $_ -match '\[FAIL\]' }) -join ' | '
        Add-Result 'L-f2' 'prro_fs_emulator' 'FAIL' "exit=$($p.ExitCode) $fails"
    }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# =====================================================================
# ЕТАП 3 (L2/L3): native_host кейси 1..4 (+5 за наявності ПРРО-еталонів)
# =====================================================================
Section 'ЕТАП 3 (L2/L3): native_host кейси'

if ($NoUapki) {
    Add-Result 'L2/L3' 'native_host' 'SKIP' 'режим -NoUapki: головна DLL без UAPKI, e2e-кейси не застосовні'
}
elseif (-not (Test-Path $NativeHostExe)) {
    Add-Result 'L2/L3' 'native_host' 'SKIP' 'немає native_host.exe (див. ЕТАП 1)'
}
elseif (-not (Test-Path $MainDll)) {
    Add-Result 'L2/L3' 'native_host' 'SKIP' "немає головної DLL $MainDll"
}
else {
    # native_host case4/5 указують UAPKI CerStore на dataDir\certs. CerStore іменує серти за
    # вмістом (thumbprint) — tests/data/certs зберігаються ВЖЕ в канонічній формі upstream,
    # тож повторне сканування ідемпотентне (не перейменовує, git-diff не зʼявляється).
    # Кейси 6 і 19 (прихованих значень у журналі немає) і кейс 10 (вибір ключа за сертифікатом) не потребують
    # SKIP-семантики — у них усе вхідне лежить у git, тож завжди PASS/FAIL, і вони йдуть
    # у тому ж циклі, що й 1..4. Кейс 5 (діапазон ПРРО) навмисно НЕ в переліку: йому
    # потрібен окремий аргумент-каталог і власне трактування exit 3, тому він — окремим
    # блоком нижче. Кейс 11 — теж окремим блоком (потребує local-keys.json).
    foreach ($kase in 1,2,3,4,6,10,12,13,16,14,15,17,18,19) {
        $argList = @("$kase", "`"$MainDll`"", "`"$DataDir`"", "`"$BinRelease`"")
        $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("nh_${kase}_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
        $p = Start-Process -FilePath $NativeHostExe -ArgumentList $argList `
                -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
        $txt = ''
        if (Test-Path $outF) { $txt = Get-Content -Raw $outF }
        $lastLine = ($txt -split "`n" | Where-Object { $_ -match '\S' } | Select-Object -Last 1)
        if ($p.ExitCode -eq 0) { Add-Result 'L2/L3' "native_host case $kase" 'PASS' $lastLine }
        else                   { Add-Result 'L2/L3' "native_host case $kase" 'FAIL' "exit=$($p.ExitCode) $lastLine" }
        Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
    }

    # Кейс 5 — крос-валідація ПРРО, лише за наявності еталонів.
    # Еталони — оригінали ДПС у docs/prro-dps/originals (docs/prro-dps/README.md). Саме оригінали,
    # а не всю теку: перекодована частина містить ті самі *.signed, рекурсивний пошук задвоїв би їх.
    # Порядок пошуку: 1) PRRO_DOCS_DIR — перевизначення; 2) docs/prro-dps/originals цього репо.
    $prro = $env:PRRO_DOCS_DIR
    if (-not $prro) {
        $prroInRepo = Join-Path $PSScriptRoot 'docs\prro-dps\originals'
        if (Test-Path $prroInRepo) { $prro = $prroInRepo }
    }
    if (-not $prro) {
        Add-Result 'L2/L3' 'native_host case 5' 'SKIP' 'немає еталонів ПРРО: немає docs/prro-dps/originals і не виставлено PRRO_DOCS_DIR'
    }
    else {
        $argList = @('5', "`"$MainDll`"", "`"$DataDir`"", "`"$BinRelease`"", "`"$prro`"")
        $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("nh_5_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
        $p = Start-Process -FilePath $NativeHostExe -ArgumentList $argList `
                -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
        $txt = if (Test-Path $outF) { Get-Content -Raw $outF } else { '' }
        $lastLine = ($txt -split "`n" | Where-Object { $_ -match '\S' } | Select-Object -Last 1)
        # exit 3 = кейс НЕ виконувався (немає *.signed). Раніше харнес віддавав 0 і гейт малював
        # PASS — порожня перевірка читалась як покриття. Тепер це явний SKIP.
        if     ($p.ExitCode -eq 0) { Add-Result 'L2/L3' 'native_host case 5' 'PASS' $lastLine }
        elseif ($p.ExitCode -eq 3) { Add-Result 'L2/L3' 'native_host case 5' 'SKIP' "еталонів не знайдено у $prro" }
        else                       { Add-Result 'L2/L3' 'native_host case 5' 'FAIL' "exit=$($p.ExitCode) $lastLine" }
        Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
    }

    # Кейс 7 — реальні контейнери КНЕДП. Власна SKIP-семантика (як у кейса 5): local-keys.json —
    # особистий КЕП розробника, у git не тримається (.gitignore), тож на чужій машині його
    # немає — exit 3 і це НЕ FAIL. Шлях у деталі SKIP навмисний: хто дивиться в таблицю,
    # має отримати готову дію («покласти файл сюди»), а не йти в код за поясненням.
    $argList = @('7', "`"$MainDll`"", "`"$DataDir`"", "`"$BinRelease`"")
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("nh_7_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $NativeHostExe -ArgumentList $argList `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = if (Test-Path $outF) { Get-Content -Raw $outF } else { '' }
    $lastLine = ($txt -split "`n" | Where-Object { $_ -match '\S' } | Select-Object -Last 1)
    if     ($p.ExitCode -eq 0) { Add-Result 'L2/L3' 'native_host case 7' 'PASS' $lastLine }
    # exit 3 харнес віддає РІВНО у двох випадках: файлу немає, або в ньому порожній масив
    # keys. Порожній password ключа сюди не веде — ключ розібрався б, а впав би OPEN, і це
    # був би FAIL. Формулюємо те, що код справді розрізняє.
    elseif ($p.ExitCode -eq 3) { Add-Result 'L2/L3' 'native_host case 7' 'SKIP' "$LocalKeysJson відсутній або має порожній масив keys" }
    else                       { Add-Result 'L2/L3' 'native_host case 7' 'FAIL' "exit=$($p.ExitCode) $lastLine" }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue

    # Кейс 11 — jks-kupyna: доказ, що SELECT_KEY за certId знімає пастку 4161 на купинному
    # SKI (кейс 8 її обходить через keyId2 — обидва твердження цінні, кейс 8 не чіпаємо).
    # SKIP-семантика як у кейсів 5/7: купинного ключа в репо немає й бути не може, тож
    # поза цією машиною exit 3 — і це НЕ FAIL. Шлях у деталі SKIP навмисний: хто дивиться
    # в таблицю, має отримати готову дію, а не йти в код за поясненням.
    $argList = @('11', "`"$MainDll`"", "`"$DataDir`"", "`"$BinRelease`"")
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("nh_11_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $NativeHostExe -ArgumentList $argList `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $txt = if (Test-Path $outF) { Get-Content -Raw $outF } else { '' }
    $lastLine = ($txt -split "`n" | Where-Object { $_ -match '\S' } | Select-Object -Last 1)
    # Виміри кейса (keys.size, certId після фази 1, кількість кандидатів) — єдине джерело
    # відповіді на питання «скільки ключів UAPKI бачить у цьому JKS», тож піднімаємо їх
    # у консоль гейта, а не лишаємо у видаленому тимчасовому файлі.
    foreach ($m in ($txt -split "`n" | Where-Object { $_ -match 'ВИМІР:' })) {
        Write-Host ("          " + $m.Trim()) -ForegroundColor DarkGray
    }
    if     ($p.ExitCode -eq 0) { Add-Result 'L2/L3' 'native_host case 11' 'PASS' $lastLine }
    elseif ($p.ExitCode -eq 3) { Add-Result 'L2/L3' 'native_host case 11' 'SKIP' "$LocalKeysJson відсутній або без ключа 'jks-kupyna'" }
    else                       { Add-Result 'L2/L3' 'native_host case 11' 'FAIL' "exit=$($p.ExitCode) $lastLine" }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
}

# --- Прибирання тимч. каталогів ---
foreach ($d in $cleanup) { Remove-Item -Recurse -Force $d -ErrorAction SilentlyContinue }

# =====================================================================
# ЕТАП L4-iit: незалежний арбітр — наш підпис очима чужого двигуна
# =====================================================================
Section 'ЕТАП L4-iit: арбітр ІІТ'

$IitVerifyExe = Join-Path $BinRelease 'iit_verify_x86.exe'
# GUID-суфікс — як у решти тимчасових файлів цього рівня (nh_7_<guid>.out, iit_verify_<guid>.out):
# фіксоване ім'я тут дало б гонку при двох одночасних прогонах гейта (x86+x64 паралельно) —
# один процес міг би стерти/переписати файл, який у цю мить читає інший.
$SigOut       = Join-Path $env:TEMP ("sac_kupyna_" + [guid]::NewGuid().ToString('N').Substring(0,8) + '.p7s')
$CzoNeg       = Join-Path $DataDir 'czo\dstu-7564\enveloped\CAdES-BES\test.txt.p7s'

# iit_verify друкує ОДИН рядок JSON у stdout, і в ньому кирилиця (desc/subject). Читаємо
# явно як UTF-8 через .NET, а не Get-Content зі стандартним кодуванням PS 5.1 — інакше
# desc у таблиці підсумку буде нечитабельним, а саме desc несе причину відхилення.
function Invoke-IitVerify([string]$sigPath) {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("iit_verify_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $p = Start-Process -FilePath $IitVerifyExe -ArgumentList "`"$sigPath`"" `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $raw = ''
    if (Test-Path $outF) { $raw = [System.IO.File]::ReadAllText($outF, [System.Text.Encoding]::UTF8).Trim() }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
    $json = $null
    try { $json = $raw | ConvertFrom-Json -ErrorAction Stop } catch {}
    [pscustomobject]@{ ExitCode = $p.ExitCode; Raw = $raw; Json = $json }
}

# Наш вердикт (кейс 9) по одному файлу — один рядок JSON у stdout. Визначено ТУТ, а не
# всередині окремого if/elseif-блоку нижче, щоб бути доступним і матриці корпусу ЦЗО, і
# блоку еталонів ДПС незалежно від того, який із них першим пройде свої SKIP-перевірки.
# Відсутність рядка JSON (падіння процесу, несподіваний вивід) — це НЕ порожній рядок
# таблиці: без видимого маркера така подія непомітно зменшила б покриття, а підсумок усе
# одно рапортував би "зібрано" на весь список файлів. GUID-суфікс тимч. файлу — та сама
# пастка, що й у решти рівня (SigOut/лог кейса 6): фіксоване ім'я дало б гонку при
# паралельних прогонах x86+x64.
function Invoke-Case9([string]$file) {
    $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("nh_9_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
    $argList = @('9', "`"$MainDll`"", "`"$DataDir`"", "`"$BinRelease`"", '""', "`"$file`"")
    $p = Start-Process -FilePath $NativeHostExe -ArgumentList $argList `
            -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
    $raw = ''
    if (Test-Path $outF) { $raw = [System.IO.File]::ReadAllText($outF, [System.Text.Encoding]::UTF8) }
    Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
    $line = ($raw -split "`r?`n" | Where-Object { $_ -match '^\{' } | Select-Object -Last 1)
    if (-not $line) { $line = "<немає виводу, exit=$($p.ExitCode)>" }
    [pscustomobject]@{ ExitCode = $p.ExitCode; Raw = $line }
}

if ($NoUapki) {
    Add-Result 'L4-iit' 'арбітр ІІТ' 'SKIP' 'режим -NoUapki: підпис не створюється'
}
elseif (-not (Test-Path $IitVerifyExe)) {
    Add-Result 'L4-iit' 'арбітр ІІТ' 'SKIP' 'немає iit_verify_x86.exe (ціль збирається лише в x86)'
}
else {
    # --- Негативний контроль: еталон ЦЗО підписаний ТЕСТОВИМ ЦСК і має бути ВІДХИЛЕНИЙ.
    #     Без цього "все зелено" може означати, що арбітр не піднявся й завжди каже "валідно".
    #     Перевіряємо не лише exit 1, а й конкретний code=51 ("Сертифікат не знайдено"):
    #     якщо тестовий ЦСК колись потрапить до довіреного бандла, цей контроль ТИХО
    #     перевернеться на VALID — маємо це зловити, а не просто зрадіти exit-коду.
    if (-not (Test-Path $CzoNeg)) {
        Add-Result 'L4-iit' 'негативний контроль' 'SKIP' "немає еталона czo: $CzoNeg"
    }
    else {
        $neg = Invoke-IitVerify $CzoNeg
        $negCode = if ($neg.Json) { $neg.Json.code } else { $null }
        $negDesc = if ($neg.Json) { $neg.Json.desc } else { $null }
        if ($neg.ExitCode -eq 3) {
            Add-Result 'L4-iit' 'негативний контроль' 'SKIP' "арбітр недоступний: $($neg.Raw)"
        }
        elseif ($neg.ExitCode -eq 1 -and $negCode -eq 51) {
            Add-Result 'L4-iit' 'негативний контроль' 'PASS' "еталон тестового ЦСК відхилено: code=51 ($negDesc), як і має бути"
        }
        elseif ($neg.ExitCode -eq 1) {
            # Відхилено, але з іншим кодом, ніж очікували (напр. 49 — інфраструктурний збій
            # файлового сховища СВС, а не 51 — чесне "сертифікат не знайдено"). Це FAIL:
            # негативний контроль тримається саме на code=51, розбіжність — привід розібратись.
            Add-Result 'L4-iit' 'негативний контроль' 'FAIL' "відхилено, але code=$negCode ($negDesc) — очікувався 51: $($neg.Raw)"
        }
        else {
            Add-Result 'L4-iit' 'негативний контроль' 'FAIL' "очікувався exit=1 code=51, отримано exit=$($neg.ExitCode) code=$negCode ($negDesc): $($neg.Raw)"
        }
    }

    # --- Позитив: наш купинний підпис (кейс 8) має бути ПРИЙНЯТИЙ чужим двигуном.
    if (-not (Test-Path $NativeHostExe)) {
        Add-Result 'L4-iit' 'наш підпис' 'BLOCKED' "немає native_host: $NativeHostExe — зберіть build_project.ps1 -WithTests"
    }
    else {
        Remove-Item $SigOut -ErrorAction SilentlyContinue
        # argv: <case> mainDll dataDir binDir prroDir outSig — prroDir кейсу 8 не потрібен,
        # але позиційний плейсхолдер обов'язковий, інакше outSig зʼїде на місце prroDir.
        $argList = @('8', "`"$MainDll`"", "`"$DataDir`"", "`"$BinRelease`"", '""', "`"$SigOut`"")
        $outF = Join-Path ([System.IO.Path]::GetTempPath()) ("nh_8_" + [guid]::NewGuid().ToString('N').Substring(0,6) + '.out')
        $p = Start-Process -FilePath $NativeHostExe -ArgumentList $argList `
                -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outF -RedirectStandardError "$outF.err"
        $signTxt = ''
        if (Test-Path $outF) { $signTxt = Get-Content -Raw $outF }
        Remove-Item $outF, "$outF.err" -ErrorAction SilentlyContinue
        $signRc = $p.ExitCode
        $signLastLine = ($signTxt -split "`n" | Where-Object { $_ -match '\S' } | Select-Object -Last 1)
        if ($signRc -eq 3) {
            # exit 3 приходить і коли файлу немає взагалі, і коли він є, але без ключа
            # 'jks-kupyna' — харнес ці два випадки не розрізняє, тож і деталь не вигадує.
            Add-Result 'L4-iit' 'наш підпис' 'SKIP' "$LocalKeysJson відсутній або без ключа 'jks-kupyna'"
        }
        elseif ($signRc -ne 0 -or -not (Test-Path $SigOut)) {
            Add-Result 'L4-iit' 'наш підпис' 'FAIL' "кейс 8 не створив підпис (exit=$signRc) $signLastLine"
        }
        else {
            $pos = Invoke-IitVerify $SigOut
            $posCode = if ($pos.Json) { $pos.Json.code } else { $null }
            $posDesc = if ($pos.Json) { $pos.Json.desc } else { $null }
            if ($pos.ExitCode -eq 0) {
                Add-Result 'L4-iit' 'наш підпис' 'PASS' "ІІТ прийняв: $($pos.Raw)"
            }
            elseif ($pos.ExitCode -eq 3) {
                Add-Result 'L4-iit' 'наш підпис' 'SKIP' "арбітр недоступний: $($pos.Raw)"
            }
            else {
                Add-Result 'L4-iit' 'наш підпис' 'FAIL' "ІІТ відхилив: exit=$($pos.ExitCode) code=$posCode ($posDesc): $($pos.Raw)"
            }
        }
        Remove-Item $SigOut -ErrorAction SilentlyContinue
    }
}

# =====================================================================
# ЕТАП L4-iit: матриця вердиктів — корпус ЦЗО очима двох двигунів
# =====================================================================
# Еталони ЦЗО лежать у tests/data/czo.
# Вердикт ІІТ для них відомий (негативний контроль вище:
# code=51, "Сертифікат не знайдено"). Мета матриці — НЕ в тому, щоб обидва двигуни
# сказали "валідно" (еталони підписані ТЕСТОВИМ ЦСК, "невалідно" від обох —
# очікуваний результат), а в тому, щоб вони не РОЗХОДИЛИСЬ несподівано.
#
# Свідомо БЕЗ автоматичного вироку: правило "яка розбіжність є дефектом, а яка
# властивістю вхідних даних" ухвалює людина після прогону на реальних даних
# (docs/architecture/uapki.md §8.4) — передчасне судження вже раз зашилось у
# кейс 5 (де 4161 вважався прийнятним).
# Тут рядок результату лише PASS/SKIP із кількістю файлів — критерію провалу нема.
Section 'ЕТАП L4-iit: матриця вердиктів (корпус ЦЗО)'

$czoDir = Join-Path $DataDir 'czo'
# @(...) обовʼязково (та сама пастка PS 5.1, що й у підсумку): Get-ChildItem на єдиному
# збігу віддав би скаляр, а не масив з одним елементом. Рахуємо ДО гілки if/elseif, щоб
# порожній (але існуючий) каталог czo можна було відрізнити від відсутнього — інакше він
# дав би зелений PASS "0 файлів" за нуль реального покриття.
#
# УВАГА до складу корпусу: 4 з 8 еталонів — DETACHED (czo\dstu-*\detached\CAdES-*\test.txt.p7s),
# тобто підписаний вміст лежить ОКРЕМО (поруч у test.txt, див. tests/data/czo/README.md).
# Ані кейс 9, ані iit_verify цього test.txt зараз НЕ отримують, тож для detached-рядків
# вердикт обох двигунів стосується лише СТРУКТУРИ підпису, а не звірки з даними. Такі рядки
# позначені в колонці файлу — щоб їх не читали як повноцінну перевірку. Подавання вмісту
# обом двигунам (для ІІТ це нова прив'язка EUVerifyDataExternal) — окрема задача.
$czoFiles = @()
if (Test-Path $czoDir) { $czoFiles = @(Get-ChildItem -Path $czoDir -Recurse -Filter '*.p7s' | Sort-Object FullName) }

if ($NoUapki) {
    Add-Result 'L4-iit' 'матриця вердиктів' 'SKIP' 'режим -NoUapki: крипто-стек UAPKI не збирається'
}
elseif (-not (Test-Path $czoDir)) {
    Add-Result 'L4-iit' 'матриця вердиктів' 'SKIP' "немає корпусу ЦЗО: $czoDir"
}
elseif ($czoFiles.Count -eq 0) {
    Add-Result 'L4-iit' 'матриця вердиктів' 'SKIP' "корпус ЦЗО порожній (немає *.p7s): $czoDir"
}
elseif (-not (Test-Path $IitVerifyExe)) {
    Add-Result 'L4-iit' 'матриця вердиктів' 'SKIP' 'немає iit_verify_x86.exe (ціль збирається лише в x86)'
}
elseif (-not (Test-Path $NativeHostExe)) {
    # BLOCKED, а не SKIP: відсутність зібраного exe — це недороблена збірка, а не відсутні
    # вхідні дані. Той самий факт у рядку «наш підпис» (вище) і на рівнях L2-ecr/L-p3 дає
    # BLOCKED; усі три рядки L4-iit тримаємо в одній конвенції.
    Add-Result 'L4-iit' 'матриця вердиктів' 'BLOCKED' "немає native_host: $NativeHostExe — зберіть build_project.ps1 -WithUAPKI -WithTests"
}
elseif (-not (Test-Path $MainDll)) {
    Add-Result 'L4-iit' 'матриця вердиктів' 'SKIP' "немає головної DLL: $MainDll"
}
else {
    $rows = @()
    foreach ($f in $czoFiles) {
        $rel  = $f.FullName.Substring($czoDir.Length + 1)
        # Позначка detached: вміст цим підписам не подано, вердикт стосується лише структури.
        $label = if ($rel -match '(^|\\)detached(\\|$)') { "$rel  [detached: вміст не подано]" } else { $rel }
        $ours = Invoke-Case9 $f.FullName
        $iit  = Invoke-IitVerify $f.FullName   # наявний хелпер рівня L4-iit — читає stdout як UTF-8
        $iitLine = if ($iit.Raw) { $iit.Raw } else { "<немає виводу, exit=$($iit.ExitCode)>" }
        $rows += [pscustomobject]@{ File = $label; Uapki = $ours.Raw; Iit = $iitLine; IitExit = $iit.ExitCode }
    }
    foreach ($row in $rows) {
        Write-Host ("    {0,-46} uapki={1} iit={2}" -f $row.File, $row.Uapki, $row.Iit) -ForegroundColor DarkGray
    }

    # Підсумок рахує САМЕ успішно зібрані пари (обидва рядки — реальний JSON, а не
    # маркер відсутності), не загальну кількість файлів: інакше збій одного з двигунів
    # на конкретному файлі мовчки сховався б за оптимістичним числом.
    # Мало «рядок не починається з <»: при недоступному ІІТ (немає EUSignCP.dll, не піднялося
    # сховище довіри) арбітр друкує ВАЛІДНИЙ JSON {"status":"SKIP",...} і виходить із 3 —
    # такий рядок фільтр за '^<' пропускає, і на машині без ІІТ рівень малював би PASS
    # «вердикти обох двигунів зібрано» при НУЛЬОВОМУ покритті арбітром. Тому пара
    # зараховується лише коли арбітр справді виніс вердикт: exit 0 (VALID) або 1 (INVALID).
    $arbiterSkipped = @($rows | Where-Object { $_.IitExit -eq 3 })
    $collected = @($rows | Where-Object { $_.Uapki -notmatch '^<' -and $_.Iit -notmatch '^<' -and ($_.IitExit -eq 0 -or $_.IitExit -eq 1) })
    if ($arbiterSkipped.Count -gt 0) {
        Add-Result 'L4-iit' 'матриця вердиктів' 'SKIP' `
            "арбітр недоступний (exit 3) на $($arbiterSkipped.Count) з $($rows.Count) файлів: $($arbiterSkipped[0].Iit)"
    }
    elseif ($collected.Count -eq $rows.Count) {
        Add-Result 'L4-iit' 'матриця вердиктів' 'PASS' "$($rows.Count) файлів, вердикти обох двигунів зібрано"
    }
    else {
        Add-Result 'L4-iit' 'матриця вердиктів' 'FAIL' `
            "зібрано лише $($collected.Count) з $($rows.Count) файлів — див. рядки з <немає виводу> / SKIP-вердиктом арбітра вище"
    }
}

# =====================================================================
# ЕТАП L4-iit: еталони ДПС очима двох двигунів
# =====================================================================
# Кейс 5 (native_host case 5, C++) раніше зашивав вирок "errorCode 4161 (CERT_NOT_FOUND)
# завжди прийнятний, бо офлайн бракує сертифіката TSP" — і друкував лише вердикт нашого
# двигуна. Контрольний вимір на трьох еталонах ДПС показав розбіжність
# в ОБИДВА боки: на двох файлах наш UAPKI каже INDETERMINATE/4161, а ІІТ — VALID (пояснюється
# різницею сховищ — у ІІТ повний бандл ЦЗО, ми офлайн); але на третьому — навпаки: НАШ
# двигун каже TOTAL-VALID/0, а ІІТ ВІДХИЛЯЄ (code=52, сертифікат прострочений — наш STRUCT
# строку дії не перевіряє). Це критична розбіжність, і вона мусить бути видна В ГЕЙТІ, а не
# лише в ручному журналі — тому тут вердикти обох двигунів друкуються ПАРОЮ по кожному файлу,
# у тій самій формі, що й матриця корпусу ЦЗО вище.
#
# Каталог еталонів обчислюється НЕЗАЛЕЖНО від блоку L2/L3 (там $prro — локальна змінна
# власної гілки скрипту, тягнути її звідти крихко): та сама логіка — $env:PRRO_DOCS_DIR,
# інакше docs/prro-dps/originals цього репо.
#
# Свідомо БЕЗ автоматичного вироку — та сама причина, що й у матриці корпусу ЦЗО: правило
# "яка розбіжність є дефектом, а яка властивістю вхідних даних" — рішення за людиною
# (docs/architecture/uapki.md §8.4), не за гейтом. PASS рахує лише кількість УСПІШНО
# зібраних пар вердиктів; FAIL — тільки якщо вердикт зібрати не вдалось (інфраструктурний
# збій: процес впав, немає виводу), не за ЗМІСТОМ розбіжності.
Section 'ЕТАП L4-iit: еталони ДПС очима двох двигунів'

$prroDocsDir = $env:PRRO_DOCS_DIR
if (-not $prroDocsDir) {
    $prroInRepo = Join-Path $PSScriptRoot 'docs\prro-dps\originals'
    if (Test-Path $prroInRepo) { $prroDocsDir = $prroInRepo }
}
# @(...) обовʼязково — та сама пастка PS 5.1, що й у корпусі ЦЗО вище: Get-ChildItem на
# єдиному збігу віддав би скаляр, а не масив з одним елементом.
$prroSigned = @()
if ($prroDocsDir -and (Test-Path $prroDocsDir)) {
    $prroSigned = @(Get-ChildItem -Path $prroDocsDir -Recurse -Filter '*.signed' -ErrorAction SilentlyContinue | Sort-Object FullName)
}

if ($NoUapki) {
    Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'SKIP' 'режим -NoUapki: крипто-стек UAPKI не збирається'
}
elseif (-not $prroDocsDir -or -not (Test-Path $prroDocsDir)) {
    Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'SKIP' 'немає еталонів ПРРО: немає docs/prro-dps/originals і не виставлено PRRO_DOCS_DIR'
}
elseif ($prroSigned.Count -eq 0) {
    Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'SKIP' "у $prroDocsDir немає *.signed"
}
elseif (-not (Test-Path $IitVerifyExe)) {
    Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'SKIP' 'немає iit_verify_x86.exe (ціль збирається лише в x86)'
}
elseif (-not (Test-Path $NativeHostExe)) {
    # BLOCKED — та сама конвенція, що й у двох інших рядках L4-iit (див. коментар вище).
    Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'BLOCKED' "немає native_host: $NativeHostExe — зберіть build_project.ps1 -WithUAPKI -WithTests"
}
elseif (-not (Test-Path $MainDll)) {
    Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'SKIP' "немає головної DLL: $MainDll"
}
else {
    $prroRows = @()
    foreach ($s in $prroSigned) {
        $ours    = Invoke-Case9 $s.FullName
        $iit     = Invoke-IitVerify $s.FullName   # наявний хелпер рівня L4-iit — читає stdout як UTF-8
        $iitLine = if ($iit.Raw) { $iit.Raw } else { "<немає виводу, exit=$($iit.ExitCode)>" }
        $prroRows += [pscustomobject]@{ File = $s.Name; Uapki = $ours.Raw; Iit = $iitLine; IitExit = $iit.ExitCode }
    }
    foreach ($row in $prroRows) {
        Write-Host ("    {0,-40} uapki={1} iit={2}" -f $row.File, $row.Uapki, $row.Iit) -ForegroundColor DarkGray
    }

    # Той самий критерій, що й у матриці корпусу ЦЗО: підсумок рахує УСПІШНО зібрані пари
    # (обидва рядки — реальний JSON, а не маркер відсутності), не загальну кількість файлів,
    # і додатково вимагає, щоб арбітр справді виніс вердикт (exit 0/1). Його SKIP-заглушка
    # (exit 3) — валідний JSON, тож фільтр за '^<' її не ловить і без цієї умови рівень
    # зеленів би при нульовому покритті арбітром.
    $prroArbiterSkipped = @($prroRows | Where-Object { $_.IitExit -eq 3 })
    $prroCollected = @($prroRows | Where-Object { $_.Uapki -notmatch '^<' -and $_.Iit -notmatch '^<' -and ($_.IitExit -eq 0 -or $_.IitExit -eq 1) })
    if ($prroArbiterSkipped.Count -gt 0) {
        Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'SKIP' `
            "арбітр недоступний (exit 3) на $($prroArbiterSkipped.Count) з $($prroRows.Count) еталонів: $($prroArbiterSkipped[0].Iit)"
    }
    elseif ($prroCollected.Count -eq $prroRows.Count) {
        Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'PASS' "$($prroRows.Count) еталонів, вердикти обох двигунів зібрано"
    }
    else {
        Add-Result 'L4-iit' 'еталони ДПС × 2 двигуни' 'FAIL' `
            "зібрано лише $($prroCollected.Count) з $($prroRows.Count) еталонів — див. рядки з <немає виводу> / SKIP-вердиктом арбітра вище"
    }
}

# =====================================================================
# ПІДСУМОК
# =====================================================================
Section 'ПІДСУМОК'
$Results | Format-Table -AutoSize Level, Status, Name, Detail | Out-Host

# @(...) обовʼязково: під Windows PowerShell 5.1 `(Where-Object ...).Count` на ОДНОМУ збігу
# повертає порожньо (не 1), тож `$nFail -gt 0` було б False і гейт зеленів би з реальним
# провалом. Масив-субвираз гарантує числовий .Count і для одного, і для нуля елементів.
$nFail = @($Results | Where-Object { $_.Status -in @('FAIL', 'BLOCKED') }).Count
$nPass = @($Results | Where-Object { $_.Status -eq 'PASS' }).Count
$nSkip = @($Results | Where-Object { $_.Status -eq 'SKIP' }).Count
Write-Host ''
Write-Host ("Разом: PASS=$nPass  FAIL/BLOCKED=$nFail  SKIP=$nSkip") -ForegroundColor White

if ($nFail -gt 0) {
    Write-Host 'РЕЗУЛЬТАТ: Є провали.' -ForegroundColor Red
    exit 1
}
else {
    Write-Host 'РЕЗУЛЬТАТ: Усі виконані перевірки пройшли.' -ForegroundColor Green
    exit 0
}
