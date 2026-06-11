# run_tree.ps1 — recursively decode EVERY sub-folder under a root that contains
# images. Writes a timestamped per-folder result file (never overwrites) AND one
# Excel-ready summary (.csv) for the whole run.
#
# Summary columns: ImageBank (full path), Total, Accepted, Rejected, AvgMs,
#                  (+ grade A/B/C/D/F counts when grading is on).
#
# Examples:
#   powershell -ExecutionPolicy Bypass -File run_tree.ps1 -Root "E:\ImageBank\DataMtrix" -Type datamatrix
#   powershell -ExecutionPolicy Bypass -File run_tree.ps1 -Root "E:\ImageBank\1D" -Type 1d -NoGrade -Parallel
#   powershell -ExecutionPolicy Bypass -File run_tree.ps1 -Root "E:\ImageBank\QR" -Type qr -NoGrade -SummaryDir "E:\Results"

param(
    [Parameter(Mandatory=$true)]
    [string] $Root,                              # parent folder; ALL sub-folders (any depth) with images are processed
    [string] $Type       = "any",                # any | datamatrix | qr | 1d
    [int]    $Timeout    = 0,                     # ms; 0 = no limit
    [string] $Match      = "",                    # grade only the DM whose text contains this (optional)
    [switch] $NoGrade,                            # skip ISO 15415 grading (on by default)
    [string] $SummaryDir = "",                    # where to write the summary .csv (default: $Root)
    [switch] $Parallel,                           # run folders concurrently (each its own process)
    [string] $Cli        = "E:\Projects\VisionBarcodeLib\build_cpp20\Release\vb_cli.exe"
)

if (-not (Test-Path $Cli))  { Write-Error "vb_cli not found: $Cli"; exit 1 }
if (-not (Test-Path $Root)) { Write-Error "Root not found: $Root"; exit 1 }
$Grade = -not $NoGrade

# --- folders to process: the root itself + its IMMEDIATE sub-folders (1 level
#     deep only — NOT recursive). Each is treated as one image bank. ---
$exts = @('.bmp','.png','.jpg','.jpeg','.tif','.tiff')
$candidates = @($Root) + @(Get-ChildItem -LiteralPath $Root -Directory | Select-Object -ExpandProperty FullName)
# keep only folders that DIRECTLY contain at least one image
$folders = $candidates | Where-Object {
    @(Get-ChildItem -LiteralPath $_ -File -ErrorAction SilentlyContinue |
        Where-Object { $exts -contains $_.Extension.ToLower() }).Count -gt 0
} | Sort-Object -Unique
if (-not $folders) { Write-Error "No image files directly in $Root or its immediate sub-folders."; exit 1 }
Write-Host ("Found {0} image-bank folder(s) (1 level) under {1}" -f $folders.Count, $Root)

# --- one folder -> per-folder result file + a summary object ---
$work = {
    param($folder, $type, $timeout, $match, $grade, $cli)
    $stamp = Get-Date -Format "yyyyMMdd_HHmmss"
    $name  = Split-Path $folder -Leaf
    $out   = Join-Path $folder ("results_{0}_{1}.txt" -f $name, $stamp)

    $args = @("`"$folder`"", "--type", $type)
    if ($timeout -gt 0) { $args += @("--timeout", $timeout) }
    if ($match -ne "")  { $args += @("--match", $match) }
    if ($grade)         { $args += "--grade" }
    $output = & $cli @args 2>&1

    $ok = @($output | Select-String -Pattern '^\[OK\]').Count
    $fl = @($output | Select-String -Pattern '^\[FAIL\]').Count
    $lf = @($output | Select-String -Pattern '^\[LOAD-FAIL\]').Count
    $gA = @($output | Select-String -Pattern 'ISO 15415 GRADE A').Count
    $gB = @($output | Select-String -Pattern 'ISO 15415 GRADE B').Count
    $gC = @($output | Select-String -Pattern 'ISO 15415 GRADE C').Count
    $gD = @($output | Select-String -Pattern 'ISO 15415 GRADE D').Count
    $gF = @($output | Select-String -Pattern 'ISO 15415 GRADE F').Count

    $sum = $output | Select-String -Pattern 'Summary:' | Select-Object -Last 1
    $avg = 0.0; $total = ($ok + $fl + $lf)
    if ($sum) {
        if ($sum -match '\(([\d.]+)\s*ms/img avg\)') { $avg   = [double]$Matches[1] }
        if ($sum -match 'Summary:\s*\d+\s*/\s*(\d+)') { $total = [int]$Matches[1] }
    }

    $head = @(
        "Bank   : $folder",
        "Type   : $type   Timeout: $timeout   Match: $match   Grade: $grade",
        "Run    : $stamp",
        "========================= SUMMARY =========================",
        ("Total images      : {0}" -f $total),
        ("Accepted (decoded): {0}" -f $ok),
        ("Rejected (no read): {0}   (fail={1}, load-fail={2})" -f ($fl + $lf), $fl, $lf),
        ("Average time (ms) : {0}" -f $avg)
    )
    if ($grade) { $head += ("Grade distribution: A={0}  B={1}  C={2}  D={3}  F={4}" -f $gA,$gB,$gC,$gD,$gF) }
    $head += "=========================================================="
    $head += "--------------------- PER-IMAGE RESULTS ------------------"
    $head   | Out-File -Encoding utf8 $out
    $output | Out-File -Encoding utf8 -Append $out

    Write-Host ("[done] {0}: {1}/{2} decoded, avg {3} ms -> {4}" -f $name,$ok,$total,$avg,$out)

    # summary row returned to the caller
    [PSCustomObject][ordered]@{
        ImageBank = $folder
        Total     = $total
        Accepted  = $ok
        Rejected  = ($fl + $lf)
        AvgMs     = $avg
        GradeA    = $gA; GradeB = $gB; GradeC = $gC; GradeD = $gD; GradeF = $gF
        ResultFile= $out
    }
}

# --- run all folders, collect summary rows ---
$rows = @()
if ($Parallel) {
    Write-Host "Running $($folders.Count) folders in parallel..."
    $jobs = foreach ($f in $folders) { Start-Job -ScriptBlock $work -ArgumentList $f,$Type,$Timeout,$Match,$Grade,$Cli }
    $rows = $jobs | Wait-Job | Receive-Job
    $jobs | Remove-Job
} else {
    foreach ($f in $folders) { $rows += & $work $f $Type $Timeout $Match $Grade $Cli }
}

# --- write ONE Excel-ready summary (.csv) for the whole run ---
$rows = $rows | Where-Object { $_ -and $_.ImageBank } | Sort-Object ImageBank
$cols = if ($Grade) { 'ImageBank','Total','Accepted','Rejected','AvgMs','GradeA','GradeB','GradeC','GradeD','GradeF','ResultFile' }
        else        { 'ImageBank','Total','Accepted','Rejected','AvgMs','ResultFile' }
$dir   = if ($SummaryDir -ne "") { $SummaryDir } else { $Root }
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force $dir | Out-Null }
$csv = Join-Path $dir ("summary_{0}.csv" -f (Get-Date -Format "yyyyMMdd_HHmmss"))
$rows | Select-Object $cols | Export-Csv -NoTypeInformation -Encoding UTF8 $csv

# totals row in the console
$tT = ($rows | Measure-Object Total    -Sum).Sum
$tA = ($rows | Measure-Object Accepted -Sum).Sum
$tR = ($rows | Measure-Object Rejected -Sum).Sum
Write-Host ""
Write-Host ("==== OVERALL: banks={0}  images={1}  accepted={2}  rejected={3} ====" -f $rows.Count,$tT,$tA,$tR)
Write-Host ("Excel summary: {0}" -f $csv)
