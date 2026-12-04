# Run the GoogleTest loopback cases and check server and client writeback logs.
param(
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
    [string]$BinaryDirectory
)

$ErrorActionPreference = 'Stop'
$bin = if ($BinaryDirectory) { $BinaryDirectory } else { Join-Path (Split-Path -Parent $PSScriptRoot) "out\x64\$Configuration" }
$dir = Join-Path ([IO.Path]::GetTempPath()) ('shareddisk-logs-' + [guid]::NewGuid().ToString('N'))
$stdout = Join-Path $dir 'test.out'
$stderr = Join-Path $dir 'test.err'
$logDir = Join-Path $dir 'SharedDiskTest'
$logFile = Join-Path $logDir 'mini-server.log'

function Invoke-IoTests([string]$filter = '*') {
    $test = Start-Process -FilePath (Join-Path $bin 'io-test.exe') -ArgumentList "--gtest_filter=$filter --gtest_color=no" -WindowStyle Hidden -PassThru -Wait -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    try {
        if ($test.ExitCode -ne 0) {
            Get-Content -LiteralPath $stdout,$stderr -Encoding UTF8
            throw "GoogleTest exited with code $($test.ExitCode)"
        }
    } finally {
        $test.Dispose()
    }
}

[void][IO.Directory]::CreateDirectory($dir)
$previousAppData = $env:APPDATA
$previousIoDetail = $env:SHAREDDISKTEST_LOG_IO
$previousTestLogs = $env:SHAREDDISKTEST_TEST_LOGS
$env:APPDATA = $dir
$env:SHAREDDISKTEST_LOG_IO = '1'
$env:SHAREDDISKTEST_TEST_LOGS = '1'
try {
    Invoke-IoTests
    Get-Content -LiteralPath $stdout -Encoding UTF8 | Where-Object { $_ -match '^\[=|^\[  PASSED' }
    $recorded = @(Get-Content -LiteralPath $logFile -Encoding UTF8)
    $console = Get-Content -LiteralPath $stdout -Encoding UTF8
    if ($recorded -match '\] FLUSH (receive |.*result=OK)') { throw 'Unexpected successful flush detail' }
    foreach ($pattern in 'source=base', 'source=RPD', 'action=overwrite', 'RPI plan .*action=merge', 'WRITE rollback .*result=OK',
        'DELETE .*file=RPI', 'DELETE .*file=RPD', 'reason=connection_error writeback=delete_on_close',
        'reason=connection_error writeback=retained', 'reason=clean_finish writeback=deleted') {
        $line = $console -match ("^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}\] \[Server\..+?\] .*" + $pattern) | Select-Object -First 1
        if (!$line -or $line -cnotin $recorded) { throw "Missing matching console/file log: $pattern" }
    }
    Write-Output 'PASS: detailed I/O, rollback and cleanup logs match console output'

    $clientIo = $recorded -match '\[Client\.LocalWriteback\] '
    foreach ($pattern in 'enabled limit_bytes=1024 flush_target=remote local_on_flush=retain',
        'WRITE .* lba=2050 sectors=1 local_bytes=512 remote_bytes=0 result=OK used_bytes=512',
        'WRITE .* lba=2048 sectors=5 local_bytes=1024 remote_bytes=1536 result=OK used_bytes=1024 groups=1',
        'READ .* lba=2048 sectors=2 local_bytes=512 remote_bytes=512 result=OK',
        'READ .* lba=2048 sectors=2 local_bytes=0 remote_bytes=1024 result=OK',
        'WRITE .* lba=2048 sectors=2 result=error code=22 fua=1',
        'WRITE .* result=error code=5') {
        if (!($clientIo -match $pattern)) { throw "Missing local writeback log: $pattern" }
    }
    Write-Output 'PASS: client logs identify local and remote bytes, rejected FUA and failed writes'

    [IO.File]::Delete($logFile)
    $env:SHAREDDISKTEST_LOG_IO = $null
    Invoke-IoTests 'VolumeTest.MergesIntervalsAndReadsMixedRanges:VolumeTest.ClientsHaveIndependentViews:VolumeTest.IndexFailureIsRolledBack'
    $console = Get-Content -LiteralPath $stdout -Encoding UTF8
    $recorded = @(Get-Content -LiteralPath $logFile -Encoding UTF8)
    if ($console -match '\[Server\.NBD\] (READ|WRITE|FLUSH) receive ') { throw 'Unexpected detailed I/O in summary mode' }
    if ($recorded -match '\[Server\.IO\] FLUSH ') { throw 'Unexpected flush summary' }

    $firstConnection = ($console -match 'attached 127\.0\.0\.1 to export F peer_port=' | Select-Object -First 1) -replace '^.*peer_port=', ''
    $expected = @{ READ = 2; WRITE = 4 }
    foreach ($operation in 'READ', 'WRITE') {
        $lines = @($console -match ("\[Server\.IO\] $operation ip=127\.0\.0\.1 peer_port=$firstConnection export=F "))
        if (!$lines -or ($lines | Where-Object { $_ -cnotin $recorded })) { throw "Missing $operation summary in console or file" }
        $requests = ($lines | ForEach-Object { [int]($_ -replace '^.* requests=(\d+).*$','$1') } | Measure-Object -Sum).Sum
        if ($requests -ne $expected[$operation]) { throw "Wrong $operation summary count: $requests" }
    }
    if (!$($console -match '\[Server\.IO\] WRITE ip=127\.0\.0\.2 ') -or
        !((Get-Content -LiteralPath $stderr -Encoding UTF8) -match 'WRITE reply .* nbd_error=5')) {
        throw 'Missing second client summary or immediate error'
    }
    Write-Output 'PASS: summary counts, per-client I/O and immediate errors'

    Invoke-IoTests 'AsyncClientDispatch.MixedWriteBecomesVisibleOnlyAfterRemoteSuccess:AsyncClientDispatch.RemoteWriteErrorLeavesLocalDataUnpublished'
    $console = Get-Content -LiteralPath $stdout -Encoding UTF8
    if ($console -match '\[Client\.LocalWriteback\] (READ|WRITE) .*result=OK') { throw 'Unexpected client details in summary mode' }
    $clientSummary = @($console -match '\[Client\.IO\] ')
    if ($clientSummary.Count -ne 2) { throw 'Expected one successful client read and write summary' }
    foreach ($operation in 'READ', 'WRITE') {
        if (!($clientSummary -match "\[Client\.IO\] $operation export=F .* requests=1 bytes=1024 local_bytes=512 remote_bytes=512")) {
            throw "Wrong client summary for $operation"
        }
    }
    Write-Output 'PASS: client window counts logical requests and splits local and remote bytes'

    [IO.File]::Delete($logFile)
    $env:SHAREDDISKTEST_LOG_IO = '0'
    Invoke-IoTests 'VolumeTest.RejectsFuaBeforeUpdatingLocalOrRemoteSectors'
    $clientIo = @(Get-Content -LiteralPath $logFile -Encoding UTF8) -match '\[Client\.LocalWriteback\] '
    if (($clientIo -match 'result=OK') -or !($clientIo -match 'WRITE .*result=error code=22 fua=1')) {
        throw 'Expected only failures among local writeback I/O logs with tracing disabled'
    }
    Write-Output 'PASS: client I/O trace can be disabled while retaining writeback errors'

    $server = Start-Process -FilePath (Join-Path $bin 'mini-server.exe') -ArgumentList '127.0.0.1 11809 --source F: --writeback D: --volume-file invalid.img' -WindowStyle Hidden -PassThru -Wait -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    try {
        if ($server.ExitCode -ne 1 -or !(Get-Content -LiteralPath $stderr -Encoding UTF8 | Select-String -SimpleMatch 'usage: mini-server')) {
            throw 'The production server should reject the removed test argument'
        }
    } finally {
        $server.Dispose()
    }
    Write-Output 'PASS: production entry rejects the former test argument'
} finally {
    $env:APPDATA = $previousAppData
    $env:SHAREDDISKTEST_LOG_IO = $previousIoDetail
    $env:SHAREDDISKTEST_TEST_LOGS = $previousTestLogs
    foreach ($file in $stdout, $stderr, $logFile) { [IO.File]::Delete($file) }
    if (Test-Path -LiteralPath $logDir) { [IO.Directory]::Delete($logDir) }
    [IO.Directory]::Delete($dir)
}
