# Перевірка POS-термінала за протоколом SSI JSON. Запускає агент, порядок - в ssi-test-agent.md.
#   powershell -ExecutionPolicy Bypass -File ssi-test.ps1 -Case A1 -Ip 192.168.1.50
# Windows PowerShell 5.1. Нічого не встановлює. Надсилає дані лише терміналу.
# Кожен крок, здатний списати гроші або закрити зміну, людина підтверджує у вікні на екрані. Сума зашита: 1.00 грн.
# Дані картки замінюються ДО запису на диск.
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Find', 'A1', 'A2', 'A3', 'A4', 'A5', 'A6', 'A7', 'A8', 'B1', 'B2', 'B3', 'B4', 'B5', 'B6', 'B7',
        'C1', 'C2', 'C3', 'C4', 'C5', 'C6', 'C7', 'C8', 'C9', 'C10', 'C11', 'C12', 'C13', 'C14', 'C15', 'C16',
        'Cancel', 'Refund', 'Recover', 'Witness', 'Status', 'Pack')]
    [string]$Case,
    [string]$Ip, [int]$Port = 0, [string]$Merchant,
    [int]$Op = 0, [ValidateSet('rrn', 'auth', 'both')][string]$By = 'rrn',
    [ValidateSet('', 'paid', 'notpaid')][string]$Fate = '', [string]$Note = '', [string]$Invoice = '', [string]$Rrn = '',
    [string]$Session = (Join-Path (Get-Location).Path 'ssi-session'),
    [int]$WaitSec = 300, [int]$ReplyTimeoutSec = 20, [int]$MaxIdleSec = 60,
    [ValidateSet('', 'Yes', 'No')][string]$SelfTest = ''      # лише для 127.0.0.1: відповідь замість вікна
)
$ErrorActionPreference = 'Stop'
$AMOUNT = '100'; $MAX_PAY = 30
$utf8 = New-Object System.Text.UTF8Encoding($false)
try { [Console]::OutputEncoding = $utf8 } catch { }
$ReadOnly = @('PingDevice', 'GetStatus', 'GetTerminalInfo', 'GetMerchantList', 'GetMerchantListDetailed', 'GetMultiPosBankListDetailed',
    'GetLastResult', 'GetLastReceipt', 'GetResultByUid', 'GetLastReport', 'GetLastReportReceipt', 'Interrupt', 'Echo', 'XReport')
$Guarded = @('Purchase', 'Void', 'Refund', 'ZReport')         # лише після підтвердження у вікні

if (-not (Test-Path $Session)) { New-Item -ItemType Directory -Path $Session | Out-Null }
$Session = (Resolve-Path $Session).Path
try { $lock = [System.IO.File]::Open((Join-Path $Session '.lock'), 'OpenOrCreate', 'ReadWrite', 'None') }
catch { Write-Host 'СТОП: інший запуск цього скрипта ще триває. Дочекайтесь його завершення.'; exit 6 }
$num = @(Get-ChildItem $Session -Filter '*.jsonl' | Where-Object { $_.Name -match '^\d\d\d-' }).Count + 1
$runName = '{0:d3}-{1}' -f $num, $Case
$log = [System.IO.File]::Open((Join-Path $Session "$runName.jsonl"), 'Create', 'Write', 'Read')
$clock = [System.Diagnostics.Stopwatch]::StartNew()
$script:seq = 0; $script:connNo = 0; $script:conn = $null; $script:maskHits = @(); $script:exposed = @{}; $script:odd = 0
$script:ticket = $false; $script:code = 0; $script:pack = ''; $script:busyPay = $null; $script:busyHash = ''
$cfgPath = Join-Path $Session 'session.json'; $ledgerPath = Join-Path $Session 'ledger.jsonl'; $sumPath = Join-Path $Session 'summary.txt'

function Write-Rec([string]$ev, [hashtable]$data) {
    $script:seq++
    $o = [ordered]@{ seq = $script:seq; t = $clock.ElapsedMilliseconds; wall = (Get-Date).ToString('o'); case = $Case; ev = $ev; conn = $script:connNo }
    if ($data) { foreach ($k in ($data.Keys | Sort-Object)) { $o[$k] = $data[$k] } }
    $b = $utf8.GetBytes((ConvertTo-Json $o -Depth 8 -Compress) + "`n"); $log.Write($b, 0, $b.Length); $log.Flush($true)
}
function Add-Answer([string]$q, [string]$a) {
    Write-Host "  ${q}: $a"; Write-Rec 'answer' @{ q = $q; a = $a }
    [System.IO.File]::AppendAllText($sumPath, "[$runName] ${q}: $a`r`n", $utf8)
}
function Stop-Run([int]$code, [string]$text) { $script:code = $code; Add-Answer 'СТОП' $text; throw 'STOP-RUN' }

# ---- Захист даних картки ---------------------------------------------------
function Test-Luhn([string]$d) {
    if ($d -match '^(\d)\1+$') { return $false }
    $sum = 0; $alt = $false
    for ($i = $d.Length - 1; $i -ge 0; $i--) { $x = [int]$d[$i] - 48; if ($alt) { $x *= 2; if ($x -gt 9) { $x -= 9 } }; $sum += $x; $alt = -not $alt }
    return ($sum % 10) -eq 0
}
function Hide-CardRuns([string]$s) {
    [regex]::Replace($s, '(?<!\d)(?:\d[ -]?){12,18}\d(?!\d)', [System.Text.RegularExpressions.MatchEvaluator] {
            param($m)
            if (Test-Luhn ($m.Value -replace '\D', '')) { $script:maskHits += 'run'; $m.Value -replace '\d', '0' } else { $m.Value }
        })
}
# $cut - значення обірвано посередині: скільки цифр номера вже прийшло, невідомо, тож хвіст ховаємо цілком.
function Hide-Value([string]$k, [string]$v, [bool]$cut) {
    $n = $v
    switch -Regex ($k) {
        '^track\d?$' { $n = $v -replace '\d', '0' -creplace '[A-Za-z]', 'A'; break }
        '^pan$' { if ($cut) { $n = $v.Substring(0, [Math]::Min(6, $v.Length)) + ($v.Substring([Math]::Min(6, $v.Length)) -replace '\d', '0') } elseif ($v.Length -gt 10) { $n = $v.Substring(0, 6) + ($v.Substring(6, $v.Length - 10) -replace '\d', '0') + $v.Substring($v.Length - 4) } else { $n = $v -replace '\d', '0' }; break }
        '^(cardholderName|firstName|familyName|parValue|pinBlock|otpCode)$' { $n = $v -replace '[^\s/*]', 'A'; break }
        '^expir(y|e)Date$' { $n = $v -replace '\d', '0'; break }
        '^(merchantId|terminalId|rrn|transactionUid|bankProfileId|invoiceNum)$' { break }
        default {
            $n = Hide-CardRuns (Hide-Names $v $cut)
            if ($cut) { $n = [regex]::Replace($n, '\d[\d -]*\\?$', { param($m) $m.Value -replace '\d', '0' }) }
        }
    }
    if ($n -cne $v) { $script:maskHits += $k }
    if ($k -match '^(track\d?|pan)$' -and $v -match '\d{12,}') { $script:exposed[$k] = $true }
    return $n
}
# Літера одразу після "\" - частина екранування: без неї рядок уже не JSON.
function Hide-All([string]$v) { $v -replace '\d', '0' -replace '(?<!\\)[^\W\d_]', 'A' }
# Ім'я власника всередині іншого поля (чек): відоме з cardHolderName того ж кадру або з рядка чека, що так і зветься.
function Hide-Names([string]$v, [bool]$cut) {
    $text = '(\\"(?:text|data)\\"\s*:\s*\\")((?:(?!\\").)*)'
    $hide = { param($m) $m.Groups[1].Value + (Hide-All $m.Groups[2].Value) }
    $v = [regex]::Replace($v, '\{[^{}]*cardHolderName[^{}]*', { param($m) [regex]::Replace($m.Value, $text, $hide) }, 'IgnoreCase')
    if ($cut) { $v = [regex]::Replace($v, '\{(?![^{}]*infoType)[^{}]*\z', { param($m) [regex]::Replace($m.Value, $text, $hide) }) }     # назви рядка ще не видно
    # Лише ціле слово: перед ним не літера або екранування (\n, \t...).
    foreach ($w in $script:cardNames) { $v = [regex]::Replace($v, '(?<=^|[\W\d_]|\\[nrtbf])' + [regex]::Escape($w) + '(?![^\W\d_])', { param($m) if ($m.Index -and $v[$m.Index - 1] -eq '\' -and 'nrtbfu'.Contains($m.Value.Substring(0, 1))) { $m.Value.Substring(0, 1) + 'A' * ($m.Length - 1) } else { 'A' * $m.Length } }, 'IgnoreCase') }
    return $v
}
function Hide-Card([string]$s, [bool]$clean) {
    $script:maskHits = @(); $pair = '"([A-Za-z0-9_]+)"(\s*:\s*)"((?:[^"\\]|\\.)*'
    $script:cardNames = @([regex]::Matches($s, '"cardHolderName"\s*:\s*"([^"]*)', 'IgnoreCase') | ForEach-Object { $_.Groups[1].Value -split '[\s/\\*]+' } | Where-Object { $_.Length -gt 1 } | Select-Object -Unique)
    if (-not $clean) {
        # Текст не з початку JSON - хвіст чужого поля: ховаємо все до першого цілого "ключ":.
        if ($s -notmatch '^[^"{]{0,16}\{') { $s = ([regex]'(?s)^.*?(?="[A-Za-z0-9_]+"\s*:|\z)').Replace($s, [System.Text.RegularExpressions.MatchEvaluator] { param($m) Hide-All $m.Value }, 1) }
        # Зайві лапки в імені чи track: значення тягнеться до наступного поля.
        $s = [regex]::Replace($s, '("(?:cardHolderName|firstName|familyName|track\d?)"\s*:\s*")(.*?)(?=",\s*"[A-Za-z0-9_]+"\s*:|"\s*\}|\z)', { param($m) $m.Groups[1].Value + (Hide-All $m.Groups[2].Value) }, 'IgnoreCase, Singleline')
    }
    $r = [regex]::Replace($s, "$pair)`"", [System.Text.RegularExpressions.MatchEvaluator] {
            param($m) '"' + $m.Groups[1].Value + '"' + $m.Groups[2].Value + '"' + (Hide-Value $m.Groups[1].Value $m.Groups[3].Value $false) + '"'
        })
    # Номер числом, без лапок: лишаємо перші 6 цифр.
    $r = [regex]::Replace($r, '("(?:pan|track\d?)"\s*:\s*\d{1,6})(\d+)', { param($m) $script:maskHits += 'pan'; $m.Groups[1].Value + ('0' * $m.Groups[2].Length) }, 'IgnoreCase')
    $r = [regex]::Replace($r, '(:\s*)(\d{15,19})(?=\s*[,}\]]|\s*\z)', { param($m) if ((Hide-CardRuns $m.Groups[2].Value) -ceq $m.Groups[2].Value) { $m.Value } else { $m.Groups[1].Value + '0' } })
    if ($clean) { return $r }
    # Обірваний кадр: останнє значення без закритих лапок.
    $r = [regex]::Replace($r, "$pair\\?)\z", [System.Text.RegularExpressions.MatchEvaluator] {
            param($m) '"' + $m.Groups[1].Value + '"' + $m.Groups[2].Value + '"' + (Hide-Value $m.Groups[1].Value $m.Groups[3].Value $true)
        })
    return (Hide-CardRuns $r)
}

# ---- Кадр і з'єднання ------------------------------------------------------
function New-Frame([byte[]]$data, [byte]$version = 1, [int]$lrcXor = 0) {
    $lrc = 0; foreach ($b in $data) { $lrc = $lrc -bxor $b }
    [byte[]]$f = @(0x02, 0x66, $version, [byte]($data.Length -shr 8), [byte]($data.Length -band 255)) + $data + @([byte]($lrc -bxor $lrcXor))
    return , $f
}
function ConvertTo-Hex([byte[]]$b) { ([BitConverter]::ToString($b) -replace '-', '').ToLower() }
function Get-NetError($e) { $x = $e.Exception.GetBaseException(); if ($x -is [System.Net.Sockets.SocketException]) { $x.SocketErrorCode.ToString() } else { $x.Message } }
function Open-Conn([int]$p, [int]$timeoutMs = 5000) {
    $script:connNo++; $id = $script:connNo
    $c = New-Object System.Net.Sockets.TcpClient; $c.NoDelay = $true
    $t0 = $clock.ElapsedMilliseconds; $err = $null
    try { $ar = $c.BeginConnect($script:addr, $p, $null, $null); if ($ar.AsyncWaitHandle.WaitOne($timeoutMs)) { $c.EndConnect($ar) } else { $err = 'timeout' } }
    catch { $err = Get-NetError $_ }
    Write-Rec 'connect' @{ port = $p; ms = $clock.ElapsedMilliseconds - $t0; error = $err }
    if ($err) { $c.Close(); return [pscustomobject]@{ ok = $false; error = $err } }
    return [pscustomobject]@{ ok = $true; error = $null; tcp = $c; id = $id }
}
function Close-Conn($c, [switch]$Abort) {
    if (-not $c -or -not $c.ok) { return }
    if ($Abort) { $c.tcp.LingerState = New-Object System.Net.Sockets.LingerOption($true, 0) }
    $c.tcp.Close(); $c.ok = $false; $script:connNo = $c.id; Write-Rec 'close' @{ by = 'script'; abort = [bool]$Abort }
}
# Надіслати байти й прочитати один кадр. Нічого сама не повторює.
function Invoke-Raw($c, [byte[]]$bytes, [string]$label) {
    $timeoutMs = $ReplyTimeoutSec * 1000; $script:connNo = $c.id; $sock = $c.tcp.Client
    $res = [pscustomobject]@{ state = ''; ms = 0; lrcOk = $false; json = $null; hash = '' }
    Write-Rec 'tx' @{ label = $label; hex = (ConvertTo-Hex $bytes) }
    $t0 = $clock.ElapsedMilliseconds; $buf = New-Object System.Collections.Generic.List[byte]; $chunks = @(); $tmp = New-Object byte[] 65536; $need = -1; $at = -1
    try {
        [void]$sock.Send($bytes)
        while ($true) {
            $left = $timeoutMs - ($clock.ElapsedMilliseconds - $t0); if ($left -le 0) { $res.state = 'timeout'; break }
            $sock.ReceiveTimeout = [int]$left; $n = $sock.Receive($tmp)
            if ($n -eq 0) { $res.state = 'closed'; break }
            $chunks += , @(($clock.ElapsedMilliseconds - $t0), $n)
            $part = New-Object byte[] $n; [Array]::Copy($tmp, $part, $n); $buf.AddRange($part)
            if ($at -lt 0) { for ($i = 0; $i + 4 -lt $buf.Count; $i++) { if ($buf[$i] -eq 2 -and $buf[$i + 1] -eq 0x66 -and $buf[$i + 2] -eq 1) { $at = $i; $need = $i + 6 + $buf[$i + 3] * 256 + $buf[$i + 4]; break } } }
            if ($need -ge 0 -and $buf.Count -ge $need) { $res.state = 'frame'; break }
        }
    }
    catch { $code = Get-NetError $_; $res.state = if ($code -eq 'TimedOut') { 'timeout' } else { "error:$code" } }
    $res.ms = $clock.ElapsedMilliseconds - $t0; $all = $buf.ToArray()
    if ($res.state -eq 'frame') {
        if ($sock.Poll(50000, 'SelectRead') -and $sock.Available -gt 0) { $n = $sock.Receive($tmp); $part = New-Object byte[] $n; [Array]::Copy($tmp, $part, $n); $all += $part }
        $len = $need - $at - 6; [byte[]]$data = if ($len -gt 0) { $all[($at + 5)..($at + 4 + $len)] } else { @() }
        $lrc = 0; foreach ($b in $data) { $lrc = $lrc -bxor $b }
        $res.lrcOk = ($lrc -eq $all[$need - 1]); $extra = $all.Length - $need; $text = $utf8.GetString($data)
        try { $res.json = $text | ConvertFrom-Json } catch { }
        $res.hash = (ConvertTo-Hex ([System.Security.Cryptography.SHA256]::Create().ComputeHash($data))).Substring(0, 16)
        $body = Hide-Card $text ($null -ne $res.json)
        $rec = @{ label = $label; state = 'frame'; ms = $res.ms; chunks = $chunks; skipped = $at; len = $len; lrc = ('{0:x2}' -f $all[$need - 1]); lrcOk = $res.lrcOk; jsonOk = ($null -ne $res.json); body = $body; masked = @($script:maskHits | Select-Object -Unique); extra = $extra }
        if ($extra -gt 0) { $rec.extraText = Hide-Card ($utf8.GetString($all[$need..($all.Length - 1)])) $false }
        Write-Rec 'rx' $rec
        if (-not $res.lrcOk -or $at -gt 0 -or $extra -gt 0 -or $null -eq $res.json) { $script:odd++; Add-Answer 'УВАГА, незвичний кадр' "$label lrcOk=$($res.lrcOk) jsonOk=$($null -ne $res.json) зайвих байтів=$extra" }
        if (-not $res.lrcOk) { $res.json = $null }              # пошкодженій відповіді не віримо
    }
    else {
        $rec = @{ label = $label; state = $res.state; ms = $res.ms; chunks = $chunks; bytes = $all.Length }
        if ($all.Length) { $rec.partial = Hide-Card ($utf8.GetString($all)) $false }
        Write-Rec 'rx' $rec; $c.ok = $false; $c.tcp.Close()
    }
    return $res
}
function Get-Request([string]$method, $params) {
    if ($Guarded -ccontains $method) { if (-not $script:ticket) { throw "Метод $method без підтвердження людини заборонено" } }
    elseif (($ReadOnly + 'ProbeUnknownMethod') -cnotcontains $method) { throw "Метод $method заборонено" }
    if (@('Purchase', 'Refund') -ccontains $method -and $params.transAmount -cne $AMOUNT -and -not ($Case -eq 'B1' -and $params.transAmount -ceq '1.00')) { throw 'Заборонена сума' }
    $o = [ordered]@{ method = $method }; if ($null -ne $params) { $o.params = $params }
    $f = New-Frame $utf8.GetBytes((ConvertTo-Json $o -Depth 5 -Compress)); return , $f
}
function Invoke-Method($c, [string]$method, $params = $null, [int]$pauseMs = 300) {
    if ($pauseMs) { Start-Sleep -Milliseconds $pauseMs }
    return Invoke-Raw $c (Get-Request $method $params) $method
}
function Wait-Live([int]$sec) {
    if ($script:conn -and $script:conn.ok) { return $script:conn }
    $t = $clock.ElapsedMilliseconds; $n = 0
    while ($true) {
        $n++; $script:conn = Open-Conn $script:usePort
        if ($script:conn.ok) { if ($n -gt 1) { Add-Answer "З'єднання відновлено" "з $n-ї спроби, $($clock.ElapsedMilliseconds - $t) мс" }; return $script:conn }
        if ($clock.ElapsedMilliseconds - $t -gt $sec * 1000) { return $null }
        Start-Sleep -Milliseconds 700
    }
}
function Get-Live { $c = Wait-Live 20; if (-not $c) { Stop-Run 2 "Термінал не відповідає: $($script:conn.error)" }; return $c }
function Ask([string]$method, $params = $null) { return Invoke-Method (Get-Live) $method $params }
function Get-Brief($r) {
    if ($r.state -ne 'frame') { return $r.state }
    if ($null -eq $r.json) { return 'кадр пошкоджено' }
    $s = "error=$($r.json.error)"; if ($r.json.errorCode) { $s += " $($r.json.errorCode) '$(Hide-CardRuns "$($r.json.errorDescription)")'" }
    if ($r.json.params.details) { $s += " details='$(Hide-CardRuns "$($r.json.params.details)")'" }
    return "$s, $($r.ms) мс"
}
function Get-LastBrief($p) {
    if (-not $p) { return 'params немає' }
    return "операція='$($p.originalTrnName)' сума='$($p.transAmount)' responseCode='$($p.responseCode)' transactionResult='$($p.transactionResult)' errorDetails='$(Hide-CardRuns "$($p.errorDetails)")' чек='$($p.invoiceNum)' uid='$($p.transactionUid)' дата='$($p.date) $($p.time)'"
}

# ---- Людина ----------------------------------------------------------------
function Show-Window([string]$text, [bool]$question) {
    Write-Rec 'window' @{ text = $text }
    if ($SelfTest) { $ok = ($SelfTest -eq 'Yes') }
    elseif (-not [Environment]::UserInteractive) { $ok = $false; Add-Answer 'Вікно' 'немає робочого столу, підтвердити нікому' }
    else {
        Write-Host '  >>> На екрані вікно. Відповісти має людина.'
        $type = if ($question) { 4 + 48 + 256 + 4096 + 65536 } else { 64 + 4096 + 65536 }
        $a = (New-Object -ComObject WScript.Shell).Popup($text, 240, 'Перевірка термінала', $type)
        $ok = if ($question) { $a -eq 6 } else { $a -eq 1 }
    }
    Write-Rec 'window-answer' @{ ok = $ok }; return $ok
}
function Confirm-Human([string]$text) {
    $script:ticket = $false
    if (-not (Show-Window "$text`n`nТак - почати. Ні - не починати." $true)) { Stop-Run 4 'Людина не підтвердила. Команду не надіслано.' }
    $script:ticket = $true
}

# ---- Журнал операцій -------------------------------------------------------
function Get-Ledger {
    $ops = [ordered]@{}
    if (Test-Path $ledgerPath) {
        foreach ($l in [System.IO.File]::ReadAllLines($ledgerPath)) {
            if (-not $l) { continue }
            $r = $l | ConvertFrom-Json; $k = "$($r.op)"; if (-not $ops.Contains($k)) { $ops[$k] = @{} }
            foreach ($q in $r.PSObject.Properties) { $ops[$k][$q.Name] = $q.Value }
        }
    }
    return $ops
}
function Set-Ledger([hashtable]$r) {
    $r = $r.Clone(); $r.time = (Get-Date).ToString('o')
    $fs = [System.IO.File]::Open($ledgerPath, 'Append', 'Write', 'Read'); $b = $utf8.GetBytes((ConvertTo-Json $r -Compress) + "`n"); $fs.Write($b, 0, $b.Length); $fs.Flush($true); $fs.Close()
    Write-Rec 'ledger' @{ record = $r }
}
function Get-Unknown { return @((Get-Ledger).Values | Where-Object { $_.fate -eq 'unknown' }) }
function Assert-Clear {
    $u = @(Get-Unknown)
    if ($u.Count) { Stop-Run 5 "Доля операції №$($u[0].op) ($($u[0].case)) невідома. Спершу -Case Recover; якщо не допомогло, -Case Witness -Op $($u[0].op)." }
}
function Find-Op([string]$from, [switch]$Open) {
    $all = @((Get-Ledger).Values | Where-Object { $_.method -eq 'Purchase' -and $_.fate -eq 'paid' -and (-not $Open -or -not $_.compensated) })
    $f = @($all | Where-Object { if ($Op) { $_.op -eq $Op } else { $_.case -eq $from } })
    if (-not $f.Count) { Stop-Run 7 'Немає відповідної успішної оплати. Дивіться -Case Status.' }
    return $f[-1]
}
# Правило успіху ще не виміряне, тому "оплачено" - лише коли згодні всі ознаки.
function Get-FateOf($r, [string]$uid, [string]$oldHash) {
    $p = $r.json.params
    if ($r.state -ne 'frame' -or -not $p -or $r.hash -eq $oldHash) { return 'unknown' }
    if ("$($p.transactionUid)" -and "$($p.transactionUid)" -cne $uid) { return 'unknown' }
    $tr = "$($p.transactionResult)" -replace '-', '_'; $rc = "$($p.responseCode)"
    if (-not $r.json.error -and $rc -match '^0+$' -and $tr -match '^APPROVED(_ONLINE|_OFFLINE)?$' -and "$($p.transAmount)" -match "^0*$AMOUNT$") { return 'paid' }
    if ($rc -notmatch '^0+$' -and $tr -match 'DECLINED|CANCELLED|FAILED|CONNECTION|TRY_AGAIN|ERROR|BLOCKED|INSUFFICIENT|UNSUPPORTED') { return 'notpaid' }
    return 'unknown'
}

# ---- Хід операції ----------------------------------------------------------
function Wait-Done([hashtable]$plan) {
    $start = $clock.ElapsedMilliseconds; $last = ''; $seen = @(); $cut = $false; $poked = $false; $early = $false
    while ($clock.ElapsedMilliseconds - $start -lt $WaitSec * 1000) {
        $c = Wait-Live 120; if (-not $c) { Add-Answer 'Хід операції' "термінал не відповідає: $($script:conn.error)"; return 'lost' }
        $r = Invoke-Method $c 'GetStatus'
        if ($null -eq $r.json) { Add-Answer 'GetStatus' (Get-Brief $r); continue }
        $s = "$($r.json.status)"; if (-not $s) { Add-Answer 'GetStatus без статусу' (Get-Brief $r); Start-Sleep 1; continue }
        if ($s -ne $last) { $seen += $s; $last = $s; Add-Answer 'Стан' "$s через $($clock.ElapsedMilliseconds - $start) мс" }
        if ($s -eq 'S02' -and -not $poked) {
            $poked = $true
            if ($plan.busy) { Invoke-Busy }
            if ($plan.cut -eq 'S02') { Close-Conn $script:conn; Add-Answer 'Розрив' "скрипт закрив з'єднання у S02"; $cut = $true; Start-Sleep 3 }
            if ($plan.interrupt) { Start-Sleep 1; Add-Answer 'Interrupt у S02' (Get-Brief (Ask 'Interrupt')) }
            continue
        }
        if (@('S04', 'S05') -contains $s -and -not $cut) {
            if ($plan.cut -eq 'card') { Close-Conn $script:conn; Add-Answer 'Розрив' "скрипт закрив з'єднання у $s"; $cut = $true; Start-Sleep 3; continue }
            if ($plan.cut -eq 'kill') { Add-Answer 'Аварія' "скрипт навмисно завершує себе у $s. Далі -Case Recover"; [Environment]::Exit(9) }
        }
        if ($s -eq 'S08') { Add-Answer 'S08' "несподіваний другий крок; Interrupt: $(Get-Brief (Ask 'Interrupt'))" }
        if ($s -eq 'S06') { Add-Answer 'S06' 'термінал вимагає Z-звіт'; break }
        if ($s -eq 'S00') {
            if (@($seen | Where-Object { $_ -ne 'S00' }).Count -or $clock.ElapsedMilliseconds - $start -gt 8000) { break }
            if (-not $early) { $early = $true; Add-Answer 'S00 до початку операції' 'чекаємо ще до 8 с' }
        }
    }
    if (@('S02', 'card', 'kill') -contains $plan.cut -and -not $cut) { Add-Answer 'Розрив' 'потрібний стан не впіймано, розриву НЕ було' }
    Add-Answer 'Послідовність станів' ($seen -join ' -> ')
    if (@('S00', 'S06') -notcontains $last) { return 'timeout' }
    return 'done'
}
function Invoke-Busy {
    Add-Answer 'PingDevice у S02' (Get-Brief (Ask 'PingDevice'))
    $l = Ask 'GetLastResult'; Add-Answer 'GetLastResult у S02' "$(Get-Brief $l); $(if ($l.hash -eq $script:busyHash) { 'СТАРИЙ результат' } else { 'інший' }); $(Get-LastBrief $l.json.params)"
    Add-Answer 'GetMerchantList у S02' (Get-Brief (Ask 'GetMerchantList'))
    Add-Answer 'Друга оплата, інший uid (чекаємо E06)' (Get-Brief (Ask 'Purchase' (Get-Pay)))
    Add-Answer 'Друга оплата, той самий uid (чекаємо E06 або E22)' (Get-Brief (Ask 'Purchase' $script:busyPay))
}
function Read-Outcome([hashtable]$o, [string]$oldHash, [bool]$quiet) {
    $l = Ask 'GetLastResult'; Add-Answer 'GetLastResult' "$(Get-Brief $l); $(Get-LastBrief $l.json.params)"
    $u = Ask 'GetResultByUid' ([ordered]@{ transactionUid = $o.uid }); Add-Answer 'GetResultByUid' "$(Get-Brief $u); $(Get-LastBrief $u.json.params)"
    $rc = Ask 'GetLastReceipt'; Add-Answer 'GetLastReceipt' "$(Get-Brief $rc); символів $("$($rc.json.params.receipt)".Length)"
    $src = $l; $f = Get-FateOf $l $o.uid $oldHash
    $twin = @((Get-Ledger).Values | Where-Object { $_.uid -ceq $o.uid -and $_.op -ne $o.op }).Count -gt 0
    if ($twin) { if ($f -eq 'paid' -and $oldHash -eq '-') { $f = 'unknown' } }        # той самий uid: старий успіх не видати за новий
    elseif ($f -eq 'unknown' -and "$($u.json.params.transactionUid)" -ceq $o.uid -and (Get-FateOf $u $o.uid '-') -eq 'paid') { $f = 'paid'; $src = $u }
    if ($f -eq 'unknown' -and $quiet) { $f = 'notpaid'; Add-Answer 'Пояснення' 'ознак успіху немає, картку не прикладали' }
    $p = $src.json.params; $rec = @{ op = $o.op; fate = $f }
    if ($f -eq 'paid') { $rec.invoice = "$($p.invoiceNum)"; $rec.rrn = "$($p.rrn)"; $rec.auth = "$($p.authCode)" }
    $rec.terminal = $rec.fate
    Set-Ledger $rec; if ($f -eq 'unknown') { $script:code = 5 }
    if ($f -eq 'paid' -and $o.target) { Set-Ledger @{ op = $o.target; compensated = $true } }
    Add-Answer "ДОЛЯ операції №$($o.op)" $(switch ($f) { 'paid' { 'УСПІШНА за ознаками термінала' } 'notpaid' { 'НЕ проведена' } default { 'НЕВІДОМА. Потрібні чек і виписка, далі -Case Witness' } })
    return $f
}
function Assert-Idle { $r = Ask 'GetStatus'; if ("$($r.json.status)" -ne 'S00') { Stop-Run 3 "Термінал зайнятий або не готовий: $(Get-Brief $r), status=$($r.json.status)" } }
# Підтвердження людини вже отримане. Запис у журнал операцій - ДО надсилання.
function Invoke-Op([string]$method, $params, [hashtable]$plan) {
    Assert-Clear; Assert-Idle; $before = Ask 'GetLastResult'
    # Межа лише для оплат: скасування й повернення вона не блокує ніколи.
    if ($method -eq 'Purchase' -and @((Get-Ledger).Values | Where-Object { $_.method -eq 'Purchase' }).Count -ge $MAX_PAY) { Stop-Run 5 "Досягнуто межі $MAX_PAY спроб оплати." }
    $n = (Get-Ledger).Count + 1
    $o = @{ op = $n; case = $Case; method = $method; uid = "$($params.transactionUid)"; fate = 'unknown' }; if ($plan.target) { $o.target = $plan.target }
    $c = Get-Live; $bytes = Get-Request $method $params
    Set-Ledger $o; Add-Answer "Операція №$n" "$method, $(if ($plan.noCard) { 'картку НЕ прикладати' } else { 'дійте за екраном термінала' })"
    if ($plan.cut -eq 'send') {
        $script:connNo = $c.id; Write-Rec 'tx' @{ label = $method; hex = (ConvertTo-Hex $bytes) }
        [void]$c.tcp.Client.Send($bytes); Close-Conn $c; Add-Answer 'Розрив' "одразу після надсилання $method, підтвердження не прочитано"
    }
    else {
        $a = Invoke-Raw $c $bytes $method; Add-Answer "Відповідь на $method" (Get-Brief $a)
        if ($a.json -and $a.json.error -eq $true) {
            $l = Ask 'GetLastResult'; Add-Answer 'Останній результат після відмови' $(if ($l.hash -eq $before.hash) { 'не змінився' } else { 'ЗМІНИВСЯ' })
            Set-Ledger @{ op = $n; fate = 'rejected'; terminal = 'notpaid' }; return 'rejected'
        }
    }
    Start-Sleep -Milliseconds 500
    $how = Wait-Done $plan
    if ($how -ne 'done') { Stop-Run 5 'Операція не завершилась у відведений час. Нічого не повторюйте. Далі -Case Recover.' }
    return Read-Outcome $o $before.hash ([bool]$plan.noCard)
}
function New-Uid { 't' + (Get-Date -Format 'yyMMdd') + 'x' + (Get-Date -Format 'HHmmssff') }     # без довгого ряду цифр: не сплутати з номером картки
function Get-Pay([string]$uid = (New-Uid)) { return [ordered]@{ transAmount = $AMOUNT; transCurrency = '980'; merchantId = "$($script:cfg.merchantId)"; transactionUid = $uid } }
function Get-Void([string]$inv) { return [ordered]@{ invoiceNum = $inv; merchantId = "$($script:cfg.merchantId)"; transactionUid = (New-Uid) } }
function Invoke-Cancel($t) {
    if (-not $t.invoice) { Stop-Run 7 "Немає номера чека оплати №$($t.op). Внесіть його з паперового чека: -Case Witness -Op $($t.op) -Fate paid -Invoice <номер> -Rrn <RRN>." }
    Confirm-Human "Скасувати оплату №$($t.op): 1.00 грн, чек термінала $($t.invoice)?`n`nЗвірте номер із паперовим чеком. Якщо не збігається - натисніть Ні."
    Add-Answer 'Скасування' (Invoke-Op 'Void' (Get-Void $t.invoice) @{ target = $t.op })
}

$main = {
    Write-Rec 'meta' @{ tool = 'ssi-test/1'; ps = $PSVersionTable.PSVersion.ToString(); os = [Environment]::OSVersion.VersionString; culture = (Get-Culture).Name; note = (Hide-CardRuns $Note) }
    Write-Host "=== $Case ==="
    $script:cfg = if (Test-Path $cfgPath) { [System.IO.File]::ReadAllText($cfgPath) | ConvertFrom-Json } else { $null }
    $noTouch = "Почати оплату 1.00 грн БЕЗ картки?`n`nКартку до термінала НЕ прикладати. Без картки гроші не спишуться.`n"

    # --- без термінала ---
    if ($Case -eq 'Find') {
        $nets = @(Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -match '^(10|192\.168|172\.(1[6-9]|2\d|3[01]))\.' } | ForEach-Object { $_.IPAddress -replace '\.\d+$', '' } | Select-Object -Unique)
        $try = foreach ($net in $nets) { foreach ($k in 1..254) { foreach ($p in 3000, 2000) { $t = New-Object System.Net.Sockets.TcpClient; [void]$t.BeginConnect("$net.$k", $p, $null, $null); [pscustomobject]@{ a = "$net.${k}:$p"; t = $t } } } }
        Start-Sleep 3; $found = @($try | Where-Object { $_.t.Client -and $_.t.Connected } | ForEach-Object { $_.a }); foreach ($x in $try) { $x.t.Close() }
        Add-Answer "Відкритий порт 3000 або 2000 у мережах $($nets -join ', ')" $(if ($found) { $found -join ', ' } else { 'ніде' }); return
    }
    if ($Case -eq 'Status') {
        foreach ($x in (Get-Ledger).Values) { Write-Host "  №$($x.op) $($x.case) $($x.method) доля=$($x.fate)$(if ($x.target) { " для №$($x.target)" })$(if ($x.compensated) { ' ГРОШІ ПОВЕРНУТО' }) чек=$($x.invoice) свідок=$($x.witness)$(if ($x.conflict) { ' РОЗБІЖНІСТЬ' })" }
        $left = @((Get-Ledger).Values | Where-Object { $_.method -eq 'Purchase' -and $_.fate -eq 'paid' -and -not $_.compensated } | ForEach-Object { "№$($_.op)" })
        Add-Answer 'Оплати, які ще треба скасувати' $(if ($left) { $left -join ', ' } else { 'немає' })
        Add-Answer 'Операції з невідомою долею' "$(@(Get-Unknown).Count)"; return
    }
    if ($Case -eq 'Witness') {
        $x = (Get-Ledger)["$Op"]; if (-not $x -or -not $Fate) { Stop-Run 7 'Потрібні -Op N і -Fate paid або notpaid. У -Note - що видно на чеку й у виписці.' }
        $r = @{ op = $Op; witness = $Fate; witnessNote = (Hide-CardRuns $Note) }
        if ($Invoice) { $r.invoice = $Invoice }; if ($Rrn) { $r.rrn = $Rrn }
        # terminal - що сказав сам термінал. Не згодні - рахуємо гірше: борг лишається чи повертається, доки обидва не згодні.
        $t = if ($x.terminal) { "$($x.terminal)" } else { "$($x.fate)" -replace '^rejected$', 'notpaid' }
        if ($t -eq 'unknown' -or $t -eq $Fate) { $r.conflict = $false; $back = ($Fate -eq 'paid'); if ($x.fate -ne 'rejected' -or $Fate -eq 'paid') { $r.fate = $Fate } }
        else {
            $r.conflict = $true; $back = $false; $r.fate = if ($x.target) { 'notpaid' } else { 'paid' }
            Add-Answer 'РОЗБІЖНІСТЬ' "термінал: $t, людина: $Fate. Зупиніться й опишіть це у звіті."
        }
        if ($x.target) {
            # Борг могла закрити й інша операція: повторне скасування чи повернення тієї самої оплати.
            $closed = @((Get-Ledger).Values | Where-Object { $_.target -eq $x.target -and $_.op -ne $Op -and $_.fate -eq 'paid' -and -not $_.conflict }).Count -gt 0
            Set-Ledger @{ op = $x.target; compensated = ($back -or $closed) }
        }
        Set-Ledger $r; Add-Answer "Свідчення для №$Op" "$Fate $(Hide-CardRuns $Note)"; return
    }
    if ($Case -eq 'Pack') {
        $rep = Join-Path $Session 'agent-report.md'; if (-not (Test-Path $rep)) { Stop-Run 7 "Немає звіту агента: $rep" }
        foreach ($d in (Get-ChildItem $Session -Recurse -Filter '*.md')) {
            $txt = [System.IO.File]::ReadAllText($d.FullName); foreach ($m in @($script:cfg.merchants)) { if ($m) { $txt = $txt.Replace("$m", '') } }
            $script:maskHits = @(); [void](Hide-CardRuns $txt); if ($script:maskHits.Count) { Stop-Run 7 "У файлі $($d.Name) є число, схоже на номер картки. Приберіть його й повторіть." }
        }
        $ops = @((Get-Ledger).Values)
        Add-Answer 'Операцій усього; без свідчення людини' "$($ops.Count); $(@($ops | Where-Object { $_.fate -ne 'rejected' -and -not $_.witness }).Count)"
        Add-Answer 'Оплат, за якими гроші не повернуто' "$(@($ops | Where-Object { $_.method -eq 'Purchase' -and $_.fate -eq 'paid' -and -not $_.compensated }).Count)"
        $script:pack = "$Session-$(Get-Date -Format 'yyyyMMdd-HHmm').zip"; return
    }

    # --- адреса термінала ---
    $script:addr = if ($Ip) { $Ip } else { "$($script:cfg.ip)" }
    if (-not $script:addr) { Stop-Run 7 'Перший запуск: -Case A1 -Ip <адреса термінала>.' }
    if ($SelfTest -and $script:addr -ne '127.0.0.1') { Stop-Run 7 '-SelfTest дозволено лише для 127.0.0.1. На справжньому терміналі відповідає людина.' }
    if ($Case -ne 'A1') {
        if (-not $script:cfg.port) { Stop-Run 7 'Спершу успішний -Case A1.' }
        if ($script:addr -ne $script:cfg.ip) { Stop-Run 7 'Адреса інша, ніж в A1. Для іншої адреси повторіть A1.' }
        $script:usePort = [int]$script:cfg.port
    }
    if ($Case -match '^(B\d|C\d+|Cancel|Refund)$') {
        if (-not $script:cfg.merchantId) { Stop-Run 7 'Мерчант не визначений. Повторіть A1 з -Merchant <номер>.' }
        if ($Case -notmatch '^C1[24]$') { Assert-Clear }
    }

    switch ($Case) {
        'A1' {
            try {
                $busy = @(Get-NetTCPConnection -RemoteAddress $script:addr -ErrorAction SilentlyContinue | ForEach-Object { "$((Get-Process -Id $_.OwningProcess -ErrorAction SilentlyContinue).ProcessName):$($_.RemotePort) $($_.State)" } | Select-Object -Unique -First 10)
                Add-Answer "Інші програми, з'єднані з терміналом" $(if ($busy) { $busy -join '; ' } else { 'немає' })
            }
            catch { Write-Rec 'note' @{ text = 'Get-NetTCPConnection недоступний' } }
            $script:usePort = 0
            foreach ($p in $(if ($Port) { @($Port) } else { @(3000, 2000) })) {
                $c = Open-Conn $p; if (-not $c.ok) { Add-Answer "Порт $p" $c.error; continue }
                $r = Invoke-Method $c 'PingDevice'; Add-Answer "Порт $p, PingDevice" (Get-Brief $r)
                if ($r.json) { $script:usePort = $p; $script:conn = $c; break }
                Close-Conn $c
            }
            if (-not $script:usePort) { Stop-Run 2 'SSI JSON не відповів. Перевірте адресу, спільну мережу, відкритий застосунок банку. Протокол на терміналі вмикає банк.' }
            $h = Open-Conn ($script:usePort + 1) 3000; Add-Answer "HTTP-порт $($script:usePort + 1)" $(if ($h.ok) { 'відкритий' } else { $h.error }); Close-Conn $h
            Assert-Idle
            $ti = Ask 'GetTerminalInfo'; $i = $ti.json.params
            Add-Answer 'GetTerminalInfo' "$(Get-Brief $ti); модель '$($i.terminalModel)$($i.model)'; застосунок '$($i.currentApp.name)' версія '$($i.currentApp.versionName)'"
            $ids = @()
            foreach ($m in 'GetMerchantList', 'GetMerchantListDetailed', 'GetMultiPosBankListDetailed') {
                $r = Ask $m; Add-Answer $m "$(Get-Brief $r); мерчантів '$($r.json.params.merchantCount)' банків '$($r.json.params.bankCount)'"
                foreach ($x in @($r.json.params.merchantList)) { if ($x -is [string]) { $ids += $x } elseif ($x.merchantId) { $ids += "$($x.merchantId)" } }
            }
            $ids = @($ids | Where-Object { $_ } | Select-Object -Unique)
            if ($Merchant -and $ids.Count -and $ids -cnotcontains $Merchant) { Stop-Run 7 "На терміналі немає мерчанта $Merchant. Є: $($ids -join ', ')" }
            $mer = if ($Merchant) { $Merchant } elseif ($ids.Count -eq 1) { $ids[0] } else { '' }
            $l = Ask 'GetLastResult'; Add-Answer 'GetLastResult' "$(Get-Brief $l); $(Get-LastBrief $l.json.params)"
            if ($l.json.params) { Add-Answer 'Ключі результату' (($l.json.params.PSObject.Properties.Name) -join ', ') }
            $r = Ask 'GetLastReceipt'; $rc = "$($r.json.params.receipt)"; Add-Answer 'GetLastReceipt' "$(Get-Brief $r); символів $($rc.Length); $(if ($rc.TrimStart().StartsWith('<')) { 'XML' } elseif ($rc) { 'текст' } else { 'порожній' })"
            Add-Answer 'Дані картки відкритим текстом' $(if ($script:exposed.Count) { "ТАК: $(($script:exposed.Keys | Sort-Object) -join ', ') (у файлах замінено)" } else { 'ні' })
            $r = Ask 'GetResultByUid' ([ordered]@{ transactionUid = 'probe-none' }); Add-Answer 'GetResultByUid, невідомий uid' "$(Get-Brief $r); $(Get-LastBrief $r.json.params)"
            foreach ($m in 'GetLastReport', 'GetLastReportReceipt') { Add-Answer $m (Get-Brief (Ask $m)) }
            $new = [ordered]@{ ip = $script:addr; port = $script:usePort; merchantId = $mer; merchants = $ids; model = "$($i.terminalModel)$($i.model)"; app = "$($i.currentApp.name) $($i.currentApp.versionName)"; lastHash = $l.hash }
            [System.IO.File]::WriteAllText($cfgPath, (ConvertTo-Json $new), $utf8)
            if ($mer) { Add-Answer 'Мерчант' $mer } else { Add-Answer 'ПОТРІБЕН ВИБІР' "мерчантів: $($ids.Count) ($($ids -join ', ')). Запитайте людину й повторіть A1 з -Merchant <номер>." }
        }
        'A2' {
            foreach ($pause in 300, 0) {
                $ms = @(); $bad = 0
                foreach ($k in 1..15) { $r = Invoke-Method (Get-Live) 'GetStatus' $null $pause; if ($r.json) { $ms += $r.ms } else { $bad++ } }
                $s = @($ms | Sort-Object)
                Add-Answer "GetStatus x15, пауза $pause мс (плюс 50 мс читання)" $(if ($s.Count) { "мін $($s[0]) медіана $($s[[int][Math]::Floor($s.Count / 2)]) макс $($s[-1]) мс, збоїв $bad" } else { 'усі збої' })
            }
            $a = Get-Live; $b = Open-Conn $script:usePort
            if ($b.ok) {
                Add-Answer "Друге з'єднання, PingDevice у другому" (Get-Brief (Invoke-Method $b 'PingDevice'))
                Add-Answer '  PingDevice у першому після цього' (Get-Brief (Invoke-Method $a 'PingDevice')); Close-Conn $b
            }
            else { Add-Answer "Друге з'єднання" $b.error }
            Close-Conn $a
            foreach ($abort in $false, $true) {
                $t = $clock.ElapsedMilliseconds; $c = Wait-Live 60; if (-not $c) { Stop-Run 2 "Після закриття з'єднання термінал понад 60 с не приймає нове." }
                Add-Answer "Нове з'єднання після $(if ($abort) { 'аварійного (RST)' } else { 'звичайного' }) закриття" "$($clock.ElapsedMilliseconds - $t) мс; PingDevice: $(Get-Brief (Invoke-Method $c 'PingDevice'))"
                if (-not $abort) { Close-Conn $c -Abort }
            }
        }
        'A3' {
            $alive = 0; $dead = ''; [void](Ask 'PingDevice')
            foreach ($idle in @(2, 5, 8, 12, 20, 30, 60) | Where-Object { $_ -le $MaxIdleSec }) {
                $c = Get-Live; Start-Sleep -Seconds $idle; $r = Invoke-Method $c 'PingDevice' $null 0
                if ($r.state -eq 'frame') { $alive = $idle } else { $dead = "$idle с ($($r.state))"; break }
            }
            Add-Answer "Простій з'єднання" "живе після $alive с; $(if ($dead) { "розірвано після $dead" } else { 'розриву немає' })"
        }
        'A4' {
            $ping = $utf8.GetBytes('{"method":"PingDevice"}')
            $bad = @(
                @('невідомий метод (чекаємо E05)', (Get-Request 'ProbeUnknownMethod' $null)),
                @('хибний LRC (чекаємо E02)', (New-Frame $ping 1 255)),
                @('битий JSON (чекаємо E03)', (New-Frame $utf8.GetBytes('{"method":"PingDevice"'))),
                @('версія 02 (чекаємо E01)', (New-Frame $ping 2)))
            foreach ($k in $bad) {
                Start-Sleep -Milliseconds 300; Add-Answer $k[0] (Get-Brief (Invoke-Raw (Get-Live) $k[1] $k[0]))
                Add-Answer '  PingDevice після цього' (Get-Brief (Ask 'PingDevice'))
            }
            Assert-Idle; Add-Answer 'Interrupt у спокої (чекаємо E08)' (Get-Brief (Ask 'Interrupt')); Assert-Idle
        }
        'A5' {
            $l = Ask 'GetLastResult'; Add-Answer 'GetLastResult' "$(Get-Brief $l); $(Get-LastBrief $l.json.params)"
            Add-Answer 'Порівняно з A1' $(if ($l.hash -eq $script:cfg.lastHash) { 'НЕ змінився: ручної оплати тут немає' } else { 'змінився: ручна оплата потрапляє в останній результат' })
            $r = Ask 'GetLastReceipt'; Add-Answer 'GetLastReceipt' "$(Get-Brief $r); символів $("$($r.json.params.receipt)".Length)"
        }
        { @('A6', 'A8') -contains $_ } {
            $c = Open-Conn $script:usePort; Add-Answer "З'єднання" $(if ($c.ok) { 'є' } else { $c.error })
            if ($c.ok) {
                $script:conn = $c; Add-Answer 'PingDevice' (Get-Brief (Invoke-Method $c 'PingDevice'))
                if ($c.ok) { $s = Invoke-Method $c 'GetStatus'; Add-Answer 'GetStatus' "$(Get-Brief $s), status=$($s.json.status)" }
            }
        }
        'A7' {
            $down = $null; $up = $null; $t0 = $clock.ElapsedMilliseconds
            while ($clock.ElapsedMilliseconds - $t0 -lt 420000) {
                $c = Open-Conn $script:usePort 2000; $ok = $false
                if ($c.ok) { $ok = ($null -ne (Invoke-Method $c 'PingDevice' $null 0).json); Close-Conn $c }
                $now = $clock.ElapsedMilliseconds - $t0
                if (-not $ok -and $null -eq $down) { $down = $now; Add-Answer 'Термінал зник' "через $now мс" }
                if ($ok -and $null -ne $down) { $up = $now; break }
                if ($null -eq $down -and $now -gt 120000) { break }
                Start-Sleep 2
            }
            Add-Answer 'Термінал повернувся' $(if ($null -ne $up) { "через $($up - $down) мс" } elseif ($null -eq $down) { 'не зникав за 120 с' } else { 'НЕ повернувся за відведений час' })
            if ($null -ne $up) { $l = Ask 'GetLastResult'; Add-Answer 'GetLastResult після перезавантаження' "$(Get-Brief $l); $(Get-LastBrief $l.json.params)" }
        }
        'B1' {
            Confirm-Human "Надіслати три навмисно хибні запити оплати?`n`nКартку НЕ прикладати. Якщо термінал усе ж попросить картку, скрипт перерве операцію сам."
            $p1 = Get-Pay; $p1.merchantId = 'PROBE00000000'; Add-Answer 'ХИБНИЙ МЕРЧАНТ (чекаємо E07)' (Invoke-Op 'Purchase' $p1 @{ noCard = $true; interrupt = $true })
            $p2 = Get-Pay; $p2.transAmount = '1.00'; Add-Answer 'СУМА З КРАПКОЮ (чекаємо E09)' (Invoke-Op 'Purchase' $p2 @{ noCard = $true; interrupt = $true })
            $p3 = Get-Pay; $p3.Remove('merchantId'); Add-Answer 'БЕЗ МЕРЧАНТА (чекаємо E04)' (Invoke-Op 'Purchase' $p3 @{ noCard = $true; interrupt = $true })
        }
        'B2' { Confirm-Human "${noTouch}Чекаємо, доки термінал припинить операцію сам."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ noCard = $true }) }
        'B3' { Confirm-Human "${noTouch}Скрипт сам перерве операцію."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ noCard = $true; interrupt = $true }) }
        'B4' { Confirm-Human "${noTouch}Коли термінал попросить картку, натисніть на ньому скасування (червона кнопка або хрестик)."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ noCard = $true }) }
        'B5' {
            Confirm-Human "${noTouch}Під час очікування скрипт надішле зайві запити оплати, потім перерве операцію."
            $script:busyPay = Get-Pay; $script:busyHash = (Ask 'GetLastResult').hash
            [void](Invoke-Op 'Purchase' $script:busyPay @{ noCard = $true; interrupt = $true; busy = $true })
        }
        'B6' { Confirm-Human "${noTouch}Скрипт розірве зв'язок, підключиться знову й перерве операцію."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ noCard = $true; cut = 'S02'; interrupt = $true }) }
        'B7' { Confirm-Human "${noTouch}Спершу відкрийте кришку принтера термінала. Скрипт перерве операцію."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ noCard = $true; interrupt = $true }) }
        'C1' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн.`n`nПрикладіть картку безконтактно, коли попросить термінал."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ }) }
        'C2' {
            $t = Find-Op 'C1'; Confirm-Human "Надіслати ще раз той самий номер операції, що й в оплати №$($t.op)?`n`nКартку НЕ прикладати. Якщо операція почнеться, скрипт її перерве."
            Add-Answer 'ПОВТОР ТОГО САМОГО uid (чекаємо E22)' (Invoke-Op 'Purchase' (Get-Pay $t.uid) @{ noCard = $true; interrupt = $true })
        }
        'C3' {
            $t = Find-Op 'C1' -Open; Invoke-Cancel $t; Assert-Clear
            if (-not (Get-Ledger)["$($t.op)"].compensated) { Stop-Run 5 "Скасування не вдалося, повтор не перевіряємо. Поверніть гроші: -Case Refund -Op $($t.op)." }
            Confirm-Human "Перевірити дві відмови: повторне скасування чека $($t.invoice) і скасування неіснуючого чека 999999?`n`nКартку НЕ прикладати."
            Add-Answer 'ПОВТОРНЕ СКАСУВАННЯ' (Invoke-Op 'Void' (Get-Void $t.invoice) @{ noCard = $true; interrupt = $true })
            if ([long]('0' + ("$($t.invoice)" -replace '\D', '')) -lt 900000) { Add-Answer 'СКАСУВАННЯ НЕІСНУЮЧОГО ЧЕКА' (Invoke-Op 'Void' (Get-Void '999999') @{ noCard = $true; interrupt = $true }) }
        }
        'C4' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн.`n`nВСТАВТЕ картку чіпом. Якщо термінал попросить, введіть PIN."; [void](Invoke-Op 'Purchase' (Get-Pay ([guid]::NewGuid().ToString())) @{ }) }
        { @('C5', 'Refund') -contains $_ } {
            $t = Find-Op 'C4' -Open; if (-not $t.rrn -and $By -ne 'auth') { Stop-Run 7 'RRN невідомий. Внесіть його через Witness.' }
            Confirm-Human "Повернути 1.00 грн за оплатою №$($t.op) (RRN $($t.rrn))?`n`nЯкщо термінал попросить картку, дайте ту саму."
            $p = [ordered]@{ transAmount = $AMOUNT; transCurrency = '980' }; if ($By -ne 'auth') { $p.rrn = "$($t.rrn)" }; if ($By -ne 'rrn') { $p.authCode = "$($t.auth)" }
            $p.merchantId = "$($script:cfg.merchantId)"; $p.transactionUid = New-Uid
            Add-Answer "ПОВЕРНЕННЯ за '$By'" (Invoke-Op 'Refund' $p @{ target = $t.op })
        }
        'C6' { Confirm-Human "ОПЛАТА 1.00 грн, яку банк має ВІДХИЛИТИ.`n`nПрикладіть картку, підготовлену для відмови."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ }) }
        'C7' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн із розривом зв'язку на старті.`n`nЯкщо термінал попросить картку, прикладіть її."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ cut = 'send' }) }
        'C8' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн із розривом зв'язку після картки.`n`nПрикладіть картку, коли попросить термінал."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ cut = 'card' }) }
        'C9' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн. Після картки скрипт навмисно завершиться аварійно.`n`nПрикладіть картку, коли попросить термінал."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ cut = 'kill' }) }
        'C10' {
            Confirm-Human "ОПЛАТА 1.00 грн БЕЗ ІНТЕРНЕТУ.`n`nНаступне вікно скаже, коли вимкнути інтернет. Агент у цей час може не відповідати, це нормально."
            if (-not (Show-Window "Вимкніть інтернет магазину: витягніть кабель провайдера з роутера. Роутер і Wi-Fi лишіть увімкненими. Мобільний інтернет термінала теж вимкніть.`n`nВимкнули - натисніть OK. Далі прикладіть картку, коли попросить термінал." $false)) { Stop-Run 4 'Людина не відповіла. Команду не надіслано.' }
            try { [void](Invoke-Op 'Purchase' (Get-Pay) @{ }) } finally { [void](Show-Window 'Увімкніть інтернет назад і натисніть OK.' $false) }
        }
        'C11' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн після збою інтернету.`n`nПрикладіть картку, коли попросить термінал."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ }) }
        'C12' {
            foreach ($x in @((Get-Ledger).Values | Where-Object { $_.fate -ne 'rejected' })) { $r = Ask 'GetResultByUid' ([ordered]@{ transactionUid = "$($x.uid)" }); Add-Answer "uid операції №$($x.op) ($($x.case), $($x.method), $($x.fate))" "$(Get-Brief $r); $(Get-LastBrief $r.json.params)" }
        }
        'C13' {
            Assert-Idle; $b = Ask 'GetLastResult'; $r = Ask 'Echo' ([ordered]@{ merchantId = "$($script:cfg.merchantId)" }); Add-Answer 'Echo' (Get-Brief $r)
            Start-Sleep -Milliseconds 500; [void](Wait-Done @{ }); $l = Ask 'GetLastResult'
            Add-Answer 'GetLastResult після Echo' "$(if ($l.hash -eq $b.hash) { 'НЕ змінився' } else { 'ПЕРЕЗАПИСАНО' }); $(Get-LastBrief $l.json.params)"
        }
        { @('C14', 'C16') -contains $_ } {
            $m = 'XReport'
            if ($Case -eq 'C16') { $m = 'ZReport'; Confirm-Human "ЗАКРИТИ ЗМІНУ НА ТЕРМІНАЛІ (Z-звіт)?`n`nЦе справжнє закриття дня в банку, повернути його не можна. Лише після останнього покупця." }
            Assert-Idle; $r = Ask $m ([ordered]@{ merchantId = "$($script:cfg.merchantId)"; isDetailReport = $true }); Add-Answer $m (Get-Brief $r)
            if ($r.json -and -not $r.json.error) { Start-Sleep -Milliseconds 500; [void](Wait-Done @{ }) }
            $g = Ask 'GetLastReport'; $q = $g.json.params
            Add-Answer 'GetLastReport' "$(Get-Brief $g); оплат $($q.totalSaleCount) на $($q.totalSaleAmount); повернень $($q.totalRefundCount) на $($q.totalRefundAmount); скасувань $($q.totalVoidCount) на $($q.totalVoidAmount); рядків $(@($q.transactions | Where-Object { $_ }).Count)"
            Add-Answer 'GetLastReportReceipt' (Get-Brief (Ask 'GetLastReportReceipt'))
        }
        'C15' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн із ВИМКНЕННЯМ ТЕРМІНАЛА.`n`nПрикладіть картку й одразу вимкніть термінал. Потім увімкніть його й відкрийте застосунок банку."; [void](Invoke-Op 'Purchase' (Get-Pay) @{ }) }
        'Cancel' { if (-not $Op) { Stop-Run 7 'Потрібен -Op N.' }; Invoke-Cancel (Find-Op '' -Open) }
        'Recover' {
            $how = Wait-Done @{ }; if ($how -ne 'done') { Stop-Run 5 "Термінал досі не у спокої ($how). Опишіть, що на його екрані." }
            $u = @(Get-Unknown); if ($u.Count) { [void](Read-Outcome $u[-1] '-' $false) } else { Add-Answer 'Операцій із невідомою долею' 'немає' }
        }
    }
}
try { . $main }
catch {
    if ($_.Exception.Message -ne 'STOP-RUN') {
        $script:code = 1; Write-Rec 'fatal' @{ text = $_.Exception.Message; line = $_.InvocationInfo.ScriptLineNumber }
        Write-Host "  ЗБІЙ СКРИПТА: $($_.Exception.Message) (рядок $($_.InvocationInfo.ScriptLineNumber)). Грошовий крок не повторюйте, запустіть -Case Recover."
    }
}
finally {
    Close-Conn $script:conn; Write-Rec 'end' @{ code = $script:code; oddFrames = $script:odd }; $log.Close(); $lock.Close()
    if ($script:pack -and -not $script:code) { Compress-Archive -Path (Join-Path $Session '*') -DestinationPath $script:pack -Force; Write-Host "  ГОТОВО. Файл для передачі: $($script:pack)" }
    Write-Host "=== $Case завершено, код $($script:code) ==="
}
exit $script:code
