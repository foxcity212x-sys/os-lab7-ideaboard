param(
    [string]$LogsDir = "logs",
    [string]$OutFile = "journal.csv"
)

if (-not (Test-Path $LogsDir)) {
    Write-Error "Logs directory not found: $LogsDir"
    exit 1
}

$csvFiles = Get-ChildItem -Path $LogsDir -Filter "*.csv" -File
if ($csvFiles.Count -eq 0) {
    Write-Error "No CSV files found in $LogsDir"
    exit 1
}

$rows = @()
foreach ($file in $csvFiles) {
    $imported = Import-Csv -Path $file.FullName
    foreach ($row in $imported) {
        [int64]$ts = 0
        if ([int64]::TryParse($row.timestamp_ms, [ref]$ts)) {
            $rows += [PSCustomObject]@{
                timestamp_ms = $ts
                pid          = $row.pid
                role         = $row.role
                client_id    = $row.client_id
                id_or_event  = $row.id_or_event
                operation    = $row.operation
                result       = $row.result
            }
        }
    }
}

$sorted = $rows | Sort-Object -Property timestamp_ms, pid
$sorted | Export-Csv -Path $OutFile -NoTypeInformation -Encoding UTF8

Write-Host "Merged $($sorted.Count) log entries from $($csvFiles.Count) files into '$OutFile'."