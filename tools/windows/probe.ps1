# Быстрая проверка компьютера для «SynthOS Setup.exe»: диски, разделы, свободное место, уже стоящий SynthOS
# и что можно перенести из Windows. Ничего не меняет. Пишет строки (поля через «|»):
#   @@SYS secure|bitlocker|uefi|user|fullname|theme|wallpaper|bookmarks|folders|profile
#   @@DISK номер|название|ГБ|шина|разметка|флаги            флаги: s — здесь Windows, b — загрузочный, x — нельзя менять
#   @@PART диск|номер|буква|метка|ФС|ГБ|свободно ГБ|вид|смещение МБ|можно отдать ГБ|флаги
#          вид: efi, msr, recovery, synthos, windows, data, other; флаги: e — зашифрован BitLocker, x — не трогать
#   @@FREE диск|смещение МБ|ГБ
#   @@BOOT 1|0 — есть ли пункт SynthOS в меню загрузки
#   @@READY — основное готово; дальше уточнения:
#   @@SHRINK буква|ГБ — сколько на самом деле можно отнять у тома (Windows считает это долго)
# Вызывается без окна, от администратора: powershell -File probe.ps1
param([int]$KeepSystemGB = 15)
try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false) } catch { }
$ErrorActionPreference = 'SilentlyContinue'
$ProgressPreference = 'SilentlyContinue'

$SynthType = '{53594e54-484f-4f53-8053-796e74684f53}'
$EspType = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
$MsrType = '{e3c9e316-0b5c-4db8-817d-f92df00215ae}'
$RecoveryType = '{de94bba4-06d1-4d40-a16a-bfd50179d6ac}'

function Emit([string]$line) { [Console]::Out.WriteLine($line); [Console]::Out.Flush() }
function Clean($v) { if ($null -eq $v) { return '' }; return ([string]$v -replace '[|\r\n]', '/').Trim() }
function GB([double]$bytes) { return [Math]::Round($bytes / 1GB, 1).ToString([Globalization.CultureInfo]::InvariantCulture) }

$sysLetter = $env:SystemDrive.Substring(0, 1).ToUpper()

# Что можно взять из Windows
$secure = $false
try { $secure = [bool](Confirm-SecureBootUEFI -ErrorAction Stop) } catch { }
$uefi = -not $env:firmware_type -or $env:firmware_type -eq 'UEFI'
$encrypted = @{}
$protected = $false
try {
    foreach ($e in @(Get-CimInstance -Namespace 'root\cimv2\Security\MicrosoftVolumeEncryption' -ClassName Win32_EncryptableVolume -ErrorAction Stop)) {
        if (-not $e.DriveLetter) { continue }
        $l = $e.DriveLetter.Substring(0, 1).ToUpper()
        if ($e.ProtectionStatus -eq 1 -or ($e.ConversionStatus -and $e.ConversionStatus -ne 0)) { $encrypted[$l] = $true }
        if ($l -eq $sysLetter -and $e.ProtectionStatus -eq 1) { $protected = $true }
    }
} catch { }
$theme = ''
try {
    $light = (Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize' -ErrorAction Stop).AppsUseLightTheme
    if ($null -ne $light) { $theme = if ($light -eq 0) { 'dark' } else { 'light' } }
} catch { }
$userDir = $env:USERPROFILE
$wallpaper = Test-Path (Join-Path $env:APPDATA 'Microsoft\Windows\Themes\TranscodedWallpaper')
$bookmarks = (Test-Path (Join-Path $env:LOCALAPPDATA 'Google\Chrome\User Data\Default\Bookmarks')) -or
             (Test-Path (Join-Path $env:LOCALAPPDATA 'Microsoft\Edge\User Data\Default\Bookmarks'))
$folders = @('Desktop', 'Documents', 'Downloads', 'Pictures', 'Music', 'Videos' | Where-Object { Test-Path (Join-Path $userDir $_) })
$full = ''
try { $full = (Get-LocalUser -Name $env:USERNAME -ErrorAction Stop).FullName } catch { }
$flag = { param($b) if ($b) { '1' } else { '0' } }
Emit ('@@SYS ' + ((& $flag $secure), (& $flag $protected), (& $flag $uefi), (Clean $env:USERNAME), (Clean $full), $theme,
    (& $flag $wallpaper), (& $flag $bookmarks), ($folders -join ','), (Clean (Split-Path $userDir -Leaf)) -join '|'))

# Диски и разделы: один вызов на каждое, без медленных расчётов
$volumes = @{}
foreach ($v in @(Get-Volume)) { if ($v.DriveLetter) { $volumes[([string]$v.DriveLetter).ToUpper()] = $v } }
$allParts = @(Get-Partition)
$shrinkable = @()
foreach ($d in @(Get-Disk | Sort-Object Number)) {
    $parts = @($allParts | Where-Object { $_.DiskNumber -eq $d.Number } | Sort-Object Offset)
    $hasWindows = [bool]($parts | Where-Object { $_.DriveLetter -and ([string]$_.DriveLetter).ToUpper() -eq $sysLetter })
    $locked = $d.IsReadOnly -or $d.IsOffline -or $d.LogicalSectorSize -ne 512
    $flags = ''
    if ($hasWindows) { $flags += 's' }
    if ($d.IsBoot -or $d.IsSystem) { $flags += 'b' }
    if ($locked) { $flags += 'x' }
    Emit ('@@DISK ' + ($d.Number, (Clean $d.FriendlyName), (GB $d.Size), (Clean $d.BusType), (Clean $d.PartitionStyle), $flags -join '|'))
    foreach ($p in $parts) {
        $letter = if ($p.DriveLetter) { ([string]$p.DriveLetter).ToUpper() } else { '' }
        $v = if ($letter) { $volumes[$letter] } else { $null }
        $type = [string]$p.GptType
        $kind = 'other'
        if ($type -eq $SynthType) { $kind = 'synthos' }
        elseif ($type -eq $EspType -or $p.Type -eq 'System') { $kind = 'efi' }
        elseif ($type -eq $MsrType -or $p.Type -eq 'Reserved') { $kind = 'msr' }
        elseif ($type -eq $RecoveryType -or $p.Type -eq 'Recovery') { $kind = 'recovery' }
        elseif ($letter -eq $sysLetter) { $kind = 'windows' }
        elseif ($v -or $p.Type -eq 'Basic' -or $p.Type -eq 'IFS') { $kind = 'data' }
        $free = if ($v) { $v.SizeRemaining } else { 0 }
        $fs = if ($v) { $v.FileSystem } else { '' }
        $pflags = ''
        if ($letter -and $encrypted[$letter]) { $pflags += 'e' }
        if ($locked -or $p.IsBoot -or $p.IsSystem -or $kind -eq 'windows' -or $kind -eq 'efi' -or $kind -eq 'msr' -or
            $kind -eq 'recovery' -or ($letter -and $env:TEMP -and $env:TEMP.Substring(0, 1).ToUpper() -eq $letter)) { $pflags += 'x' }
        # сколько можно отнять у тома: пока прикидка по свободному месту, точное число придёт строкой @@SHRINK
        $keep = if ($letter -eq $sysLetter) { [double]$KeepSystemGB * 1GB } else { 1GB }
        $give = 0
        if ($fs -eq 'NTFS' -and $d.PartitionStyle -eq 'GPT' -and -not $locked) {
            $give = [Math]::Max(0, [Math]::Floor(([double]$free - $keep) / 1GB))
            $shrinkable += $letter
        }
        Emit ('@@PART ' + ($d.Number, $p.PartitionNumber, $letter, (Clean $(if ($v) { $v.FileSystemLabel } else { '' })), (Clean $fs),
            (GB $p.Size), (GB $free), $kind, [long]($p.Offset / 1MB), $give, $pflags -join '|'))
    }
    # свободные куски диска между разделами (GPT: первый и последний мегабайт заняты разметкой)
    if ($d.PartitionStyle -eq 'GPT' -and -not $locked) {
        $at = [long]1MB
        $end = [long]$d.Size - 1MB
        foreach ($p in ($parts + @([pscustomobject]@{ Offset = $end; Size = 0 }))) {
            $gap = [long]$p.Offset - $at
            if ($gap -ge 2GB) { Emit ('@@FREE ' + ($d.Number, [long][Math]::Ceiling($at / 1MB), (GB $gap) -join '|')) }
            $at = [Math]::Max($at, [long]$p.Offset + [long]$p.Size)
        }
    }
}

$boot = $false
try { $boot = ((& bcdedit.exe /enum firmware) -join "`n") -match '(?m)\sSynthOS\s*$' } catch { }
Emit ('@@BOOT ' + (& $flag $boot))
Emit '@@READY'

# Точный предел уменьшения: Windows для этого смотрит, где на томе лежат неперемещаемые файлы — секунды на том
foreach ($letter in ($shrinkable | Sort-Object { if ($_ -eq $sysLetter) { 0 } else { 1 } })) {
    try {
        $range = Get-PartitionSupportedSize -DriveLetter $letter -ErrorAction Stop
        $p = Get-Partition -DriveLetter $letter
        $v = $volumes[$letter]
        $keep = if ($letter -eq $sysLetter) { [double]$KeepSystemGB * 1GB } else { 1GB }
        $max = [Math]::Floor([Math]::Min([double]$p.Size - [double]$range.SizeMin, [double]$v.SizeRemaining - $keep) / 1GB)
        Emit ('@@SHRINK ' + ($letter, [Math]::Max(0, $max) -join '|'))
    } catch { }
}
exit 0
