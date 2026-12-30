# Temporary: does the published JusPrin 2.1.6 load its AI page and Home when web
# views in another language are, or just were, running?
param([string]$First, [string]$Second, [string]$Mode)
$ErrorActionPreference = 'Stop'
$zip = 'JusPrin_Windows_V2.1.6_x64_portable.zip'; $base = 'https://github.com/TheSpaghettiDetective/JusPrin/releases/download/jusprin/v2.1.6'
curl.exe -sSLO "$base/$zip"; curl.exe -sSLO "$base/SHA256SUMS.txt"
$want = (Select-String -Path SHA256SUMS.txt -Pattern ([regex]::Escape($zip))).Line.Split(' ')[0]
if ((Get-FileHash $zip -Algorithm SHA256).Hash.ToLower() -ne $want.ToLower()) { throw 'checksum' }
Expand-Archive $zip -DestinationPath app
# A test run tells our servers nothing.
Add-Content "$env:windir\System32\drivers\etc\hosts" "`n0.0.0.0 jusprinv2.obico.io`n0.0.0.0 www.obico.io`n0.0.0.0 sentry.io"
$exe = (Get-ChildItem app -Recurse -Filter *.exe | Where-Object Name -match '^(jusprin|orca-slicer)\.exe$' | Select-Object -First 1).FullName

function Start-Copy([string]$name, [string]$language) {
  # Settings folders differ; the WebView2 folder (LocalAppData\JusPrin2) is shared.
  $data = Join-Path $env:RUNNER_TEMP $name; New-Item -ItemType Directory $data | Out-Null
  [IO.File]::WriteAllText("$data\JusPrin2.conf", "{`"app`":{`"language`":`"$language`"}}")
  $p = Start-Process $exe -ArgumentList '--datadir', $data -PassThru
  Write-Host "$(Get-Date -Format HH:mm:ss.fff) started $name in $language, pid $($p.Id)"
  $deadline = (Get-Date).AddSeconds(90)
  while ((Get-Date) -lt $deadline) {
    Start-Sleep 1
    if ($p.HasExited) { Write-Host "$name exited $($p.ExitCode)"; break }
    if (Select-String -Path "$data\log\*.log*" -Pattern 'finished the gui app init' -Quiet -ErrorAction SilentlyContinue) { Start-Sleep 25; break }
  }
  return $p
}
function Show-Log([string]$name) {
  Write-Host "=== LOG $name"
  Get-ChildItem "$env:RUNNER_TEMP\$name\log" -Filter *.log* | ForEach-Object { Get-Content $_.FullName } |
    Select-String 'load_language|language provided|firstly|app init|failed to load|handshake|Unexpected|WebView2 runtime|NAV_ERR' | ForEach-Object { $_.Line }
}
Write-Host "CASE first=$First second=$Second mode=$Mode on $([Environment]::OSVersion.VersionString)"
$a = Start-Copy 'copy1' $First
if ($Mode -eq 'after') {
  Stop-Process -Id $a.Id -Force; $a.WaitForExit()
  Write-Host "$(Get-Date -Format HH:mm:ss.fff) copy1 ended; web view processes left: $((Get-Process msedgewebview2 -ErrorAction SilentlyContinue | Measure-Object).Count)"
}
$b = Start-Copy 'copy2' $Second
Show-Log copy1; Show-Log copy2
$failed = [bool](Select-String -Path "$env:RUNNER_TEMP\copy2\log\*.log*" -Pattern 'page failed to load' -Quiet)
$firstFailed = [bool](Select-String -Path "$env:RUNNER_TEMP\copy1\log\*.log*" -Pattern 'page failed to load' -Quiet)
Write-Host "RESULT first=$First second=$Second mode=$Mode copy1_failed=$firstFailed copy2_failed=$failed"
