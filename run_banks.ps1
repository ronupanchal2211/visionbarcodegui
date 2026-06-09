# run_banks.ps1 — batch-decode one or many image-bank folders with vb_cli and
# write a timestamped result file per folder (never overwrites).
#
# Examples:
#   # one folder:
#   powershell -ExecutionPolicy Bypass -File run_banks.ps1 -Banks "E:\ImageBank\DataMtrix\Accepted"
#
#   # several folders, each its own result file:
#   powershell -ExecutionPolicy Bypass -File run_banks.ps1 -Banks "E:\ImageBank\QR\QR","E:\ImageBank\DataMtrix\BPO"
#
#   # every sub-folder of a parent, run in PARALLEL (each in its own process):
#   powershell -ExecutionPolicy Bypass -File run_banks.ps1 -Parent "E:\ImageBank\DataMtrix" -Parallel
#
#   # QR banks, 100 ms timeout, results into a chosen folder:
#   powershell -ExecutionPolicy Bypass -File run_banks.ps1 -Parent "E:\ImageBank\QR" -Type qr -Timeout 100 -OutDir "E:\Results"

param(
    [string[]] $Banks   = @(),                  # explicit folders to process
    [string]   $Parent  = "",                   # OR a parent: all immediate sub-folders are processed
    [string]   $Type    = "any",                # any | datamatrix | qr | 1d
    [int]      $Timeout = 0,                     # ms; 0 = no limit
    [string]   $Match   = "",                    # grade only the DM whose text contains this (optional)
    [switch]   $NoGrade,                         # skip ISO 15415 grading (grading is ON by default)
    [string]   $OutDir  = "",                    # where to write result files (default: inside each bank folder)
    [switch]   $Parallel,                        # run each folder in its own PowerShell process
    [string]   $Cli     = "E:\Projects\VisionBarcodeLib\build_cpp20\Release\vb_cli.exe"
)

if (-not (Test-Path $Cli)) { Write-Error "vb_cli not found: $Cli"; exit 1 }

# Build the folder list
$folders = @()
if ($Parent -ne "") { $folders += (Get-ChildItem -LiteralPath $Parent -Directory | ForEach-Object FullName) }
$folders += $Banks
$folders = $folders | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -Unique
if ($folders.Count -eq 0) { Write-Error "No valid folders. Use -Banks or -Parent."; exit 1 }

# One scriptblock that processes a single folder -> timestamped result file
$work = {
    param($folder, $type, $timeout, $match, $grade, $outDir, $cli)
    $stamp = Get-Date -Format "yyyyMMdd_HHmmss"
    $name  = Split-Path $folder -Leaf
    $dest  = if ($outDir -ne "") { $outDir } else { $folder }
    if (-not (Test-Path $dest)) { New-Item -ItemType Directory -Force $dest | Out-Null }
    $out   = Join-Path $dest ("results_{0}_{1}.txt" -f $name, $stamp)

    $args = @("`"$folder`"", "--type", $type)
    if ($timeout -gt 0) { $args += @("--timeout", $timeout) }
    if ($match -ne "")  { $args += @("--match", $match) }
    if ($grade)         { $args += "--grade" }   # per-image ISO 15415 grade + parameters

    # capture vb_cli output so we can both write it and summarise it
    $output = & $cli @args 2>&1

    # ---- tally a summary from the output ----
    $ok = @($output | Select-String -Pattern '^\[OK\]').Count
    $fl = @($output | Select-String -Pattern '^\[FAIL\]').Count
    $lf = @($output | Select-String -Pattern '^\[LOAD-FAIL\]').Count
    $total = $ok + $fl + $lf
    $gA = @($output | Select-String -Pattern 'ISO 15415 GRADE A').Count
    $gB = @($output | Select-String -Pattern 'ISO 15415 GRADE B').Count
    $gC = @($output | Select-String -Pattern 'ISO 15415 GRADE C').Count
    $gD = @($output | Select-String -Pattern 'ISO 15415 GRADE D').Count
    $gF = @($output | Select-String -Pattern 'ISO 15415 GRADE F').Count
    $graded = $gA + $gB + $gC + $gD + $gF

    $summary = @()
    $summary += "Bank   : $folder"
    $summary += "Type   : $type   Timeout: $timeout   Match: $match   Grade: $grade"
    $summary += "Run    : $stamp"
    $summary += "========================= SUMMARY ========================="
    $summary += ("Total images      : {0}" -f $total)
    $summary += ("Accepted (decoded): {0}" -f $ok)
    $summary += ("Rejected (no read): {0}   (fail={1}, load-fail={2})" -f ($fl + $lf), $fl, $lf)
    if ($grade) {
        $summary += ("Grade distribution: A={0}  B={1}  C={2}  D={3}  F={4}   (graded {5})" -f $gA,$gB,$gC,$gD,$gF,$graded)
    }
    $summary += "=========================================================="
    $summary += "--------------------- PER-IMAGE RESULTS ------------------"

    # write summary first, then the full per-image detail
    $summary | Out-File -Encoding utf8 $out
    $output  | Out-File -Encoding utf8 -Append $out

    Write-Host ("[done] {0}: {1}/{2} decoded; A={3} B={4} C={5} D={6} F={7} -> {8}" -f $name,$ok,$total,$gA,$gB,$gC,$gD,$gF,$out)
}

$Grade = -not $NoGrade   # grading on by default; -NoGrade disables it

if ($Parallel) {
    Write-Host "Launching $($folders.Count) folders in parallel..."
    $jobs = foreach ($f in $folders) {
        Start-Job -ScriptBlock $work -ArgumentList $f, $Type, $Timeout, $Match, $Grade, $OutDir, $Cli
    }
    $jobs | Wait-Job | Receive-Job
    $jobs | Remove-Job
} else {
    foreach ($f in $folders) { & $work $f $Type $Timeout $Match $Grade $OutDir $Cli }
}
Write-Host "All done."
