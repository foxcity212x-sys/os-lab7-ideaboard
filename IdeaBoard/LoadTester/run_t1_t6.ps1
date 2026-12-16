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
        Write-Error "Missing binary: $exe. Build Solution first."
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

function Stop-LabProcesses {
    foreach ($name in @("ParticipantClient", "BoardServer", "TallyService")) {
        Get-Process -Name $name -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 300
}

Stop-LabProcesses
Push-Location $BinDir

try {
    Remove-Item -Path (Join-Path $BinDir "ranking.csv") -Force -ErrorAction SilentlyContinue

    # Запускаємо BoardServer (він автоматично запускає TallyService)
    $serverProc = Start-Process -FilePath $ServerExe -ArgumentList "--port", "$Port" -WorkingDirectory $BinDir -PassThru
    Start-Sleep -Milliseconds 400
    $tallyProc = Get-Process -Name "TallyService" -ErrorAction SilentlyContinue | Select-Object -First 1

    # --- T1: IPC (3 незалежні процеси клієнтів + PROBE від A, B, C, вивід усіх 5 PID) ---
    $c1 = Start-Process -FilePath $ClientExe -ArgumentList "--port", "$Port", "--id", "P1" -WorkingDirectory $BinDir -PassThru
    $c2 = Start-Process -FilePath $ClientExe -ArgumentList "--port", "$Port", "--id", "P2" -WorkingDirectory $BinDir -PassThru
    $c3 = Start-Process -FilePath $ClientExe -ArgumentList "--port", "$Port", "--id", "P3" -WorkingDirectory $BinDir -PassThru
    Start-Sleep -Milliseconds 250

    $pidsOk = ($null -ne $serverProc) -and (-not $serverProc.HasExited) -and
              ($null -ne $tallyProc)  -and (-not $tallyProc.HasExited)  -and
              (-not $c1.HasExited) -and (-not $c2.HasExited) -and (-not $c3.HasExited)

    $outT1 = (& $TesterExe --mode t1 --port $Port 2>$null) -join " "
    $t1Ok = $pidsOk -and ($LASTEXITCODE -eq 0)
    Record-Test "T1" $t1Ok "PIDs: Server=$($serverProc.Id), Tally=$($tallyProc.Id), Clients=$($c1.Id),$($c2.Id),$($c3.Id) | $outT1"

    Stop-Process -Id $c1.Id, $c2.Id, $c3.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 200

    # --- T2: Контрольний сценарій Варіанту 4 (IdeaBoard) ---
    $outT2 = (& $TesterExe --mode scenario --port $Port --phase-ms 5000 2>$null) -join " "
    $t2Ok = ($LASTEXITCODE -eq 0)
    Record-Test "T2" $t2Ok $outT2

    # --- T3: Конкурентність ---
    $outT3 = (& $TesterExe --mode t3 --port $Port 2>$null) -join " "
    $t3Ok = ($LASTEXITCODE -eq 0)
    Record-Test "T3" $t3Ok $outT3

    # --- T4: Валідація (перезапускаємо сервер, щоб фаза була IDLE для перевірки START) ---
    Stop-LabProcesses
    $serverProc = Start-Process -FilePath $ServerExe -ArgumentList "--port", "$Port" -WorkingDirectory $BinDir -PassThru
    Start-Sleep -Milliseconds 400

    $outT4 = (& $TesterExe --mode t4 --port $Port 2>$null) -join " "
    $t4Ok = ($LASTEXITCODE -eq 0)
    Record-Test "T4" $t4Ok $outT4

    # --- T5: Розрив клієнта без QUIT ---
    $outT5 = (& $TesterExe --mode t5 --port $Port 2>$null) -join " "
    $t5Ok = ($LASTEXITCODE -eq 0) -and (-not $serverProc.HasExited)
    Record-Test "T5" $t5Ok $outT5

    # --- T6: Завершення допоміжного процесу TallyService ---
    Get-Process -Name "TallyService" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 250

    $outT6 = (& $TesterExe --mode t6 --port $Port 2>$null) -join " "
    $t6Ok = ($LASTEXITCODE -eq 0) -and (-not $serverProc.HasExited)
    Record-Test "T6" $t6Ok $outT6
}
finally {
    Stop-LabProcesses
    Pop-Location
}

Write-Host "`n=== Summary T1-T6 ==="
$Results | Format-Table -AutoSize
$failed = ($Results | Where-Object { $_.Status -ne "PASS" }).Count
if ($failed -gt 0) { exit 1 }
exit 0