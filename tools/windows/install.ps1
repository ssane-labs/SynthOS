# Ставит SynthOS рядом с Windows прямо из Windows: без флешки и без настроек прошивки.
#   - находит место: уменьшает том NTFS, берёт свободное место, заменяет ненужный раздел или весь второй диск;
#   - пишет туда систему (система, Chromium, ваши файлы);
#   - кладёт загрузчик в раздел EFI Windows (\EFI\SynthOS) рядом с ядром (\SYNTHOS);
#   - добавляет «SynthOS» в меню загрузки компьютера и один раз запускает его при следующей перезагрузке.
# Параметры:
#   -Mode new        новая установка (по умолчанию)
#         update     обновить / починить уже стоящий SynthOS: система заменяется, файлы и настройки остаются
#         reinstall  поставить заново на тот же раздел: всё в SynthOS стирается
#         boot       починить только запуск: загрузчик, ядро в разделе EFI и пункт меню
#   -Target  где: буква тома (он уменьшится), FREE<диск>[@<МБ>] (свободное место), PART<диск>.<раздел> (раздел
#            стирается), DISK<n> (весь диск стирается), SYN<диск>.<раздел> (стоящий SynthOS, для update/reinstall/boot)
#   -SizeGB N, -Yes (не спрашивать), -NoRestart
#   -Transfer «region,account,theme,wallpaper,bookmarks,Desktop,Documents,...» — что SynthOS возьмёт из Windows
#            при первом запуске (по умолчанию region,account)
#   -Default synthos|windows — что запускать, если в меню ничего не выбрать; -Timeout N — секунд в меню
#   -Gui (для «SynthOS Setup.exe»): ничего не спрашивает, ход — строками «@@STEP имя», «@@PCT n», «@@FAIL текст»,
#        «@@DONE». Список мест для установки даёт probe.ps1.
param([string]$Mode = 'new', [int]$SizeGB = 0, [string]$Target = '', [string]$Transfer = 'region,account',
      [string]$Default = 'synthos', [int]$Timeout = 3, [switch]$Yes, [switch]$NoRestart, [switch]$Gui)
if ($Gui) {
    $Yes = $true
    $NoRestart = $true
    try { [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false) } catch { }
}

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$SynthType = '{53594e54-484f-4f53-8053-796e74684f53}'
$EspType = '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
$MsrType = '{e3c9e316-0b5c-4db8-817d-f92df00215ae}'
$RecoveryType = '{de94bba4-06d1-4d40-a16a-bfd50179d6ac}'
$BootArea = 8192
$MinData = 8192
$Record = 416

function Emit([string]$line) { [Console]::Out.WriteLine($line); [Console]::Out.Flush() }
function Say([string]$text) { if (-not $Gui) { Write-Host $text } }
function Step([string]$text, [string]$name) {
    if ($Gui) { Emit "@@STEP $name"; return }
    Write-Host ''; Write-Host "== $text" -ForegroundColor Cyan
}
function Fail([string]$text) {
    if ($Gui) { Emit "@@FAIL $text"; exit 1 }
    Write-Host ''
    Write-Host "Не выполнено: $text" -ForegroundColor Red
    if (-not $Yes) { Read-Host 'Нажмите Enter, чтобы закрыть' | Out-Null }
    exit 1
}
# Любая непойманная ошибка доходит до Setup.exe текстом, а не пустым экраном
trap { Fail "$($_.Exception.Message) (install.ps1, строка $($_.InvocationInfo.ScriptLineNumber))" }
function Ask([string]$question) {
    if ($Yes) { return $true }
    $answer = Read-Host "$question [y/n]"
    return $answer -match '^(y|yes|д|да)$'
}

$Mode = $Mode.ToLower()
if ($Mode -notin 'new', 'update', 'reinstall', 'boot') { Fail "неизвестный режим $Mode." }
$items = @($Transfer -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })

Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class SynthDisk {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr sa, uint disposition,
                                            uint flags, IntPtr template);
    public static FileStream Open(int disk) {
        SafeFileHandle h = CreateFile(@"\\.\PhysicalDrive" + disk, 0xC0000000u, 3u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);
        if (h.IsInvalid)
            throw new IOException("PhysicalDrive" + disk + ": error " + Marshal.GetLastWin32Error());
        return new FileStream(h, FileAccess.ReadWrite, 1);
    }
}
'@

# Что SynthOS возьмёт из Windows при первом запуске (kernel/gui/setup.c читает \SYNTHOS\WINDOWS.CFG)
function Windows-Settings {
    $lines = @("# from Windows: the first start of SynthOS takes these")
    if ($items -contains 'region') {
        $map = @{ 'en-GB' = 'gb'; 'en' = 'us'; 'ru' = 'ru'; 'uk' = 'ua'; 'de' = 'de'; 'fr' = 'fr'; 'es' = 'es'; 'it' = 'it'
            'pt' = 'pt'; 'pl' = 'pl'; 'be' = 'by'; 'bg' = 'bg'; 'sr' = 'rs'; 'cs' = 'cz'; 'sk' = 'sk'; 'hu' = 'hu'; 'ro' = 'ro'
            'tr' = 'tr'; 'sv' = 'se'; 'fi' = 'fi'; 'nb' = 'no'; 'nn' = 'no'; 'no' = 'no'; 'da' = 'dk'; 'et' = 'ee'
            'lt' = 'lt'; 'el' = 'gr'; 'ko' = 'ko'; 'ja' = 'ja'; 'zh' = 'zh' }
        $keys = @()
        try {
            foreach ($tag in (Get-WinUserLanguageList).LanguageTag) {
                $k = if ($map.ContainsKey($tag)) { $map[$tag] } else { $map[($tag -split '-')[0]] }
                if ($k -and $keys -notcontains $k) { $keys += $k }
            }
        } catch { }
        if ($keys.Count) { $lines += "keyboard=$($keys -join ',')" }
        try {
            $tz = Get-TimeZone
            $o = $tz.BaseUtcOffset
            $off = if ($o.Ticks -eq 0) { 'UTC' } else { '{0}{1:00}:{2:00}' -f $(if ($o.Ticks -lt 0) { '-' } else { '+' }), [Math]::Abs($o.Hours), [Math]::Abs($o.Minutes) }
            $lines += "timezone=$off"
            $zone = $tz.DisplayName -replace '^\(UTC[^)]*\)\s*', ''
            $lines += 'zonename=' + $zone
        } catch { }
        try { $lines += "clock24=$(if ((Get-Culture).DateTimeFormat.ShortTimePattern -cmatch 'H') { 'on' } else { 'off' })" } catch { }
    }
    if ($items -contains 'account') {
        $lines += "user=$env:USERNAME"
        $full = ''
        try { $full = (Get-LocalUser -Name $env:USERNAME -ErrorAction Stop).FullName } catch { }
        if ($full) { $lines += "fullname=$full" }
    }
    if ($items -contains 'theme') {
        try {
            $light = (Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize' -ErrorAction Stop).AppsUseLightTheme
            if ($null -ne $light) { $lines += "theme=$(if ($light -eq 0) { 'dark' } else { 'light' })" }
        } catch { }
    }
    # файлы, закладки и обои SynthOS копирует сам с диска Windows (Migration Assistant) после первого входа
    $migrate = @($items | Where-Object { $_ -in 'Desktop', 'Documents', 'Downloads', 'Pictures', 'Music', 'Videos', 'bookmarks', 'wallpaper' })
    if ($migrate.Count) {
        $lines += "migrate=$($migrate -join ',')"
        $lines += "migrateuser=$(Split-Path $env:USERPROFILE -Leaf)"
    }
    ($lines -join "`n") + "`n"
}

function Read-Exact($stream, [byte[]]$buffer, [int]$count) {
    $got = 0
    while ($got -lt $count) {
        $n = $stream.Read($buffer, $got, $count - $got)
        if ($n -le 0) { throw 'файл system.img короче, чем нужно' }
        $got += $n
    }
}

function Copy-Region($src, $dst, [long]$from, [long]$to, [long]$bytes, [string]$what) {
    $buffer = New-Object byte[] (4MB)
    $src.Position = $from
    $dst.Position = $to
    $total = $bytes
    while ($bytes -gt 0) {
        $n = [int][Math]::Min($bytes, [long]$buffer.Length)
        Read-Exact $src $buffer $n
        $dst.Write($buffer, 0, $n)
        $bytes -= $n
        if ($Gui) {
            $script:copied += $n
            $pct = [int](100 * $script:copied / [Math]::Max(1, $script:copyTotal))
            if ($pct -ne $script:lastPct) { $script:lastPct = $pct; Emit "@@PCT $pct" }
        } else {
            Write-Progress -Activity 'Копирование SynthOS' -Status $what -PercentComplete ([int](100 * ($total - $bytes) / $total))
        }
    }
    if (-not $Gui) { Write-Progress -Activity 'Копирование SynthOS' -Completed }
}

function Free-Letter {
    foreach ($l in [char[]]'ZYXWVUTSRQPONMLKJIHG') { if (-not (Test-Path "$($l):\")) { return "$($l):" } }
    return $null
}

if (-not $Gui) { Write-Host 'SynthOS: установка рядом с Windows' -ForegroundColor White }

# 1. Проверки
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Fail 'нужны права администратора: запустите «SynthOS Setup.exe» или «Install SynthOS.cmd» (они сами их попросят).'
}
if ($env:firmware_type -and $env:firmware_type -ne 'UEFI') {
    Fail 'Windows запущена в старом режиме BIOS (Legacy/CSM). Так можно поставить SynthOS только с флешки на отдельный диск (docs/INSTALL.md).'
}
$files = @('system.img', 'EFI\KERNEL.BIN', 'EFI\grubx64.efi')
foreach ($f in $files) {
    if (-not (Test-Path (Join-Path $here $f))) { Fail "рядом со скриптом нет $f — распакуйте архив целиком." }
}
$shim = Test-Path (Join-Path $here 'EFI\shimx64.efi')
Get-ChildItem -Path $here -Recurse -File | Unblock-File -ErrorAction SilentlyContinue

$sysLetter = $env:SystemDrive.Substring(0, 1).ToUpper()
$sysDisk = Get-Disk -Number (Get-Partition -DriveLetter $sysLetter).DiskNumber
if ($sysDisk.PartitionStyle -ne 'GPT') { Fail 'диск с Windows размечен как MBR, а не GPT.' }

$secure = $false
try { $secure = Confirm-SecureBootUEFI } catch { $secure = $false }

# 2. Образ системы: загрузочная область, раздел EFI, пакет программ
$img = [IO.File]::OpenRead((Join-Path $here 'system.img'))
$sector0 = New-Object byte[] 512
Read-Exact $img $sector0 512
if ([Text.Encoding]::ASCII.GetString($sector0, 416, 4) -ne 'SYID') { Fail 'system.img повреждён (нет записи SynthOS).' }
$systemSectors = if ([BitConverter]::ToUInt32($sector0, 428) -band 2) { 32768 } else { 16384 }
$head = New-Object byte[] 16
$img.Position = [long]$systemSectors * 512
Read-Exact $img $head 16
$bundle = 0
if ([Text.Encoding]::ASCII.GetString($head, 0, 8) -eq 'SYNTHBDL') { $bundle = [BitConverter]::ToUInt32($head, 12) }
if ($img.Length -lt ([long]$systemSectors + $bundle) * 512) { Fail 'system.img обрезан — скачайте архив заново.' }
$need = [long]($systemSectors + $bundle + $MinData) * 512
$minGB = [int][Math]::Ceiling($need / 1GB) + 1

# 3. Куда ставить
$disk = $null; $letter = $null; $part = $null; $how = $null; $offset = $null; $replace = $null; $maxGB = 0
if ($Mode -ne 'new') {
    # стоящий SynthOS: SYN<диск>.<раздел>, или первый найденный
    if ($Target -match '^SYN(\d+)\.(\d+)$') {
        $part = Get-Partition -DiskNumber ([int]$Matches[1]) -PartitionNumber ([int]$Matches[2])
    } else {
        $part = @(Get-Partition | Where-Object { $_.GptType -eq $SynthType }) | Select-Object -First 1
    }
    if (-not $part -or $part.GptType -ne $SynthType) { Fail 'SynthOS на этом компьютере не найден.' }
    $disk = Get-Disk -Number $part.DiskNumber
    $how = 'existing'
} elseif ($Target -match '^DISK(\d+)$') {
    $disk = Get-Disk -Number ([int]$Matches[1])
    if ($disk.Number -eq $sysDisk.Number -or $disk.IsBoot -or $disk.IsSystem) { Fail 'на этом диске Windows: его нельзя стереть целиком.' }
    if ($disk.IsReadOnly -or $disk.IsOffline) { Fail "диск $($disk.Number) только для чтения или отключён." }
    if ($disk.LogicalSectorSize -ne 512) { Fail "у диска $($disk.Number) секторы не по 512 байт." }
    $how = 'disk'
    $maxGB = [int][Math]::Floor(($disk.Size - 2MB) / 1GB)
} elseif ($Target -match '^PART(\d+)\.(\d+)$') {
    $replace = Get-Partition -DiskNumber ([int]$Matches[1]) -PartitionNumber ([int]$Matches[2])
    $disk = Get-Disk -Number $replace.DiskNumber
    $l = if ($replace.DriveLetter) { ([string]$replace.DriveLetter).ToUpper() } else { '' }
    if ($disk.PartitionStyle -ne 'GPT') { Fail "диск $($disk.Number) размечен как MBR: замените весь диск или выберите другое место." }
    if ($l -eq $sysLetter -or $replace.IsBoot -or $replace.IsSystem -or
        $replace.GptType -in $EspType, $MsrType, $RecoveryType) { Fail 'этот раздел нужен Windows, его нельзя заменить.' }
    $how = 'replace'
    $maxGB = [int][Math]::Floor($replace.Size / 1GB)
} elseif ($Target -match '^FREE(\d+)(@(\d+))?$') {
    $disk = Get-Disk -Number ([int]$Matches[1])
    if ($Matches[3]) { $offset = [long]$Matches[3] * 1MB }
    $how = 'free'
    $maxGB = [int][Math]::Floor($disk.LargestFreeExtent / 1GB)
} else {
    # том NTFS, который уменьшится; без -Target — диск Windows (или выбор в консоли)
    $places = @()
    foreach ($p in @(Get-Partition | Where-Object { $_.DriveLetter })) {
        $l = ([string]$p.DriveLetter).ToUpper()
        if ($Target -and $l -ne $Target.TrimEnd(':').ToUpper()) { continue }
        $d = Get-Disk -Number $p.DiskNumber
        if ($d.PartitionStyle -ne 'GPT' -or $d.LogicalSectorSize -ne 512 -or $d.IsReadOnly -or $d.IsOffline) { continue }
        try {
            $v = Get-Volume -DriveLetter $l -ErrorAction Stop
            if ($v.FileSystem -ne 'NTFS') { continue }
            $range = Get-PartitionSupportedSize -DriveLetter $l -ErrorAction Stop
        } catch { continue }
        $keep = if ($l -eq $sysLetter) { 15GB } else { 1GB }
        $max = [int][Math]::Floor([Math]::Min([double]$p.Size - [double]$range.SizeMin, [double]$v.SizeRemaining - [double]$keep) / 1GB)
        if ($max -ge $minGB) {
            $places += [pscustomobject]@{ Letter = $l; Disk = $d; Max = $max
                Text = "том $($l): «$($v.FileSystemLabel)» на диске $($d.Number) ($($d.FriendlyName)), можно отдать до $max ГБ" }
        }
    }
    if (-not $places) {
        if ($Target) { Fail "том $($Target): нельзя уменьшить на $minGB ГБ: на нём мало места или Windows держит файлы в конце тома." }
        Fail "нигде нет $minGB ГБ: освободите место на любом диске и запустите установку снова."
    }
    $place = $places | Where-Object { $_.Letter -eq $sysLetter } | Select-Object -First 1
    if (-not $place) { $place = $places[0] }
    if (-not $Yes -and -not $Target -and $places.Count -gt 1) {
        Say ''
        Say 'Какой том уменьшить:'
        for ($i = 0; $i -lt $places.Count; $i++) { Say ("  {0}. {1}" -f ($i + 1), $places[$i].Text) }
        $answer = Read-Host "Номер (Enter — $([array]::IndexOf($places, $place) + 1))"
        if ($answer -match '^\d+$' -and [int]$answer -ge 1 -and [int]$answer -le $places.Count) { $place = $places[[int]$answer - 1] }
        elseif ($answer -ne '') { Fail 'нужен номер из списка.' }
    }
    $disk = $place.Disk
    $letter = $place.Letter
    $maxGB = $place.Max
    $how = 'shrink'
}

if ($how -ne 'existing') {
    if ($SizeGB -le 0) {
        $default = if ($how -eq 'replace') { $maxGB } else { [Math]::Min(64, $maxGB) }
        if ($Yes) { $SizeGB = $default } else {
            $answer = Read-Host "Сколько гигабайт отдать SynthOS? ($minGB..$maxGB, Enter — $default)"
            if ($answer -eq '') { $SizeGB = $default } elseif ($answer -match '^\d+$') { $SizeGB = [int]$answer } else { Fail 'нужно число.' }
        }
    }
    if ($SizeGB -gt $maxGB -and $how -eq 'shrink') {
        Fail "у тома $($letter): Windows может отнять только $maxGB ГБ (в конце тома лежат файлы, которые нельзя сдвинуть). Выберите размер поменьше."
    }
    if ($SizeGB -lt $minGB -or $SizeGB -gt $maxGB) { Fail "размер должен быть от $minGB до $maxGB ГБ." }
}
$bytes = [long]$SizeGB * 1GB

Say ''
Say "Диск:      $($disk.FriendlyName) (диск $($disk.Number))"
switch ($how) {
    'shrink' { Say "Том:       $($letter): уменьшится на $SizeGB ГБ, ваши файлы не трогаются" }
    'free' { Say "Место:     свободное место на диске $($disk.Number), $SizeGB ГБ" }
    'replace' { Say "Раздел:    $($replace.PartitionNumber) ($([int]($replace.Size / 1GB)) ГБ) будет стёрт" }
    'disk' { Say "Диск $($disk.Number) будет стёрт целиком" }
    'existing' { Say "SynthOS:   раздел $($part.PartitionNumber), режим $Mode" }
}
if ($secure -and -not $shim) {
    Say 'Secure Boot включён, а в этом архиве нет shim: добавьте SYNTHOS\synthos-key.cer в db прошивки или выключите Secure Boot.'
}
if (-not (Ask 'Продолжить?')) { Fail 'отменено.' }

# 4. BitLocker: меню загрузки меняется, поэтому защита приостанавливается на две перезагрузки
try {
    $bl = Get-CimInstance -Namespace 'root\cimv2\Security\MicrosoftVolumeEncryption' -ClassName Win32_EncryptableVolume -Filter "DriveLetter='$($sysLetter):'" -ErrorAction Stop
    if ($bl -and $bl.ProtectionStatus -eq 1) {
        Step 'BitLocker: защита приостанавливается на 2 перезагрузки' 'bitlocker'
        Suspend-BitLocker -MountPoint "$($sysLetter):" -RebootCount 2 | Out-Null
    }
} catch { }

# 5. Место для SynthOS
switch ($how) {
    'shrink' {
        Step "Уменьшение $($letter): на $SizeGB ГБ" 'space'
        $cpart = Get-Partition -DriveLetter $letter
        $oldEnd = $cpart.Offset + $cpart.Size
        try { Resize-Partition -DriveLetter $letter -Size ($cpart.Size - $bytes) } catch { Fail "Windows не смогла уменьшить $($letter): $($_.Exception.Message)" }
        $cpart = Get-Partition -DriveLetter $letter
        $start = [long][Math]::Ceiling(($cpart.Offset + $cpart.Size) / 1MB) * 1MB
        $size = [long][Math]::Floor(($oldEnd - $start) / 1MB) * 1MB
        try {
            $part = New-Partition -DiskNumber $disk.Number -Offset $start -Size $size -GptType $SynthType
        } catch {
            Resize-Partition -DriveLetter $letter -Size (Get-PartitionSupportedSize -DriveLetter $letter).SizeMax -ErrorAction SilentlyContinue
            Fail "не удалось создать раздел: $($_.Exception.Message)"
        }
    }
    'free' {
        Step "Новый раздел $SizeGB ГБ на диске $($disk.Number)" 'space'
        try {
            if ($offset) { $part = New-Partition -DiskNumber $disk.Number -Offset $offset -Size $bytes -GptType $SynthType }
            else { $part = New-Partition -DiskNumber $disk.Number -Size $bytes -GptType $SynthType }
        } catch { Fail "не удалось создать раздел: $($_.Exception.Message)" }
    }
    'replace' {
        Step "Замена раздела $($replace.PartitionNumber) на диске $($disk.Number)" 'space'
        $start = [long]$replace.Offset
        $size = [long][Math]::Min([long]$replace.Size, $bytes)
        try {
            Remove-Partition -DiskNumber $disk.Number -PartitionNumber $replace.PartitionNumber -Confirm:$false
            $part = New-Partition -DiskNumber $disk.Number -Offset $start -Size $size -GptType $SynthType
        } catch { Fail "не удалось заменить раздел: $($_.Exception.Message)" }
    }
    'disk' {
        Step "Разметка диска $($disk.Number)" 'space'
        try {
            if ($disk.PartitionStyle -ne 'RAW') { Clear-Disk -Number $disk.Number -RemoveData -RemoveOEM -Confirm:$false }
            Initialize-Disk -Number $disk.Number -PartitionStyle GPT -ErrorAction SilentlyContinue
            if ((Get-Disk -Number $disk.Number).PartitionStyle -ne 'GPT') { Set-Disk -Number $disk.Number -PartitionStyle GPT }
            $part = New-Partition -DiskNumber $disk.Number -Offset 1MB -Size ([Math]::Min($bytes, [long]$disk.Size - 2MB)) -GptType $SynthType
        } catch { Fail "не удалось разметить диск: $($_.Exception.Message)" }
    }
}
if ($part.Offset / 512 -ge 4294967296) {
    if ($how -ne 'existing') { Remove-Partition -DiskNumber $disk.Number -PartitionNumber $part.PartitionNumber -Confirm:$false }
    Fail 'раздел оказался дальше 2 ТБ от начала диска; выберите другое место.'
}
$lba = [long]($part.Offset / 512)
$sectors = [long]($part.Size / 512)

# 6. Система на раздел
$dev = $null
$id = New-Object byte[] 8
try {
    $dev = [SynthDisk]::Open($disk.Number)
    $old = New-Object byte[] 512
    $dev.Position = $lba * 512
    Read-Exact $dev $old 512
    $oldOk = [Text.Encoding]::ASCII.GetString($old, 416, 4) -eq 'SYID'
    if ($Mode -ne 'new' -and $oldOk) { [Array]::Copy($old, 420, $id, 0, 8) }
    else {
        $rng = [Security.Cryptography.RandomNumberGenerator]::Create()
        do { $rng.GetBytes($id) } while (($id | Where-Object { $_ -ne 0 }).Count -eq 0)
    }
    if ($Mode -eq 'update') {
        # как обновление изнутри SynthOS: загрузочная область заменяется, запись установки и файлы остаются
        if ($oldOk) {
            $oldSystem = if ([BitConverter]::ToUInt32($old, 428) -band 2) { 32768 } else { 16384 }
            if ($oldSystem -ne $systemSectors) { throw 'эта версия размечает раздел иначе — нужна переустановка (файлы в SynthOS сотрутся).' }
        }
        Step 'Обновление системы' 'copy'
        $oldBundle = 0
        $oh = New-Object byte[] 512   # a disk reads whole sectors
        $dev.Position = ($lba + $systemSectors) * 512
        Read-Exact $dev $oh 512
        if ([Text.Encoding]::ASCII.GetString($oh, 0, 8) -eq 'SYNTHBDL') { $oldBundle = [BitConverter]::ToUInt32($oh, 12) }
        $sameBundle = $oldOk -and $bundle -gt 0 -and $oldBundle -eq $bundle
        $script:copied = 0; $script:lastPct = -1
        $script:copyTotal = [long]($BootArea - 1) * 512 + $(if ($sameBundle) { [long]$bundle * 512 } else { 0 })
        Copy-Region $img $dev 512 ($lba * 512 + 512) ([long]($BootArea - 1) * 512) 'система'
        # программы (Chromium) — только если пакет того же размера: за ним начинаются ваши файлы
        if ($sameBundle) { Copy-Region $img $dev ([long]$systemSectors * 512) (($lba + $systemSectors) * 512) ([long]$bundle * 512) 'программы' }
        $record = if ($oldOk) { [byte[]]$old.Clone() } else { [byte[]]$sector0.Clone() }
        [Array]::Copy($sector0, 0, $record, 0, $Record)
        if (-not $oldOk) {
            [Array]::Copy($id, 0, $record, 420, 8)
            $flags = [BitConverter]::ToUInt32($record, 428) -bor 1
            [Array]::Copy([BitConverter]::GetBytes([uint32]$flags), 0, $record, 428, 4)
            for ($i = 446; $i -lt 510; $i++) { $record[$i] = 0 }
        }
        $record[510] = 0x55; $record[511] = 0xAA
        $dev.Position = $lba * 512
        $dev.Write($record, 0, 512)
    } elseif ($Mode -eq 'new' -or $Mode -eq 'reinstall') {
        if ([long]($systemSectors + $bundle + $MinData) -gt $sectors) { throw "раздел меньше $minGB ГБ." }
        Step 'Копирование системы' 'copy'
        $script:copied = 0; $script:lastPct = -1
        $script:copyTotal = [long]($BootArea + $bundle) * 512
        $record = [byte[]]$sector0.Clone()
        [Array]::Copy($id, 0, $record, 420, 8)
        $flags = [BitConverter]::ToUInt32($record, 428) -bor 1
        [Array]::Copy([BitConverter]::GetBytes([uint32]$flags), 0, $record, 428, 4)
        for ($i = 446; $i -lt 510; $i++) { $record[$i] = 0 }
        Copy-Region $img $dev 0 ($lba * 512) ([long]$BootArea * 512) 'загрузочная область'
        if ($bundle -gt 0) {
            Copy-Region $img $dev ([long]$systemSectors * 512) (($lba + $systemSectors) * 512) ([long]$bundle * 512) 'программы (Chromium)'
        }
        # начало области файлов стирается: SynthOS создаст её заново при первом запуске
        $dev.Position = ($lba + $systemSectors + $bundle) * 512
        $zero = New-Object byte[] (16 * 512)
        $dev.Write($zero, 0, $zero.Length)
        $dev.Position = $lba * 512
        $dev.Write($record, 0, 512)
    } elseif (-not $oldOk) {
        throw 'система SynthOS на разделе повреждена — выберите «Починить SynthOS».'
    }
    $dev.Flush()
} catch {
    if ($dev) { $dev.Dispose() }
    Fail "запись на диск: $($_.Exception.Message)"
}
$dev.Dispose()
$img.Dispose()

# 7. Загрузчик и ядро в раздел EFI Windows
Step 'Загрузчик в раздел EFI' 'efi'
$esp = Free-Letter
if (-not $esp) { Fail 'нет свободной буквы диска для раздела EFI.' }
mountvol $esp /S | Out-Null
if (-not (Test-Path "$esp\EFI")) { Fail 'не удалось открыть раздел EFI (mountvol /S).' }
try {
    $free = (New-Object IO.DriveInfo($esp)).AvailableFreeSpace
    $have = 0
    foreach ($f in 'EFI\SynthOS', 'SYNTHOS') {
        if (Test-Path "$esp\$f") { $have += (Get-ChildItem "$esp\$f" -File -Recurse | Measure-Object -Property Length -Sum).Sum }
    }
    $want = (Get-ChildItem (Join-Path $here 'EFI') -File | Measure-Object -Property Length -Sum).Sum + 1MB
    if ($free + $have -lt $want) { throw "в разделе EFI свободно $([int]($free / 1MB)) МБ, нужно $([int]($want / 1MB)) МБ" }
    New-Item -ItemType Directory -Force -Path "$esp\EFI\SynthOS", "$esp\SYNTHOS" | Out-Null
    if ($shim) {
        foreach ($f in 'shimx64.efi', 'grubx64.efi', 'mmx64.efi') { Copy-Item (Join-Path $here "EFI\$f") "$esp\EFI\SynthOS\$f" -Force }
        $loader = '\EFI\SynthOS\shimx64.efi'
    } else {
        Copy-Item (Join-Path $here 'EFI\grubx64.efi') "$esp\EFI\SynthOS\synthos.efi" -Force
        $loader = '\EFI\SynthOS\synthos.efi'
    }
    foreach ($f in 'KERNEL.BIN', 'synthos-key.cer', 'SHIM.TXT') {
        if (Test-Path (Join-Path $here "EFI\$f")) { Copy-Item (Join-Path $here "EFI\$f") "$esp\SYNTHOS\$f" -Force }
    }
    # the key once more at the top of the partition with a short name: some firmware key menus (MSI) open no folders
    $cer = Join-Path $here 'EFI\synthos-key.cer'
    if (Test-Path $cer) { Copy-Item $cer "$esp\SYNTHOS.CER" -Force }
    $hex = ($id | ForEach-Object { $_.ToString('x2') }) -join ''
    $def = if ($Default -eq 'windows') { "default=windows`n" } else { '' }
    $cfg = "# SynthOS installation: the loader reads this file`nsystem=$lba`nsectors=$sectors`nid=$hex`nregister=1`ntimeout=$Timeout`n$def"
    [IO.File]::WriteAllText("$esp\SYNTHOS\SYSTEM.CFG", $cfg, (New-Object Text.ASCIIEncoding))
    if ($Mode -eq 'new' -or $Mode -eq 'reinstall') {
        # что SynthOS возьмёт из Windows при первом запуске: раскладки, часовой пояс, имя, тема, файлы
        [IO.File]::WriteAllText("$esp\SYNTHOS\WINDOWS.CFG", (Windows-Settings), (New-Object Text.UTF8Encoding($false)))
    }
} catch {
    mountvol $esp /D | Out-Null
    Fail "раздел EFI: $($_.Exception.Message)"
}
mountvol $esp /D | Out-Null

# 8. Пункт меню загрузки и запуск SynthOS при следующей перезагрузке
Step 'Меню загрузки' 'boot'
$entry = $null
$text = (& bcdedit.exe /enum firmware) -join "`n"
foreach ($block in ($text -split "`n\s*`n")) {
    if ($block -match '(?m)\sSynthOS\s*$') {
        $entry = [regex]::Match($block, '\{[0-9a-fA-F-]{36}\}').Value
        if ($entry) { break }
    }
}
if (-not $entry) {
    $out = (& bcdedit.exe /copy '{bootmgr}' /d 'SynthOS') -join ' '
    $entry = [regex]::Match($out, '\{[0-9a-fA-F-]{36}\}').Value
    if (-not $entry) { Fail "bcdedit: $out" }
}
& bcdedit.exe /set $entry path $loader | Out-Null
& bcdedit.exe /set '{fwbootmgr}' displayorder $entry /addfirst | Out-Null
# Windows puts its own entry back in front after its updates: a task puts SynthOS first again at every start
try {
    $action = New-ScheduledTaskAction -Execute 'bcdedit.exe' -Argument "/set {fwbootmgr} displayorder $entry /addfirst"
    $who = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
    Register-ScheduledTask -TaskName 'SynthOS boot menu' -Action $action -Trigger (New-ScheduledTaskTrigger -AtStartup) `
        -Principal $who -Force | Out-Null
} catch { }
& bcdedit.exe /set '{fwbootmgr}' bootsequence $entry | Out-Null

if ($Gui) { Emit '@@DONE'; exit 0 }
Write-Host ''
Write-Host 'Готово. При следующей перезагрузке запустится SynthOS; дальше при каждом включении будет меню' -ForegroundColor Green
Write-Host 'SynthOS / Windows. Удалить SynthOS: «SynthOS Setup.exe» или «Uninstall SynthOS.cmd».' -ForegroundColor Green
if (-not $NoRestart -and (Ask 'Перезагрузить компьютер сейчас?')) { Restart-Computer -Force }
elseif (-not $Yes) { Read-Host 'Нажмите Enter, чтобы закрыть' | Out-Null }
