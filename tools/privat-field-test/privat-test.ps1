# Перевірка POS-термінала ПриватБанку за протоколом ECR JSON. Запускає агент, порядок - в privat-test-agent.md.
#   powershell -ExecutionPolicy Bypass -File privat-test.ps1 -Case A1 -Ip 192.168.1.50
# Windows PowerShell 5.1. Нічого не встановлює. Надсилає дані лише терміналу.
# Кожен крок, здатний списати гроші або закрити зміну, людина підтверджує у вікні на екрані. Сума зашита: 1.00 грн.
# Дані картки замінюються ДО запису на диск. З'єднання з терміналом монопольне: 1С перед прогоном закрити.
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('A1', 'A2', 'A3', 'A4', 'A5', 'B2', 'B3', 'B4', 'C1', 'C2', 'C3', 'C4', 'C5', 'C6', 'C7', 'C8', 'C9', 'C10', 'C11',
        'C12', 'C13', 'C14', 'C15', 'C16', 'Cancel', 'Refund', 'Recover', 'Witness', 'Status', 'Pack')]
    [string]$Case,
    [string]$Ip, [int]$Port = 0, [ValidatePattern('^\d{0,2}$')][string]$Merchant = '',
    [int]$Op = 0, [ValidateSet('', 'paid', 'notpaid')][string]$Fate = '', [string]$Note = '', [string]$Invoice = '', [string]$Rrn = '',
    [string]$Session = (Join-Path (Get-Location).Path 'privat-session'),
    [int]$WaitSec = 300, [int]$ReplyTimeoutSec = 20, [int]$MaxIdleSec = 60,
    [ValidateSet('', 'Yes', 'No')][string]$SelfTest = ''      # лише для 127.0.0.1: відповідь замість вікна
)
$ErrorActionPreference = 'Stop'
$AMOUNT = '1.00'; $MAX_PAY = 30; $POLL_MS = 500
$utf8 = New-Object System.Text.UTF8Encoding($false)
try { [Console]::OutputEncoding = $utf8 } catch { }
# Дозволено лише назване тут. ServiceMessage - за видом: correctTransaction міняє суму оплати, тож його немає.
$ReadOnly = @('PingDevice', 'CheckConnection', 'GetTerminalInfo', 'GetReceiptInfo', 'Audit')
$Service = @('identify', 'getLastStatMsgCode', 'getMaskList', 'interrupt')
$Guarded = @('Purchase', 'Withdrawal', 'Refund', 'Verify')    # лише після підтвердження у вікні

if (-not (Test-Path $Session)) { New-Item -ItemType Directory -Path $Session | Out-Null }
$Session = (Resolve-Path $Session).Path
try { $lock = [System.IO.File]::Open((Join-Path $Session '.lock'), 'OpenOrCreate', 'ReadWrite', 'None') }
catch { Write-Host 'СТОП: інший запуск цього скрипта ще триває. Дочекайтесь його завершення.'; exit 6 }
$num = @(Get-ChildItem $Session -Filter '*.jsonl' | Where-Object { $_.Name -match '^\d\d\d-' }).Count + 1
$runName = '{0:d3}-{1}' -f $num, $Case
$log = [System.IO.File]::Open((Join-Path $Session "$runName.jsonl"), 'Create', 'Write', 'Read')
$clock = [System.Diagnostics.Stopwatch]::StartNew()
$script:seq = 0; $script:connNo = 0; $script:conn = $null; $script:maskHits = @(); $script:exposed = @{}; $script:odd = 0
$script:ticket = $false; $script:code = 0; $script:pack = ''; $script:caseName = $Case; $script:link = 0; $script:refundSum = ''
$cfgPath = Join-Path $Session 'session.json'; $ledgerPath = Join-Path $Session 'ledger.jsonl'; $sumPath = Join-Path $Session 'summary.txt'

function Write-Rec([string]$ev, [hashtable]$data) {
    $script:seq++
    $o = [ordered]@{ seq = $script:seq; t = $clock.ElapsedMilliseconds; wall = (Get-Date).ToString('o'); case = $script:caseName; ev = $ev; conn = $script:connNo }
    if ($script:caseName -cne $Case) { $o.link = $script:link }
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
        '^(cardHolderName|pinBlock|otpCode|OTPpassword|phoneNumber)$' { $n = $v -replace '[^\s/*]', 'A'; break }
        '^(card)?expir(y|e|ation)Date$' { $n = $v -replace '\d', '0'; break }
        '^(merchant|merchantId|terminalId|rrn|rrnExt|invoiceNumber)$' { break }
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

# ---- Кадр і з'єднання: JSON, у кінці 0x00 ------------------------------------
function ConvertTo-Hex([byte[]]$b) { ([BitConverter]::ToString($b) -replace '-', '').ToLower() }
function Get-NetError($e) { $x = $e.Exception.GetBaseException(); if ($x -is [System.Net.Sockets.SocketException]) { $x.SocketErrorCode.ToString() } else { $x.Message } }
function Open-Conn([int]$timeoutMs = 5000) {
    $script:connNo++; $id = $script:connNo
    $c = New-Object System.Net.Sockets.TcpClient; $c.NoDelay = $true
    $t0 = $clock.ElapsedMilliseconds; $err = $null
    try { $ar = $c.BeginConnect($script:addr, $script:usePort, $null, $null); if ($ar.AsyncWaitHandle.WaitOne($timeoutMs)) { $c.EndConnect($ar) } else { $err = 'timeout' } }
    catch { $err = Get-NetError $_ }
    Write-Rec 'connect' @{ port = $script:usePort; ms = $clock.ElapsedMilliseconds - $t0; error = $err }
    if ($err) { $c.Close(); return [pscustomobject]@{ ok = $false; error = $err } }
    return [pscustomobject]@{ ok = $true; error = $null; tcp = $c; id = $id; buf = (New-Object System.Collections.Generic.List[byte]); chunks = 0; sent = 0 }
}
function Close-Conn($c) {
    if (-not $c -or -not $c.ok) { return }
    $c.tcp.Close(); $c.ok = $false; $script:connNo = $c.id; Write-Rec 'close' @{ by = 'script' }
}
function Assert-Allowed([string]$method, $params) {
    if ($method -ceq 'ServiceMessage') { if ($Service -cnotcontains "$($params.msgType)") { throw "Службове повідомлення $($params.msgType) заборонено" }; return }
    if ($Guarded -ccontains $method) { if (-not $script:ticket) { throw "Метод $method без підтвердження людини заборонено" } }
    elseif ($ReadOnly -cnotcontains $method) { throw "Метод $method заборонено" }
    if ($method -ceq 'Purchase' -and $params.amount -cne $AMOUNT) { throw 'Заборонена сума' }
    if ($method -ceq 'Refund' -and $params.amount -cne $(if ($script:refundSum) { $script:refundSum } else { $AMOUNT })) { throw 'Заборонена сума' }
}
function Send-Msg($c, [string]$method, $params) {
    Assert-Allowed $method $params
    $o = [ordered]@{ method = $method; step = 0 }; if ($null -ne $params) { $o.params = $params }
    [byte[]]$b = $utf8.GetBytes((ConvertTo-Json $o -Depth 5 -Compress)) + @([byte]0)
    if ($method -ceq 'PingDevice') { $b = @([byte]0) + $b }                    # хендшейк: 0x00 ще й на початку
    $gap = 100 - ($clock.ElapsedMilliseconds - $c.sent); if ($gap -gt 0) { Start-Sleep -Milliseconds $gap }
    $script:connNo = $c.id; Write-Rec 'tx' @{ label = $method; hex = (ConvertTo-Hex $b) }
    $c.sent = $clock.ElapsedMilliseconds
    try { [void]$c.tcp.Client.Send($b); return $true }
    catch { Write-Rec 'rx' @{ label = $method; state = "error:$(Get-NetError $_)"; bytes = 0 }; $c.ok = $false; $c.tcp.Close(); return $false }
}
# Один наступний кадр. Операція й опитування йдуть одним з'єднанням, тож кадр розбирає той, хто чекає.
function Read-Msg($c, [int]$timeoutMs, [string]$label) {
    $t0 = $clock.ElapsedMilliseconds; $tmp = New-Object byte[] 65536; $script:connNo = $c.id
    while ($true) {
        $at = $c.buf.IndexOf([byte]0)
        if ($at -eq 0) { $c.buf.RemoveAt(0); continue }
        if ($at -gt 0) {
            [byte[]]$data = $c.buf.GetRange(0, $at).ToArray(); $c.buf.RemoveRange(0, $at + 1)
            $text = $utf8.GetString($data); $json = $null; try { $json = $text | ConvertFrom-Json } catch { }
            $body = Hide-Card $text ($null -ne $json)
            Write-Rec 'rx' @{ label = $(if ($json) { "$($json.method)" } else { $label }); state = 'frame'; len = $data.Length; chunks = $c.chunks; jsonOk = ($null -ne $json); body = $body; masked = @($script:maskHits | Select-Object -Unique) }
            $c.chunks = 0
            if ($null -eq $json) { $script:odd++; Add-Answer 'УВАГА, незвичний кадр' "$label, не JSON, байтів $($data.Length)" }
            return [pscustomobject]@{ state = 'frame'; json = $json; ms = $clock.ElapsedMilliseconds - $c.sent }
        }
        $left = $timeoutMs - ($clock.ElapsedMilliseconds - $t0); $state = ''
        if ($left -le 0) { return [pscustomobject]@{ state = 'timeout'; json = $null; ms = $timeoutMs } }
        try {
            $c.tcp.Client.ReceiveTimeout = [int]$left; $n = $c.tcp.Client.Receive($tmp)
            if ($n -eq 0) { $state = 'closed' }
            else { $part = New-Object byte[] $n; [Array]::Copy($tmp, $part, $n); $c.buf.AddRange($part); $c.chunks++; continue }
        }
        catch { $e = Get-NetError $_; if ($e -eq 'TimedOut') { continue }; $state = "error:$e" }
        $rec = @{ label = $label; state = $state; bytes = $c.buf.Count }; if ($c.buf.Count) { $rec.partial = Hide-Card ($utf8.GetString($c.buf.ToArray())) $false }
        Write-Rec 'rx' $rec; $c.ok = $false; $c.tcp.Close()
        return [pscustomobject]@{ state = $state; json = $null; ms = $clock.ElapsedMilliseconds - $t0 }
    }
}
function Get-StatCode($j) { if ("$($j.params.msgType)" -ceq 'getLastStatMsgCode') { return "$($j.params.LastStatMsgCode)" }; return $null }

# Запит і остаточна відповідь на нього. Доки її немає, раз на 0,5 с питаємо стан, як це робить драйвер.
function Invoke-Method([string]$method, $params, [hashtable]$plan = @{}, [int]$waitMs = 0) {
    if (-not $waitMs) { $waitMs = $ReplyTimeoutSec * 1000 }
    $c = $script:conn
    $r = [pscustomobject]@{ state = ''; json = $null; ms = 0; seen = @(); cut = $false }
    if (-not (Send-Msg $c $method $params)) { $r.state = 'lost'; return $r }
    $t0 = $clock.ElapsedMilliseconds; $lastPoll = $t0; $asked = $false; $poked = $false
    if ($plan.cut -eq 'send') { Close-Conn $c; $r.state = 'cut'; $r.cut = $true; Add-Answer 'Розрив' "одразу після надсилання $method"; return $r }
    while ($clock.ElapsedMilliseconds - $t0 -lt $waitMs) {
        $m = Read-Msg $c 100 $method
        if ($m.state -eq 'frame' -and $m.json) {
            $code = Get-StatCode $m.json
            if ($null -ne $code) {
                $asked = $false
                if (-not $r.seen.Count -or $r.seen[-1] -ne $code) { $r.seen += $code; Add-Answer 'Стан' "$code через $($clock.ElapsedMilliseconds - $t0) мс" }
                # 1, 3, 6, 10 після очікування картки (9): картку вже прикладено.
                if ($plan.cut -and @('1', '3', '6', '10') -contains $code -and $r.seen -contains '9') {
                    if ($plan.cut -eq 'kill') { Add-Answer 'Аварія' "скрипт навмисно завершує себе у стані $code. Далі -Case Recover"; [Environment]::Exit(9) }
                    Close-Conn $c; $r.state = 'cut'; $r.cut = $true; Add-Answer 'Розрив' "скрипт закрив з'єднання у стані $code"; return $r
                }
                if ($method -ceq 'ServiceMessage' -and "$($params.msgType)" -ceq 'getLastStatMsgCode') { $r.state = 'frame'; $r.json = $m.json; $r.ms = $clock.ElapsedMilliseconds - $t0; return $r }
            }
            elseif ("$($m.json.method)" -ceq $method -and $method -cne 'ServiceMessage') { $r.state = 'frame'; $r.json = $m.json; $r.ms = $clock.ElapsedMilliseconds - $t0; break }
            elseif ($method -ceq 'ServiceMessage') { $r.state = 'frame'; $r.json = $m.json; $r.ms = $clock.ElapsedMilliseconds - $t0; break }
            else { Add-Answer 'Службова відповідь' "$($m.json.params.msgType) error=$($m.json.error) '$(Hide-CardRuns "$($m.json.errorDescription)")'" }
        }
        elseif ($m.state -ne 'frame' -and $m.state -ne 'timeout') { $r.state = 'lost'; Add-Answer "З'єднання втрачено" $m.state; return $r }
        $now = $clock.ElapsedMilliseconds
        if ($plan.interrupt -and -not $poked -and ($r.seen -contains '9' -and $now - $t0 -gt 3500 -or $now - $t0 -gt 15000)) {
            $poked = $true; if (-not (Send-Msg $c 'ServiceMessage' ([ordered]@{ msgType = 'interrupt' }))) { $r.state = 'lost'; return $r }
        }
        # Немає відповіді на опитування понад 5 с - питаємо знову.
        if ($now - $lastPoll -ge $POLL_MS -and (-not $asked -or $now - $lastPoll -gt 5000) -and $method -cne 'ServiceMessage') {
            $lastPoll = $now; $asked = $true
            if (-not (Send-Msg $c 'ServiceMessage' ([ordered]@{ msgType = 'getLastStatMsgCode' }))) { $r.state = 'lost'; return $r }
        }
    }
    if (-not $r.state) { $r.state = 'timeout'; $rec = @{ label = $method; state = 'timeout'; bytes = $c.buf.Count }; if ($c.buf.Count) { $rec.partial = Hide-Card ($utf8.GetString($c.buf.ToArray())) $false }; Write-Rec 'rx' $rec }
    if ($r.seen.Count) { Add-Answer 'Послідовність станів' ($r.seen -join ' -> ') }
    if ($plan.cut -and -not $r.cut) { Add-Answer 'Розрив' 'потрібний стан не впіймано, розриву НЕ було' }
    return $r
}
# Хендшейк протоколу: Ping, розрив, Identify, розрив, основне з'єднання. У записі це окремий крок Link.
function Connect-Terminal([int]$sec = 20) {
    if ($script:conn -and $script:conn.ok) { return $true }
    $t0 = $clock.ElapsedMilliseconds; $n = 0; $script:caseName = 'Link'; $done = $false
    try {
        while (-not $done) {
            $n++; $script:link++; $script:conn = Open-Conn
            if ($script:conn.ok) {
                $p = Invoke-Method 'PingDevice' $null @{} 5000
                if ($p.json) {
                    Close-Conn $script:conn; Start-Sleep -Milliseconds 300; $script:conn = Open-Conn
                    if ($script:conn.ok) {
                        $script:ident = Invoke-Method 'ServiceMessage' ([ordered]@{ msgType = 'identify' }) @{} 5000
                        Close-Conn $script:conn; Start-Sleep -Milliseconds 300; $script:conn = Open-Conn; $done = $script:conn.ok
                    }
                }
                else { Close-Conn $script:conn }
            }
            if ($done) { break }
            if ($clock.ElapsedMilliseconds - $t0 -gt $sec * 1000) { break }
            Start-Sleep -Milliseconds 1000
        }
    }
    finally { $script:caseName = $Case }
    if ($done -and $n -gt 1) { Add-Answer "З'єднання відновлено" "з $n-ї спроби, $($clock.ElapsedMilliseconds - $t0) мс" }
    return $done
}
function Assert-Live([int]$sec = 20) { if (-not (Connect-Terminal $sec)) { Stop-Run 2 "Термінал не відповідає. Закрийте 1С і касові програми, перевірте адресу." } }
function Get-Brief($r) {
    if ($null -eq $r.json) { return $r.state }
    $p = $r.json.params
    return "error=$($r.json.error) responseCode='$($p.responseCode)' '$(Hide-CardRuns "$($r.json.errorDescription)")', $($r.ms) мс"
}
function Get-Facts($p) { return "сума='$($p.amount)' txnType='$($p.txnType)' trnStatus='$($p.trnStatus)' чек='$($p.invoiceNumber)' rrn='$($p.rrn)' дата='$($p.date) $($p.time)' каса='$((Get-Date).ToString('HH:mm:ss'))'" }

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
# "Оплачено" - лише коли згодні всі ознаки. "Не проведено" - лише за кодом, що це прямо каже. Решта - невідомо.
function Get-FateOf($json, [string]$sum) {
    $p = $json.params; $rc = "$($p.responseCode)"
    if ($json.error -eq $false -and $rc -ceq '0000' -and "$($p.amount)" -ceq $sum -and "$($p.invoiceNumber)") { return 'paid' }
    if ($json.error -eq $false -and $rc -match '^0*10$' -and "$($p.invoiceNumber)") { return 'partial' }
    if ($json.error -eq $true -and (@('1001', '1002', '1003', '1005', '1006', '1007') -contains $rc -or ($rc -match '^0?\d{2,3}$' -and $rc -notmatch '^0*(10)?$'))) { return 'notpaid' }
    return 'unknown'
}

# ---- Хід операції ----------------------------------------------------------
# За останнім чеком термінала: наш він, лише якщо номер новий, а вид і сума ті самі.
function Read-ByReceipt([hashtable]$o) {
    $t0 = $clock.ElapsedMilliseconds
    while ($clock.ElapsedMilliseconds - $t0 -lt $WaitSec * 1000) {
        $s = Invoke-Method 'ServiceMessage' ([ordered]@{ msgType = 'getLastStatMsgCode' }); if ($s.state -eq 'lost') { Assert-Live 120; continue }
        if (-not $s.json -or $s.seen.Count -eq 0 -or $s.seen[-1] -eq '0' -or $clock.ElapsedMilliseconds - $t0 -gt 60000) { break }
        Start-Sleep -Milliseconds $POLL_MS
    }
    $g = Invoke-Method 'GetReceiptInfo' ([ordered]@{ invoiceNumber = '' }); $p = $g.json.params
    Add-Answer 'Останній чек термінала' "$(Get-Brief $g); $(Get-Facts $p)"
    if (-not "$($p.invoiceNumber)" -or "$($p.invoiceNumber)" -ceq "$($o.before)") { Add-Answer 'Пояснення' 'чек той самий, що до операції: нашої операції термінал не показує'; return @{ fate = 'unknown'; p = $null } }
    $kind = @{ Purchase = '1'; Refund = '2', '5'; Withdrawal = '3' }[$o.method]
    if ($kind -notcontains "$($p.txnType)") { return @{ fate = 'unknown'; p = $null } }
    return @{ fate = (Get-FateOf $g.json "$($o.sum)"); p = $p }
}
# Номер останнього чека - щоразу свіжий: інакше чужий чи раніше засвідчений чек видався б за чек нової операції.
function Read-Before {
    $script:link++; $script:caseName = 'Before'
    try { $g = Invoke-Method 'GetReceiptInfo' ([ordered]@{ invoiceNumber = '' }) } finally { $script:caseName = $Case }
    if (-not $g.json) { Stop-Run 2 'Термінал не віддав останнього чека. Без нього долю операції не з''ясувати, тож команду не надіслано.' }
    $inv = "$($g.json.params.invoiceNumber)"
    if (-not $inv -and $g.json.error -ne $false -and "$($g.json.errorDescription)" -notmatch 'log file is empty') { Stop-Run 2 "Термінал відповів помилкою замість останнього чека: $(Get-Brief $g). Команду не надіслано. Проведіть звичайну оплату на терміналі без каси й повторіть." }
    return $inv
}
# Підтвердження людини вже отримане. Запис у журнал операцій - ДО надсилання.
function Invoke-Op([string]$method, $params, [hashtable]$plan) {
    Assert-Clear
    if ($method -eq 'Purchase' -and @((Get-Ledger).Values | Where-Object { $_.method -eq 'Purchase' }).Count -ge $MAX_PAY) { Stop-Run 5 "Досягнуто межі $MAX_PAY спроб оплати." }
    Assert-Live; $before = Read-Before
    $n = (Get-Ledger).Count + 1
    $o = @{ op = $n; case = $Case; method = $method; fate = 'unknown'; before = $before; sum = $(if ($plan.sum) { $plan.sum } else { $AMOUNT }) }; if ($plan.target) { $o.target = $plan.target }
    Set-Ledger $o; Add-Answer "Операція №$n" "$method, $(if ($plan.noCard) { 'картку НЕ прикладати' } else { 'дійте за екраном термінала' })"
    $r = Invoke-Method $method $params $plan ($WaitSec * 1000)
    if ($r.json) {
        Add-Answer "Відповідь на $method" "$(Get-Brief $r); $(Get-Facts $r.json.params)"
        return Set-Outcome $o @{ fate = (Get-FateOf $r.json $o.sum); p = $r.json.params }
    }
    if ($r.state -eq 'timeout') { Stop-Run 5 'Операція не завершилась у відведений час. Нічого не повторюйте. Далі -Case Recover.' }
    Start-Sleep 3; Assert-Live 120
    return Set-Outcome $o (Read-ByReceipt $o)
}
function Set-Outcome([hashtable]$o, [hashtable]$x) {
    $f = $x.fate; $p = $x.p; $rec = @{ op = $o.op; fate = $f }
    if ($f -eq 'partial') { $rec.fate = 'paid'; $rec.partial = "$($p.amount)" }
    if ($rec.fate -eq 'paid') { $rec.invoice = "$($p.invoiceNumber)"; $rec.rrn = "$($p.rrn)" }
    $rec.terminal = $rec.fate
    Set-Ledger $rec; if ($f -eq 'unknown') { $script:code = 5 }
    if ($f -eq 'paid' -and $o.target) { Set-Ledger @{ op = $o.target; compensated = $true } }
    Add-Answer "ДОЛЯ операції №$($o.op)" $(switch ($f) { 'paid' { 'УСПІШНА за ознаками термінала' } 'partial' { "СХВАЛЕНО ЧАСТКОВО: $($p.amount). Скасуйте: -Case Cancel -Op $($o.op)" } 'notpaid' { 'НЕ проведена' } default { 'НЕВІДОМА. Потрібні чек і виписка, далі -Case Witness' } })
    return $rec.fate
}
function Get-Pay { return [ordered]@{ amount = $AMOUNT; discount = ''; facepay = 'false'; merchantId = $script:mer } }
function Invoke-Pay([hashtable]$plan) { return Invoke-Op 'Purchase' (Get-Pay) $plan }
function Read-Receipt([string]$inv, [string]$title) {
    Assert-Live; $g = Invoke-Method 'GetReceiptInfo' ([ordered]@{ invoiceNumber = $inv }); Add-Answer $title "$(Get-Brief $g); $(Get-Facts $g.json.params)"
    return $g
}
function Invoke-Cancel($t) {
    if (-not $t.invoice) { Stop-Run 7 "Немає номера чека оплати №$($t.op). Внесіть його з паперового чека: -Case Witness -Op $($t.op) -Fate paid -Invoice <номер> -Rrn <RRN>." }
    Confirm-Human "Скасувати оплату №$($t.op): $(if ($t.partial) { $t.partial } else { $AMOUNT }) грн, чек термінала $($t.invoice)?`n`nЗвірте номер із паперовим чеком. Якщо не збігається - натисніть Ні."
    $f = Invoke-Op 'Withdrawal' ([ordered]@{ invoiceNumber = $t.invoice }) @{ target = $t.op; sum = $t.partial }; Add-Answer 'Скасування' $f
}

$main = {
    Write-Rec 'meta' @{ tool = 'privat-test/1'; ps = $PSVersionTable.PSVersion.ToString(); os = [Environment]::OSVersion.VersionString; culture = (Get-Culture).Name; note = (Hide-CardRuns $Note) }
    Write-Host "=== $Case ==="
    $script:cfg = if (Test-Path $cfgPath) { [System.IO.File]::ReadAllText($cfgPath) | ConvertFrom-Json } else { $null }
    $noTouch = "Почати оплату 1.00 грн БЕЗ картки?`n`nКартку до термінала НЕ прикладати. Без картки гроші не спишуться.`n"

    # --- без термінала ---
    if ($Case -eq 'Status') {
        foreach ($x in (Get-Ledger).Values) { Write-Host "  №$($x.op) $($x.case) $($x.method) доля=$($x.fate)$(if ($x.partial) { " ЧАСТКОВО $($x.partial)" })$(if ($x.target) { " для №$($x.target)" })$(if ($x.compensated) { ' ГРОШІ ПОВЕРНУТО' }) чек=$($x.invoice) свідок=$($x.witness)$(if ($x.conflict) { ' РОЗБІЖНІСТЬ' })" }
        $left = @((Get-Ledger).Values | Where-Object { $_.method -eq 'Purchase' -and $_.fate -eq 'paid' -and -not $_.compensated } | ForEach-Object { "№$($_.op)" })
        Add-Answer 'Оплати, які ще треба скасувати' $(if ($left) { $left -join ', ' } else { 'немає' })
        Add-Answer 'Операції з невідомою долею' "$(@(Get-Unknown).Count)"; return
    }
    if ($Case -eq 'Witness') {
        $x = (Get-Ledger)["$Op"]; if (-not $x -or -not $Fate) { Stop-Run 7 'Потрібні -Op N і -Fate paid або notpaid. У -Note - що видно на чеку й у виписці.' }
        $r = @{ op = $Op; witness = $Fate; witnessNote = (Hide-CardRuns $Note) }
        if ($Invoice) { $r.invoice = $Invoice }; if ($Rrn) { $r.rrn = $Rrn }
        # terminal - що сказав сам термінал. Не згодні - рахуємо гірше: борг лишається чи повертається, доки обидва не згодні.
        $t = if ($x.terminal) { "$($x.terminal)" } else { "$($x.fate)" }
        if ($t -eq 'unknown' -or $t -eq $Fate) { $r.fate = $Fate; $r.conflict = $false; $back = ($Fate -eq 'paid') }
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
            $script:maskHits = @(); [void](Hide-CardRuns ([System.IO.File]::ReadAllText($d.FullName)))
            if ($script:maskHits.Count) { Stop-Run 7 "У файлі $($d.Name) є число, схоже на номер картки. Приберіть його й повторіть." }
        }
        $ops = @((Get-Ledger).Values)
        Add-Answer 'Операцій усього; без свідчення людини' "$($ops.Count); $(@($ops | Where-Object { -not $_.witness }).Count)"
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
    }
    $script:usePort = if ($Case -ne 'A1') { [int]$script:cfg.port } elseif ($Port) { $Port } else { 2000 }
    $script:mer = if ($Merchant) { $Merchant } elseif ($script:cfg.merchant) { "$($script:cfg.merchant)" } else { '0' }
    if ($Case -match '^(B\d|C\d+|Cancel|Refund)$' -and $Case -notmatch '^C1[2346]$') { Assert-Clear }

    switch ($Case) {
        'A1' {
            try {
                $busy = @(Get-NetTCPConnection -RemoteAddress $script:addr -ErrorAction SilentlyContinue | ForEach-Object { "$((Get-Process -Id $_.OwningProcess -ErrorAction SilentlyContinue).ProcessName):$($_.RemotePort) $($_.State)" } | Select-Object -Unique -First 10)
                Add-Answer "Інші програми, з'єднані з терміналом (мають бути закриті)" $(if ($busy) { $busy -join '; ' } else { 'немає' })
            }
            catch { Write-Rec 'note' @{ text = 'Get-NetTCPConnection недоступний' } }
            Assert-Live
            Add-Answer 'Identify' "$(Get-Brief $script:ident); $($script:ident.json.params.vendor) $($script:ident.json.params.model)"
            $k = Invoke-Method 'CheckConnection' ([ordered]@{}); Add-Answer "Зв'язок термінала з банком" (Get-Brief $k)
            $i = Invoke-Method 'GetTerminalInfo' ([ordered]@{}); Add-Answer 'GetTerminalInfo' "$(Get-Brief $i); версія '$($i.json.params.version)'"
            $script:cfg = [pscustomobject]@{ ip = $script:addr; port = $script:usePort; merchant = $script:mer; model = "$($script:ident.json.params.vendor) $($script:ident.json.params.model)"; version = "$($i.json.params.version)" }
            [System.IO.File]::WriteAllText($cfgPath, (ConvertTo-Json $script:cfg), $utf8); Add-Answer 'Індекс мерчанта для операцій' "$($script:mer) (змінити: -Merchant N)"
        }
        'A2' {
            Assert-Live; $m = Invoke-Method 'ServiceMessage' ([ordered]@{ msgType = 'getMaskList' })
            $keys = @($m.json.params.PSObject.Properties | Where-Object { $_.Name -match '^\d+$' }); Add-Answer 'Маски мерчантів' "$(Get-Brief $m); мерчантів $($keys.Count)"
        }
        'A3' {
            $alive = 0; $dead = ''; Assert-Live
            foreach ($idle in @(2, 5, 8, 12, 20, 30, 60) | Where-Object { $_ -le $MaxIdleSec }) {
                Assert-Live; Start-Sleep -Seconds $idle; $r = Invoke-Method 'ServiceMessage' ([ordered]@{ msgType = 'getLastStatMsgCode' })
                if ($r.state -eq 'frame' -or $r.seen.Count) { $alive = $idle } else { $dead = "$idle с ($($r.state))"; break }
            }
            Add-Answer "Простій з'єднання" "живе після $alive с; $(if ($dead) { "розірвано після $dead" } else { 'розриву немає' })"
        }
        'A4' {
            $g = Read-Receipt '' 'Останній чек'
            if (-not $g.json) { Stop-Run 2 'Термінал не віддав останнього чека.' }
            Add-Answer 'Дані картки відкритим текстом' $(if ($script:exposed.Count) { "ТАК: $(($script:exposed.Keys | Sort-Object) -join ', ') (у файлах замінено)" } else { 'ні' })
        }
        'A5' {
            Assert-Live
            if (-not (Show-Window "Витягніть мережевий кабель КОМП'ЮТЕРА (або вимкніть його Wi-Fi) і натисніть OK." $false)) { Stop-Run 4 'Людина не відповіла.' }
            Start-Sleep 30; $script:conn.tcp.Close(); $script:conn.ok = $false; Write-Rec 'close' @{ by = 'script' }     # термінал про це не дізнається
            if (-not (Show-Window 'Увімкніть мережу назад, дочекайтесь зв''язку й натисніть OK.' $false)) { Stop-Run 4 'Людина не відповіла.' }
            $t = $clock.ElapsedMilliseconds; $ok = Connect-Terminal 180
            Add-Answer 'Термінал відпустив мертву сесію' $(if ($ok) { "через $($clock.ElapsedMilliseconds - $t) мс" } else { 'НЕ відпустив за 180 с' })
        }
        'B2' { Confirm-Human "${noTouch}Чекаємо, доки термінал припинить операцію сам."; [void](Invoke-Pay @{ noCard = $true }) }
        'B3' { Confirm-Human "${noTouch}Скрипт сам перерве операцію."; [void](Invoke-Pay @{ noCard = $true; interrupt = $true }) }
        'B4' { Confirm-Human "${noTouch}Коли термінал попросить картку, натисніть на ньому скасування (червона кнопка)."; [void](Invoke-Pay @{ noCard = $true }) }
        'C1' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн.`n`nПрикладіть картку безконтактно, коли попросить термінал."; [void](Invoke-Pay @{}) }
        'C2' {
            $t = Find-Op 'C1'; Confirm-Human "Надіслати таку саму оплату одразу після проведеної №$($t.op)?`n`nКартку НЕ прикладати. Якщо операція почнеться, скрипт її перерве."
            Add-Answer 'ПОВТОР ОПЛАТИ (чи буде 1008?)' (Invoke-Pay @{ noCard = $true; interrupt = $true })
        }
        'C3' {
            Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн, яку одразу скасуємо.`n`nПрикладіть картку, коли попросить термінал."
            if ((Invoke-Pay @{}) -ne 'paid') { Stop-Run 5 'Оплата не проведена, скасовувати нічого.' }
            Invoke-Cancel (@((Get-Ledger).Values | Where-Object { $_.case -eq 'C3' -and $_.method -eq 'Purchase' })[-1]); [void](Read-Receipt '' 'Чек скасування')
        }
        'C4' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн.`n`nВСТАВТЕ картку чіпом. Якщо термінал попросить, введіть PIN."; [void](Invoke-Pay @{}) }
        { @('C5', 'Refund') -contains $_ } {
            $t = Find-Op 'C1' -Open; if (-not $t.rrn) { Stop-Run 7 'RRN невідомий. Внесіть його через Witness.' }
            $sum = $AMOUNT; if ($t.partial) { if ("$($t.partial)" -notmatch '^0\.\d\d$') { Stop-Run 7 "Незрозуміла часткова сума '$($t.partial)'." }; $sum = "$($t.partial)"; $script:refundSum = $sum }
            Confirm-Human "Повернути $sum грн за оплатою №$($t.op) (RRN $($t.rrn))?`n`nЯкщо термінал попросить картку, дайте ту саму."
            Add-Answer 'ПОВЕРНЕННЯ' (Invoke-Op 'Refund' ([ordered]@{ amount = $sum; discount = ''; merchantId = $script:mer; rrn = "$($t.rrn)" }) @{ target = $t.op; sum = $sum })
        }
        'C6' {
            Confirm-Human "ОПЛАТА 1.00 грн, яку банк має ВІДХИЛИТИ.`n`nПрикладіть картку, підготовлену для відмови."; [void](Invoke-Pay @{})
            [void](Read-Receipt '' 'Останній чек після відмови')
        }
        'C7' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн із розривом зв'язку на старті.`n`nЯкщо термінал попросить картку, прикладіть її."; [void](Invoke-Pay @{ cut = 'send' }) }
        'C8' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн із розривом зв'язку після картки.`n`nПрикладіть картку, коли попросить термінал."; [void](Invoke-Pay @{ cut = 'card' }) }
        'C9' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн. Після картки скрипт навмисно завершиться аварійно.`n`nПрикладіть картку, коли попросить термінал."; [void](Invoke-Pay @{ cut = 'kill' }) }
        'C10' {
            Confirm-Human "ОПЛАТА 1.00 грн БЕЗ ІНТЕРНЕТУ.`n`nНаступне вікно скаже, коли вимкнути інтернет. Агент у цей час може не відповідати, це нормально."
            if (-not (Show-Window "Вимкніть інтернет магазину: витягніть кабель провайдера з роутера. Роутер і Wi-Fi лишіть увімкненими. Мобільний інтернет термінала теж вимкніть.`n`nВимкнули - натисніть OK. Далі прикладіть картку, коли попросить термінал." $false)) { Stop-Run 4 'Людина не відповіла. Команду не надіслано.' }
            try { [void](Invoke-Pay @{}) } finally { [void](Show-Window 'Увімкніть інтернет назад і натисніть OK.' $false) }
        }
        'C11' { Confirm-Human "СПРАВЖНЯ ОПЛАТА 1.00 грн після збою інтернету.`n`nПрикладіть картку, коли попросить термінал."; [void](Invoke-Pay @{}) }
        'C12' { $t = Find-Op 'C1'; [void](Read-Receipt $t.invoice "Чек оплати №$($t.op) за номером") }
        'C13' {
            foreach ($x in @((Get-Ledger).Values | Where-Object { $_.fate -eq 'paid' -and $_.invoice })) { [void](Read-Receipt $x.invoice "Чек операції №$($x.op) ($($x.case), $($x.method))") }
        }
        { @('C14', 'C16') -contains $_ } {
            $m = 'Audit'; if ($Case -eq 'C16') { $m = 'Verify'; Assert-Clear; Confirm-Human "ЗАКРИТИ ЗМІНУ НА ТЕРМІНАЛІ (звірка, мерчант $($script:mer); 0 - усі)?`n`nЦе справжнє закриття дня в банку, повернути його не можна. Лише після останнього покупця." }
            Assert-Live; $r = Invoke-Method $m ([ordered]@{ merchantId = $script:mer }) @{} ($WaitSec * 1000)
            Add-Answer "$m, мерчант $($script:mer)" "$(Get-Brief $r); символів чека $("$($r.json.params.receipt)".Length)"
        }
        'C15' {
            Confirm-Human "ОПЛАТА 1.00 грн карткою, на якій МЕНШЕ 1.00 грн.`n`nТермінал може схвалити частину суми. Прикладіть картку, коли попросить термінал."; [void](Invoke-Pay @{})
            [void](Read-Receipt '' 'Чек після часткового схвалення')
        }
        'Cancel' { if (-not $Op) { Stop-Run 7 'Потрібен -Op N.' }; Invoke-Cancel (Find-Op '' -Open); [void](Read-Receipt '' 'Чек скасування') }
        'Recover' {
            $u = @(Get-Unknown); if (-not $u.Count) { Add-Answer 'Операцій із невідомою долею' 'немає'; return }
            Assert-Live 120; [void](Set-Outcome $u[-1] (Read-ByReceipt $u[-1]))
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
