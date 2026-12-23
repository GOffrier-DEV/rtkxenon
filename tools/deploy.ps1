# Copies build\rtkxenon.xex to the console, restarts it and shows the new log.
# Needs a console running xbdm and set as the default in the Xbox 360 SDK (xbsetcfg), an FTP
# server running on it for writing, and Hdd:\rtkxenon.xex set as a plugin. The previous version is kept as rtkxenon-prev.xex.
#   tools\deploy.ps1                 copy, restart, show the log
#   tools\deploy.ps1 -Build rtkxenon-bench   another version from build\
#   tools\deploy.ps1 -LogOnly        only fetch and show the newest log
#   tools\deploy.ps1 -Rollback       put the previous version back and restart
param([switch]$LogOnly, [switch]$Rollback, [int]$BootTimeout = 150, [int]$Settle = 45, [string]$FtpUser = 'xbox:xbox', [string]$Build = 'rtkxenon')
$ErrorActionPreference = 'Stop'
$sdk = if ($env:XEDK) { $env:XEDK } else { "${env:ProgramFiles(x86)}\Microsoft Xbox 360 SDK" }
$bin = "$sdk\bin\win32"
$root = Split-Path $PSScriptRoot
$console = (Get-ItemProperty 'HKCU:\Software\Microsoft\XenonSDK').XboxName
$logs = "$root\build\logs"
New-Item -ItemType Directory -Force $logs | Out-Null

function Invoke-Tool([string]$exe, [string[]]$arguments) {
    $out = & "$bin\$exe" @arguments
    if ($LASTEXITCODE -ne 0) { throw "$exe failed: $($out -join ' ')" }
    $out
}
# xbdm refuses to write to the root of the hard drive
function Send-File([string]$local, [string]$name) {
    & curl.exe -sS --connect-timeout 10 --max-time 60 --user $FtpUser -T $local "ftp://$console/Hdd1:/$name"
    if ($LASTEXITCODE -ne 0) { throw "Sending $name failed. Is an FTP server running on the console?" }
}
function Test-Console {
    $c = New-Object Net.Sockets.TcpClient
    try { $c.ConnectAsync($console, 730).Wait(1000) -and $c.Connected } catch { $false } finally { $c.Close() }
}
function Get-LogNames {
    Invoke-Tool xbdir.exe 'xHDD:\rtkxenon-*.log' | ForEach-Object { if ($_ -match '(rtkxenon-\d\d\.log)') { $matches[1] } } | Sort-Object
}
function Show-Log([string]$name) {
    Invoke-Tool xbcp.exe '/Y', "xHDD:\$name", "$logs\$name" | Out-Null
    "--- $name"
    Get-Content "$logs\$name"
}

if (-not (Test-Console)) { throw "The console at $console does not answer." }
if ($LogOnly) { Show-Log (Get-LogNames | Select-Object -Last 1); return }

$before = @(Get-LogNames)
if ($Rollback) {
    Invoke-Tool xbcp.exe '/Y', 'xHDD:\rtkxenon-prev.xex', "$root\build\rollback.xex" | Out-Null
    Send-File "$root\build\rollback.xex" 'rtkxenon.xex'
    $new = "$root\build\rollback.xex"
} else {
    $new = "$root\build\$Build.xex"
    # Fetch the running version first, so there is always one to go back to.
    Invoke-Tool xbcp.exe '/Y', 'xHDD:\rtkxenon.xex', "$root\build\console-current.xex" | Out-Null
    if ((Get-FileHash "$root\build\console-current.xex").Hash -ne (Get-FileHash $new).Hash) {
        Send-File "$root\build\console-current.xex" 'rtkxenon-prev.xex'
        Send-File $new 'rtkxenon.xex'
    }
}
# A half-copied plugin could stop the console from starting: read it back.
Invoke-Tool xbcp.exe '/Y', 'xHDD:\rtkxenon.xex', "$root\build\verify.xex" | Out-Null
if ((Get-FileHash "$root\build\verify.xex").Hash -ne (Get-FileHash $new).Hash) { throw 'The copy on the console differs. Not restarting.' }
"Copied. Restarting $console"
$start = Get-Date
Invoke-Tool xbreboot.exe '/C' | Out-Null       # cold, like switching it on
Start-Sleep 8
while (-not (Test-Console)) {
    if (((Get-Date) - $start).TotalSeconds -gt $BootTimeout) { throw "No answer after $BootTimeout seconds: it hung, or has no network. Check the console." }
    Start-Sleep 2
}
"Back after $([int]((Get-Date) - $start).TotalSeconds) seconds"
Start-Sleep $Settle
$new = Get-LogNames | Where-Object { $before -notcontains $_ } | Select-Object -Last 1
if (-not $new) { throw 'No new log: the plugin did not start.' }
Show-Log $new
