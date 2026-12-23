# Runtime tests for the Swift-built Cill Windows executable on native
# Windows. Phases exercise the real Win32 window + Flint backend:
#   Absent  : ensure WebView2 runtime is absent (best-effort uninstall
#             if preinstalled), assert the CORE app still passes.
#   Present : assert WebView2 was installed, core app still passes.
# Both phases: --selftest (real window, button click -> label) and a
# GUI smoke test (launch, window title, graceful close).
param(
  [Parameter(Mandatory=$true)][string]$ExePath,
  [Parameter(Mandatory=$true)][ValidateSet('Absent','Present')][string]$Phase,
  [string]$ResultsFile = ''
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if (-not $ResultsFile) { $ResultsFile = Join-Path $root 'build/logs/test-results.json' }
$logDir = Join-Path $root 'build/logs'
New-Item -ItemType Directory -Force $logDir | Out-Null

function Probe-WebView2 {
  $key = 'HKLM:\SOFTWARE\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}'
  $pv = $null
  if (Test-Path $key) { $pv = (Get-ItemProperty $key -ErrorAction SilentlyContinue).pv }
  $loader = Get-Command WebView2Loader.dll -ErrorAction SilentlyContinue
  return @{ version = $pv; loader_on_path = [bool]$loader }
}

function Uninstall-WebView2 {
  $apps = Get-ChildItem 'C:\Program Files (x86)\Microsoft\EdgeWebView2\Application' -Directory -ErrorAction SilentlyContinue
  foreach ($app in $apps) {
    $setup = Join-Path $app.FullName 'Installer\setup.exe'
    if (Test-Path $setup) {
      Write-Host "uninstalling WebView2 via $setup"
      $p = Start-Process $setup -ArgumentList '--uninstall','--msedgewebview2','--system-level','--verbose-logging' -Wait -PassThru
      Write-Host "webview2 uninstaller exit=$($p.ExitCode)"
    }
  }
}

function Run-SelfTest([string]$tag) {
  $out = Join-Path $logDir "selftest-$tag-out.txt"
  $err = Join-Path $logDir "selftest-$tag-err.txt"
  Write-Host "running self-test: $ExePath --selftest"
  $p = Start-Process $ExePath -ArgumentList '--selftest' -RedirectStandardOutput $out -RedirectStandardError $err -Wait -PassThru
  $stdout = if (Test-Path $out) { Get-Content $out -Raw } else { '' }
  if ($null -eq $stdout) { $stdout = '' }
  $stderr = if (Test-Path $err) { Get-Content $err -Raw } else { '' }
  if ($null -eq $stderr) { $stderr = '' }
  Write-Host "SELFTEST_RC=$($p.ExitCode)"
  Write-Host $stdout.Trim()
  if ($stderr.Trim()) { Write-Host "stderr: $($stderr.Trim())" }
  if ($p.ExitCode -ne 0) { throw "selftest exited $($p.ExitCode) (phase $tag)" }
  if ($stdout -notmatch 'win32_click_label=Count: 1') { throw "selftest did not report Count: 1 (phase $tag): $stdout" }
  if ($stdout -notmatch 'selftest ok') { throw "selftest missing 'selftest ok' (phase $tag)" }
  $wv = if ($stdout -match 'webview2=(\d)') { $Matches[1] } else { '?' }
  return @{ exit_code = $p.ExitCode; webview2 = $wv; stdout = $stdout.Trim() }
}

function Gui-Smoke([string]$tag) {
  Write-Host "GUI smoke (phase $tag): launching $ExePath"
  $p = Start-Process $ExePath -PassThru
  Start-Sleep -Seconds 4
  $p.Refresh()
  $alive = -not $p.HasExited
  $title = if ($alive) { $p.MainWindowTitle } else { '' }
  Write-Host "GUI_ALIVE=$alive GUI_TITLE=$title"
  if (-not $alive) { throw "app exited during GUI smoke (phase $tag)" }
  $closed = $p.CloseMainWindow()
  Write-Host "GUI_CLOSE_SENT=$closed"
  if (-not $p.WaitForExit(15000)) {
    Write-Host 'app did not exit after CloseMainWindow; killing'
    $p.Kill(); throw "app ignored WM_CLOSE (phase $tag)"
  }
  Write-Host "GUI_RC=$($p.ExitCode)"
  if ($p.ExitCode -ne 0) { throw "app exited $($p.ExitCode) on close (phase $tag)" }
  return @{ alive = $alive; title = $title; exit_code = $p.ExitCode }
}

$results = @{ phase = $Phase; exe = $ExePath }
if ($Phase -eq 'Absent') {
  $before = Probe-WebView2
  Write-Host "webview2 before (absent phase): version=$($before.version) loader_on_path=$($before.loader_on_path)"
  if ($before.version -or $before.loader_on_path) { Uninstall-WebView2; Start-Sleep -Seconds 3 }
  $probe = Probe-WebView2
  $results.webview2_version_before = $before.version
  $results.webview2_version = $probe.version
  $results.webview2_loader_on_path = $probe.loader_on_path
  if ($probe.version -or $probe.loader_on_path) {
    Write-Host '::warning::WebView2 runtime could not be removed on this runner; absent-case degraded to detection-only (core app must still pass).'
    $results.absent_enforced = $false
  } else {
    $results.absent_enforced = $true
  }
} else {
  $probe = Probe-WebView2
  $results.webview2_version = $probe.version
  $results.webview2_loader_on_path = $probe.loader_on_path
  if (-not $probe.version -and -not $probe.loader_on_path) {
    Write-Host '::warning::Registry/PATH probes empty in Present phase; exe-level detection after install is ground truth (see below).'
  }
}
$results.selftest = Run-SelfTest $Phase.ToLower()
if ($Phase -eq 'Absent' -and $results.absent_enforced -and $results.selftest.webview2 -ne '0') {
  # Exe-level detection (loader DLL load) disagrees with registry/PATH
  # probes: the runtime is effectively present. Degrade honestly --
  # the core app passed, which is the absent-case requirement.
  Write-Host '::warning::Exe detected WebView2 (webview2=1) despite absent probes; treating runtime as present (absent-case degraded, core app passed).'
  $results.absent_enforced = $false
}
if ($Phase -eq 'Present' -and $results.selftest.webview2 -ne '1') {
  # Exe detection is ground truth: if probes said present but the exe
  # cannot load WebView2Loader, that is a real failure.
  throw "expected webview2=1 in present phase, got $($results.selftest.webview2)"
}
if ($Phase -eq 'Present' -and $results.selftest.webview2 -eq '1' -and -not $results.webview2_version) {
  Write-Host '::warning::Exe detected WebView2 via loader DLL while registry pv probe is empty on this runner (probe limitation documented in README).'
  $results.probe_limitation = $true
}
$results.gui = Gui-Smoke $Phase.ToLower()
$results.ok = $true
Write-Host "phase $Phase OK"
$results | ConvertTo-Json -Depth 5 | Out-File $ResultsFile -Append -Encoding utf8
