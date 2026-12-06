# Удаляет SynthOS, поставленный «Install SynthOS.cmd»: раздел SynthOS, файлы в разделе EFI и пункт меню загрузки;
# освободившееся место возвращается диску C:. Параметр -Yes — не задавать вопросов.
# -Gui (для «SynthOS Setup.exe»): ничего не спрашивает и печатает ход строками «@@STEP», «@@FAIL текст», «@@DONE».
param([switch]$Yes, [switch]$Gui)
if ($Gui) {
    $Yes = $true
    try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false) } catch { }
}
function Emit([string]$line) { if ($Gui) { [Console]::Out.WriteLine($line); [Console]::Out.Flush() } }

$ErrorActionPreference = 'Stop'
$SynthType = '{53594e54-484f-4f53-8053-796e74684f53}'

function Fail([string]$text) {
    if ($Gui) { Emit "@@FAIL $text"; exit 1 }
    Write-Host "Не получилось: $text" -ForegroundColor Red
    if (-not $Yes) { Read-Host 'Нажмите Enter, чтобы закрыть' | Out-Null }
    exit 1
}

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Fail 'нужны права администратора: запустите «Uninstall SynthOS.cmd».'
}
# разделы SynthOS на всех дисках (установщик мог взять свободное место не на диске с Windows)
$parts = @(Get-Disk | ForEach-Object { Get-Partition -DiskNumber $_.Number -ErrorAction SilentlyContinue } |
    Where-Object { $_.GptType -eq $SynthType })
if (-not $Gui) {
    Write-Host 'SynthOS: удаление' -ForegroundColor White
    foreach ($p in $parts) { Write-Host ("  диск {0}, раздел {1}: {2:N1} ГБ" -f $p.DiskNumber, $p.PartitionNumber, ($p.Size / 1GB)) }
    Write-Host '  файлы \EFI\SynthOS и \SYNTHOS в разделе EFI, пункт «SynthOS» в меню загрузки'
}
if (-not $Yes) {
    $answer = Read-Host 'Все файлы SynthOS будут стёрты. Продолжить? [y/n]'
    if ($answer -notmatch '^(y|yes|д|да)$') { Fail 'отменено.' }
}

Emit '@@STEP boot'
Unregister-ScheduledTask -TaskName 'SynthOS boot menu' -Confirm:$false -ErrorAction SilentlyContinue
$text = (& bcdedit.exe /enum firmware) -join "`n"
foreach ($block in ($text -split "`n\s*`n")) {
    if ($block -match '(?m)\sSynthOS\s*$') {
        $entry = [regex]::Match($block, '\{[0-9a-fA-F-]{36}\}').Value
        if ($entry) { & bcdedit.exe /delete $entry | Out-Null }
    }
}

Emit '@@STEP efi'
$esp = $null
foreach ($l in [char[]]'ZYXWVUTSRQPONMLKJIHG') { if (-not (Test-Path "$($l):\")) { $esp = "$($l):"; break } }
if ($esp) {
    mountvol $esp /S | Out-Null
    foreach ($dir in "$esp\EFI\SynthOS", "$esp\SYNTHOS") {
        if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
    }
    if (Test-Path "$esp\SYNTHOS.CER") { Remove-Item -Force "$esp\SYNTHOS.CER" }
    mountvol $esp /D | Out-Null
}

Emit '@@STEP space'
foreach ($p in $parts) {
    # том прямо перед разделом SynthOS (обычно тот, что уменьшал установщик) получает место обратно
    $before = Get-Partition -DiskNumber $p.DiskNumber | Where-Object { $_.DriveLetter -and $_.Offset + $_.Size -le $p.Offset } |
        Sort-Object Offset | Select-Object -Last 1
    Remove-Partition -DiskNumber $p.DiskNumber -PartitionNumber $p.PartitionNumber -Confirm:$false
    if (-not $before) { continue }
    try {
        $max = (Get-PartitionSupportedSize -DriveLetter $before.DriveLetter).SizeMax
        if ($max -gt $before.Size) { Resize-Partition -DriveLetter $before.DriveLetter -Size $max }
    } catch {
        if (-not $Gui) {
            Write-Host "Место не присоединилось к $($before.DriveLetter): само — это можно сделать в «Управлении дисками» (Расширить том)." -ForegroundColor Yellow
        }
    }
}
if ($Gui) { Emit '@@DONE'; exit 0 }
Write-Host 'SynthOS удалён.' -ForegroundColor Green
if (-not $Yes) { Read-Host 'Нажмите Enter, чтобы закрыть' | Out-Null }
