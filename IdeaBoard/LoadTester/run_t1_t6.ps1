param(
    [int]$Port = 50707,
    [string]$BinDir = ""
)

$ErrorActionPreference = "Continue"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot = Split-Path -Parent $ScriptDir

if ([string]::IsNullOrWhiteSpace($BinDir)) {
    $BinDir = Join-Path $RepoRoot "x64\Release"
}

$ServerExe = Join-Path $BinDir "BoardServer.exe"
$TallyExe  = Join-Path $BinDir "TallyService.exe"
$ClientExe = Join-Path $BinDir "ParticipantClient.exe"
$TesterExe = Join-Path $BinDir "LoadTester.exe"

foreach ($exe in @($ServerExe, $TallyExe, $ClientExe, $TesterExe)) {
    if (-not (Test-Path $exe)) {
        Write-Error "Missing binary: $exe. Build Solution in Release|x64 first."
        exit 1
    }
}

$Results = @()

function Record-Test($Id, $Passed, $Details) {
    $status = if ($Passed) { "PASS" } else { "FAIL" }
    Write-Host "[$status] $Id : $Details" -ForegroundColor $(if ($Passed) { "Green" } else { "Red" })
    $script:Results += [PSCustomObject]@{
        Test    = $Id
        Status  = $status
        Details = $Details
    }
}

function Invoke-Req {
    param(
        [string]$ClientId,
        [string]$ReqId,
        [string]$Op,
        [string[]]$ReqArgs = @(),
        [switch]$Hello,
        [switch]$Quit
    )
    $cmdArgs = @("--mode", "single", "--port", "$Port", "--id", $ClientId, "--req-id", $ReqId, "--op", $Op)
    if ($Hello) { $cmdArgs += "--hello" }
    if ($Quit)  { $cmdArgs += "--quit" }
    foreach ($a in $ReqArgs) {
        $cmdArgs += @("--arg", $a)
    }
    $out = & $TesterExe @cmdArgs 2>$null
    return ($out -join "`n").Trim()
}

function Stop-LabProcesses {
    foreach ($name in @("ParticipantClient", "BoardServer", "TallyService")) {
        Get-Process -Name $name -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 300
}

Stop-LabProcesses
Push-Location $BinDir

try {
    # --- T1: Запуск сервера, TallyService і 3 клієнтів (A, B, C) + PROBE ---
    $serverProc = Start-Process -FilePath $ServerExe -ArgumentList "--port", "$Port" -WorkingDirectory $BinDir -PassThru
    Start-Sleep -Milliseconds 400
    $tallyProc = Get-Process -Name "TallyService" -ErrorAction SilentlyContinue | Select-Object -First 1

    $cA = Start-Process -FilePath $ClientExe -ArgumentList "--port", "$Port", "--id", "A" -WorkingDirectory $BinDir -PassThru
    $cB = Start-Process -FilePath $ClientExe -ArgumentList "--port", "$Port", "--id", "B" -WorkingDirectory $BinDir -PassThru
    $cC = Start-Process -FilePath $ClientExe -ArgumentList "--port", "$Port", "--id", "C" -WorkingDirectory $BinDir -PassThru
    Start-Sleep -Milliseconds 300

    $pidsAlive = ($null -ne $serverProc) -and (-not $serverProc.HasExited) -and
                 ($null -ne $tallyProc)  -and (-not $tallyProc.HasExited) -and
                 (-not $cA.HasExited) -and (-not $cB.HasExited) -and (-not $cC.HasExited)

    $rA = Invoke-Req -ClientId "A" -ReqId "10" -Op "PROBE" -ReqArgs @("tokA") -Hello -Quit
    $rB = Invoke-Req -ClientId "B" -ReqId "11" -Op "PROBE" -ReqArgs @("tokB") -Hello -Quit
    $rC = Invoke-Req -ClientId "C" -ReqId "12" -Op "PROBE" -ReqArgs @("tokC") -Hello -Quit

    $t1Ok = $pidsAlive -and ($rA -match ";OK;tokA") -and ($rB -match ";OK;tokB") -and ($rC -match ";OK;tokC")
    Record-Test "T1" $t1Ok "ServerPID=$($serverProc.Id), TallyPID=$($tallyProc.Id), Clients=$($cA.Id),$($cB.Id),$($cC.Id)"

    # --- T2: Контрольний сценарій Варіанту 4 ---
    # Тривалість кожної фази 5000 мс (мінімум за протоколом)
    $resStart = Invoke-Req -ClientId "A" -ReqId "20" -Op "START" -ReqArgs @("5000", "5000") -Hello
    $add1 = Invoke-Req -ClientId "A" -ReqId "21" -Op "ADD" -ReqArgs @("I1", "Dark Theme") -Hello
    $add2 = Invoke-Req -ClientId "B" -ReqId "22" -Op "ADD" -ReqArgs @("I2", "Fast Search") -Hello
    $add3 = Invoke-Req -ClientId "B" -ReqId "23" -Op "ADD" -ReqArgs @("I3", "AI Code Review") -Hello
    $add4 = Invoke-Req -ClientId "C" -ReqId "24" -Op "ADD" -ReqArgs @("I4", "Auto Deploy") -Hello

    $t2AddOk = ($resStart -match ";OK;IDEAS") -and ($add1 -match ";OK;I1") -and ($add2 -match ";OK;I2") -and ($add3 -match ";OK;I3") -and ($add4 -match ";OK;I4")

    # Очікуємо перехід у VOTING (~5 с)
    Start-Sleep -Milliseconds 5300

    $vA1 = Invoke-Req -ClientId "A" -ReqId "30" -Op "VOTE" -ReqArgs @("I1") -Hello
    $vA2 = Invoke-Req -ClientId "A" -ReqId "31" -Op "VOTE" -ReqArgs @("I3") -Hello

    $vB1 = Invoke-Req -ClientId "B" -ReqId "32" -Op "VOTE" -ReqArgs @("I2") -Hello
    $vB2 = Invoke-Req -ClientId "B" -ReqId "33" -Op "VOTE" -ReqArgs @("I3") -Hello
    $vB3 = Invoke-Req -ClientId "B" -ReqId "34" -Op "VOTE" -ReqArgs @("I4") -Hello

    $vC1 = Invoke-Req -ClientId "C" -ReqId "35" -Op "VOTE" -ReqArgs @("I3") -Hello
    $vC2 = Invoke-Req -ClientId "C" -ReqId "36" -Op "VOTE" -ReqArgs @("I4") -Hello
    $vCDup = Invoke-Req -ClientId "C" -ReqId "37" -Op "VOTE" -ReqArgs @("I3") -Hello

    $t2VoteOk = ($vA1 -match ";OK;I1") -and ($vA2 -match ";OK;I3") -and
                ($vB1 -match ";OK;I2") -and ($vB2 -match ";OK;I3") -and ($vB3 -match ";OK;I4") -and
                ($vC1 -match ";OK;I3") -and ($vC2 -match ";OK;I4") -and ($vCDup -match ";ERR;DUPLICATE")

    Start-Sleep -Milliseconds 5600

    $resClosed = Invoke-Req -ClientId "A" -ReqId "40" -Op "RESULTS" -Hello -Quit
    $lateVote  = Invoke-Req -ClientId "A" -ReqId "41" -Op "VOTE" -ReqArgs @("I1") -Hello -Quit
    $rankingPath = Join-Path $BinDir "ranking.csv"
    $hasRanking = Test-Path $rankingPath

    $t2FinalOk = $t2AddOk -and $t2VoteOk -and
                 ($resClosed -match ";OK;I3,I4,I1;I3=3,I4=2,I1=1,I2=1") -and
                 ($lateVote -match ";ERR;BAD_STATE") -and $hasRanking

    Record-Test "T2" $t2FinalOk "RESULTS='$resClosed', LateVote='$lateVote', ranking.csv=$hasRanking"

    # --- T3: Конкурентні запити від A, B та LIST від C ---
    $j1 = Start-Job -ScriptBlock {
        param($exe, $p, $tExe)
        & $exe --mode single --port $p --id A --req-id 50 --op PROBE --arg jA --hello --quit
    } -ArgumentList $TesterExe, $Port, $TesterExe

    $j2 = Start-Job -ScriptBlock {
        param($exe, $p)
        & $exe --mode single --port $p --id B --req-id 51 --op PROBE --arg jB --hello --quit
    } -ArgumentList $TesterExe, $Port

    $rListC = Invoke-Req -ClientId "C" -ReqId "52" -Op "LIST" -Hello -Quit
    Wait-Job $j1, $j2 | Out-Null
    $outJ1 = (Receive-Job $j1) -join ""
    $outJ2 = (Receive-Job $j2) -join ""
    Remove-Job $j1, $j2 -Force

    $t3Ok = ($outJ1 -match ";OK;jA") -and ($outJ2 -match ";OK;jB") -and ($rListC -match ";OK;")
    Record-Test "T3" $t3Ok "Concurrent A/B + LIST C: A='$outJ1', B='$outJ2', C='$rListC'"

    # --- T4: Перевірка помилок валідації (UNKNOWN_OP, BAD_REQUEST, DUPLICATE, CONFLICT) ---
    $eUnknown = Invoke-Req -ClientId "A" -ReqId "60" -Op "BOGUS_OP" -Hello -Quit
    $eBadReq  = Invoke-Req -ClientId "A" -ReqId "61" -Op "PROBE" -ReqArgs @() -Hello -Quit
    $eDupId   = Invoke-Req -ClientId "A" -ReqId "62" -Op "HELLO" -Hello -Quit
    $eConflictStart = Invoke-Req -ClientId "B" -ReqId "63" -Op "START" -ReqArgs @("5000", "5000") -Hello -Quit

    $t4Ok = ($eUnknown -match ";ERR;") -and ($eBadReq -match ";ERR;") -and
            ($eDupId -match ";ERR;DUPLICATE") -and ($eConflictStart -match ";ERR;CONFLICT")
    Record-Test "T4" $t4Ok "Unknown='$eUnknown', BadReq='$eBadReq', Dup='$eDupId', Conflict='$eConflictStart'"

    # --- T5: Примусове вбивство клієнта без QUIT ---
    $victim = Start-Process -FilePath $ClientExe -ArgumentList "--port", "$Port", "--id", "V1" -WorkingDirectory $BinDir -PassThru
    Start-Sleep -Milliseconds 250
    Stop-Process -Id $victim.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 300

    $afterKillClient = Invoke-Req -ClientId "A" -ReqId "70" -Op "PROBE" -ReqArgs @("after_t5") -Hello -Quit
    $t5Ok = (-not $serverProc.HasExited) -and ($afterKillClient -match ";OK;after_t5")
    Record-Test "T5" $t5Ok "Server alive after killing V1; PROBE='$afterKillClient'"

    # --- T6: Примусове вбивство TallyService і перевірка ERR;HELPER_ERROR ---
    Get-Process -Name "TallyService" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 250

    $afterKillTally = Invoke-Req -ClientId "A" -ReqId "80" -Op "PROBE" -ReqArgs @("after_t6") -Hello -Quit
    $t6Ok = (-not $serverProc.HasExited) -and ($afterKillTally -match ";ERR;HELPER_ERROR")
    Record-Test "T6" $t6Ok "Server did not hang after killing TallyService; PROBE='$afterKillTally'"
}
finally {
    Stop-LabProcesses
    Pop-Location
}

Write-Host "`n=== Summary T1-T6 ==="
$Results | Format-Table -AutoSize
$failed = ($Results | Where-Object { $_.Status -ne "PASS" }).Count
if ($failed -gt 0) {
    exit 1
}
exit 0