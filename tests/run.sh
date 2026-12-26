#!/bin/sh
# Boots a serial-console SynthOS image in QEMU, types commands and checks the output.
# usage: tests/run.sh build/serial/synthos.img

image=${1:-build/serial/synthos.img}
qemu=${QEMU:-qemu-system-x86_64}
work=$(mktemp -d)
trap '[ -n "$TEST_KEEP" ] && cp "$work/output" "$TEST_KEEP"; rm -rf "$work"' EXIT
cp "$image" "$work/disk.img"
dd if=/dev/zero of="$work/fat.img" count=16384 bs=1k 2>/dev/null
mkfs.fat -n SYNTHTEST "$work/fat.img" >/dev/null
echo "hello from fat" > "$work/note.txt"
mcopy -i "$work/fat.img" "$work/note.txt" "::/Long Name Note.txt"
cat > "$work/page.html" <<'EOF'
<html><head><title>Test &amp; Page</title><script>document.write("no")</script></head><body>
<h1>Hello</h1><p>A <b>bold</b> word and a <a href="next.html">link</a>.</p>
<ul><li>first</li><li>second</li></ul><ol start="3"><li>third</li></ol>
<div hidden>invisible</div><p style="display: none">gone</p>
<form action="/find"><input name="q" placeholder="Query"><input type="submit" value="Go"></form>
<pre>  keep   spaces</pre><p>Caf&eacute; &mdash; &#x41;&#66;</p></body></html>
EOF
mcopy -i "$work/fat.img" "$work/page.html" ::/page.html
python3 -c "import struct,sys; open(sys.argv[1],'wb').write(b'BM'+struct.pack('<IHHIIiiHHIIiiII',90,0,0,54,40,12,1,1,24,0,36,0,0,0,0)+b'\xff'*36)" "$work/flat.bmp" &&
    mcopy -i "$work/fat.img" "$work/flat.bmp" ::/flat.bmp
# a WireGuard server on the host (tests/wgpeer.py); the configuration for it goes on the FAT drive
wgport=$((20000 + $$ % 9000))
python3 -I tests/wgpeer.py --config "$wgport" > "$work/test-vpn.conf" && mcopy -i "$work/fat.img" "$work/test-vpn.conf" ::/test-vpn.conf
python3 -c "import zipfile,sys; z=zipfile.ZipFile(sys.argv[1],'w',zipfile.ZIP_DEFLATED); z.writestr('pkg/readme.txt','zipped hello '*20); z.writestr('pkg/sub/a.txt','A'); z.close()" "$work/t.zip" &&
    mcopy -i "$work/fat.img" "$work/t.zip" ::/t.zip
python3 -I tests/msix.py "$work" &&
    for f in tool.msix uwp.msix tool.msixbundle; do mcopy -i "$work/fat.img" "$work/$f" ::/$f; done
mcopy -i "$work/fat.img" tests/fonts/InterSubset.otf ::/inter.otf
python3 -I tests/nvrom.py "$work/gtx.rom" && mcopy -i "$work/fat.img" "$work/gtx.rom" ::/gtx.rom
python3 -I tests/pptx.py "$work/order.pptx" && mcopy -i "$work/fat.img" "$work/order.pptx" ::/order.pptx
# exFAT and NTFS partitions on a third drive (tests/foreignfs.py), read by the 64-bit kernel
foreign=""
[ "$KERNEL64" = 1 ] && python3 -I tests/foreignfs.py "$work/foreign.img" &&
    foreign="-drive format=raw,file=$work/foreign.img,index=2"
# an empty fourth drive for an encrypted volume
[ -n "$foreign" ] && truncate -s 8M "$work/spare.img" &&
    foreign="$foreign -drive format=raw,file=$work/spare.img,index=3"
python3 -I tests/photos.py "$work" &&
    for f in face face2 red tall; do mcopy -i "$work/fat.img" "$work/$f.png" ::/$f.png; done

if command -v 7z >/dev/null; then
    mkdir -p "$work/7z/pkg/sub"
    printf 'seven zip hello\n' > "$work/7z/pkg/hello.txt"
    seq 1 20000 > "$work/7z/pkg/sub/numbers.txt"
    (cd "$work/7z" && 7z a -m0=LZMA -ms=on ../lz.7z pkg >/dev/null && 7z a -m0=Copy ../copy.7z pkg >/dev/null &&
        7z a -mf=BCJ2 -m0=LZMA ../bcj2.7z pkg >/dev/null)
    for a in lz copy bcj2; do mcopy -i "$work/fat.img" "$work/$a.7z" ::/$a.7z; done
fi

# tar, gzip, xz and lzma archives (the archive module); random data makes xz store chunks uncompressed
if command -v xz >/dev/null; then
    mkdir -p "$work/tar/proj/docs"
    seq -f 'line %g of the notes' 1 400 > "$work/tar/proj/notes.txt"
    echo "hello from tar" > "$work/tar/proj/docs/readme.md"
    head -c 30000 /dev/urandom > "$work/tar/proj/data.bin"
    (cd "$work/tar" && tar --format=gnu -cf ../t.tar proj && tar -czf ../t.tgz proj && tar -cJf ../t.tar.xz proj &&
        xz -k -c proj/notes.txt > ../notes.txt.xz && xz --format=lzma -k -c proj/notes.txt > ../notes.txt.lzma)
    for a in t.tar t.tgz t.tar.xz notes.txt.xz notes.txt.lzma; do mcopy -i "$work/fat.img" "$work/$a" ::/$a; done
    # names that leave the folder the Windows way, or name a drive: only ok\inner.txt comes out (as ok/inner.txt)
    python3 -I - "$work/evil.tar" <<'PY'
import io, sys, tarfile
with tarfile.open(sys.argv[1], "w", format=tarfile.GNU_FORMAT) as t:
    for name in ("..\\..\\evil1.txt", "C:evil2.txt", "ok\\inner.txt", "a\\..\\..\\evil3.txt"):
        data = b"inner ok\n"
        info = tarfile.TarInfo(name)
        info.size = len(data)
        t.addfile(info, io.BytesIO(data))
PY
    mcopy -i "$work/fat.img" "$work/evil.tar" ::/evil.tar
fi

# the assistant's engine: a tiny model with random weights in every quantisation, and what it must compute
# (tests/aimodel.py works it out with numpy)
if python3 -I -c "import numpy" 2>/dev/null && python3 -I tests/aimodel.py "$work" >/dev/null; then
    for m in tiny tiny3 tinyl tinysc tinymc tinyphi tinyg tinyg2 tinyg3; do mcopy -i "$work/fat.img" "$work/$m.gguf" ::/$m.gguf; done
    mcopy -i "$work/fat.img" "$work/whisper.bin" ::/whisper.bin && mcopy -i "$work/fat.img" "$work/speech.wav" ::/speech.wav
    mcopy -i "$work/fat.img" "$work/tts.gguf" ::/tts.gguf && mcopy -i "$work/fat.img" "$work/ttscodec.gguf" ::/ttscodec.gguf
fi

# each case: a command line, then the text expected somewhere in the output
cat > "$work/cases" <<'EOF'
ping -c 1 10.0.2.2 | grep from
64 bytes from 10.0.2.2: icmp_seq=1
dmesg | grep formatted
sfs: formatted data0
echo hello world
hello world
help welcome
languages, region, account, look, desktop, Dock, behaviour
echo one > /home/rw.txt; echo two > /home/rw.txt; versions /home/rw.txt show 1
one
versions /home/rw.txt restore 1; cat /home/rw.txt
/home/rw.txt is back to version 1
timeline today rw.txt | head -n 1
saved   rw.txt  (/home/rw.txt)
config dnd on; config history | head -n 1
dnd: off -> on
config undo; config dnd | head -n 1
dnd = off
rules add open Notepad -- echo rule-fired; rules run open notepad
rule-fired
rules remove 1; rules
no rules; e.g. rules add at 22:00 -- config nightshift on
focus 25 block Paint; focus
Focus: 25 min left, blocked: Paint
focus stop; focus
no focus session; start one with focus 25
echo t > /home/tr.txt; trash /home/tr.txt; ls /home/tr.txt; trash list | grep tr.txt
tr.txt
trash restore tr.txt; cat /home/tr.txt
put back: /home/tr.txt
config trashdays 0; trash clean; config trashdays 30
removed 0 old item(s)
doctext /system/samples/Welcome.pdf | head -n 1
Welcome to SynthOS
doctext -i /system/samples/Presentation.pptx
PowerPoint presentation, 4 pages, 0 pictures
doctext /mnt/hdb/order.pptx | head -n 1
Banana page
doctext -i /mnt/hdb/order.pptx
PowerPoint presentation, 2 pages, 1 pictures
doctext /system/samples/Budget.xlsx | grep Memory
Memory 16 GB 79 2 158
doctext /system/samples/Welcome.docx | grep Obscura
Browse the web with Obscura
cp /system/samples/Presentation.pdf /home/p.pdf; pdfpage /home/p.pdf delete 1; doctext -i /home/p.pdf
PDF document, 3 pages, 0 pictures
doctext /home/p.pdf | head -n 1
Everything is its own
clip image /system/samples/Formats/Gradient.tif; clip info
image 48x32
clip image /system/samples/Formats/Deflate.tif; clip info
image 48x32
clip image /system/samples/Formats/Gradient.tga; clip info
image 48x32
clip image /system/samples/Formats/Gradient.qoi; clip info
image 48x32
clip image /system/samples/Formats/Gradient.pgm; clip info
image 48x32
clip image /system/samples/Formats/Icon.ico; clip info
image 32x21
music /system/samples/Formats/Tone.flac
Tone - Music, playing 0:00 of 0:01
music /system/samples/Formats/Tone.aiff
Tone - Music, playing 0:00 of 0:00
clip image /system/samples/Formats/Gradient.webp && clip info | grep 48x32 && echo lossy webp read
lossy webp read
clip image /system/samples/Formats/Lossless.webp && clip info | grep 48x32 && echo lossless webp read
lossless webp read
music /system/samples/Formats/Tone.mp3
Tone - Music, playing 0:00 of 0:01
music /system/samples/Formats/Tone.ogg
Tone - Music, playing 0:00 of 0:01
avi /system/samples/Sunset.avi
256x160, 60 frames, 10.00 fps, 0:06, Motion JPEG, sound 11025 Hz 8-bit mono
avi /system/samples/Formats/Bars.avi
64x48, 10 frames, 10.00 fps, 0:01, uncompressed, no sound
avi /system/samples/Formats/Tone.flac
not an AVI video
echo the quick marmalade fox > /home/m.txt; mdfind marmal QUICK
/home/m.txt
cp /system/samples/Welcome.docx /home/w.docx; mdfind obscura browse
/home/w.docx
mdfind zzqx marmalade
no file holds zzqx marmalade
rm /home/m.txt; index update
0 read, 1 removed
discover 1
No devices answered in 1 s
session forget; session show
no saved session
config reopen
reopen = on
clip forget; clip set alpha one; clip set beta two; clip set alpha one; clip history
2  beta two
clip forget; clip set first; clip set second; clip pick 2; clip
first
imginfo /system/wallpapers/Dunes.jpg
1920x1200, 1 frame, average #8f6262
imginfo /system/wallpapers/Glacier.jpg
1920x1200, 1 frame, average #788aa0
imginfo -s 140x88 /system/wallpapers/Glacier.jpg /system/wallpapers/Dunes.jpg
Glacier.jpg: 240x150, 1 frame, average #788aa0
imginfo -s 300x88 /system/wallpapers/Dunes.jpg
Dunes.jpg: 1920x1200
echo "a  b" 'c $USER' $USER
a  b c $USER root
calc (2 + 3) * 7
35
let x = 6 * 7; echo x=$x
x=42
for i in 1 2 3; echo item$i; end
item3
if test 5 -gt 3; echo bigger; else echo smaller; end
bigger
func twice; echo $1$1; end; twice ab
abab
echo $(echo nested) works
nested works
seq 1 5 | sort -r | head -n 1
5
printf "%05d|%s\n" 42 ok
00042|ok
mkdir -p /tmp/t/a; touch /tmp/t/a/f.txt; ls /tmp/t/a
f.txt
echo data > /tmp/t/x.txt; cat /tmp/t/x.txt
data
echo more >> /tmp/t/x.txt; wc -l /tmp/t/x.txt
2
cp /tmp/t/x.txt /tmp/t/y.txt; mv /tmp/t/y.txt /tmp/t/z.txt; ls /tmp/t
z.txt
grep -c data /tmp/t/x.txt
1
cd /tmp/t; echo *.txt
x.txt z.txt
cd /tmp; rm -r /tmp/t; test -d /tmp/t || echo removed
removed
nosuchcommand
command not found
alias say='echo said:'; say hi
said: hi
hello
Hello from SynthOS!
fib 10
0 1 1 2 3 5 8 13 21 34
args a b
2: b
primes 1000
168 primes up to 1000
asm /home/src/hello.sasm -o /tmp/h.sx
assembled /tmp/h.sx
/tmp/h.sx
Hello from SynthOS!
dis /bin/hello.sx | grep -c sys
5
hello.com
Hello from MS-DOS land
files.com
read back: file I/O through INT 21h works
mzhello.exe; echo status=$?
status=7
files.com > /tmp/dos.txt; cat /tmp/dos.txt
DOS version reported: 5.0
theme matrix; theme current
matrix
config prompt minimal; config prompt
%{prompt.symbol}
config animations off; config animations
off
config w32headless on; config w32headless; config w32headless off
on
config animations on; wmbench
desktop is not running
wmstat 1
desktop is not running
windows pin 1
desktop is not running
desktops add
desktop is not running
sound
no sound device found
recovery
Start counter: none (BIOS start)
config bootdefault | grep =
bootdefault = synthos
config bootmenu | grep =
bootmenu = auto
config boottimeout 99
invalid value
bootmenu | head -n 1
Shows: when other systems are found, waits 3 s, starts synthos by itself
install hdb --menu sometimes --yes
--menu takes auto, always or never
secureboot
device key: none (release keys are used)
recovery safe
this start did not come from the UEFI loader
faulttest; echo still running
contained: CPU exception 14, the system goes on
faulttest hang; echo still running
contained: the stuck app was stopped after 6 s
parcheck
parallel work: ok on 1 processor
widgets add clock; widgets add tasks; config widgets
clock,tasks
head -n 1 ~/.widgets
mist clock 4x2 rounded clear -1 -1
config widgets all; widgets list | grep -c desktop
12
widgets add clock; widgets list | grep clock
2 on the desktop
config widgets analog,worldclock,photo,notes,system,apps; config widgets
analog,worldclock,photo,notes,system,apps
grep worldclock ~/.widgets
mist worldclock 2x2 rounded glass -1 -1 Tokyo|540
widgets add moon
no widget called moon
config widgets clock,weather,music; config widgets
clock,weather,music
config dockapps
Launchpad|Files|Chromium|Terminal
config clock24 off; config clockseconds on; config clockdate off; config clock24; config clock24 on
clock24 = off
config clockseconds; config clockseconds off
clockseconds = on
config timezone +03:00; config timezone; config timezone UTC
timezone = +03:00
config timezone -05:30; config timezone; config timezone 0
timezone = -05:30
config timezone +15:00
timezone: invalid value '+15:00'
a=$(date); config timezone +12:00; b=$(date); config timezone UTC; test "$a" != "$b" && echo zone-applied
zone-applied
config dnd on; config dnd; config dnd off
dnd = on
config desktopdrives off; config desktopdisk off; config desktopdrives; config desktopdisk on; config desktopdrives on
desktopdrives = off
config minbutton
minbutton = on
config magnify
magnify = off
config glasseffect prism; config glasseffect
glasseffect = prism
config glasseffect fog
glasseffect: invalid value 'fog'
config glassedge 80; config glassfrost 20; config glassedge
glassedge = 80
config glasseffect regular; config glassedge 50; config glassfrost 50; config glassfrost
glassfrost = 50
appstate demo sidebar on; appstate demo sidebar off; appstate demo sidebar
off
appstate demo nothing
demo.nothing is not set
appstate | grep -c demo.sidebar
1
config autoupdate off; config autoupdate on; config autoupdate
autoupdate = on
update verify /mnt/hdb/page.html
update: not a SynthOS update
config browser chrome; config browser; config browser chromium
browser = chrome
config dockdots off; config dockbounce off; config dockdots; config dockdots on
dockdots = off
config dockbounce; config dockbounce on
dockbounce = off
config doubleclick 600; config doubleclick; config doubleclick 400
doubleclick = 600
config scrollspeed 3; config scrollspeed; config scrollspeed 1
scrollspeed = 3
config mouseprimary right; config mouseprimary; config mouseprimary left
mouseprimary = right
config keydelay 250; config keyrate 20; config keyrate; config keydelay 500
keyrate = 20
config volume 40; config mute on; config volume; config mute
volume = 40
config mute; config mute off; config volume 100
mute = on
config micinput; config micinput usb; config micinput; config micinput builtin; config micinput
micinput = auto
config micinput usb; config micinput | tr a-z A-Z; config micinput auto
MICINPUT = USB
config micinput loud
invalid value 'loud' (expected auto|builtin|usb)
config brightness 60; config nightshift auto; config nightwarmth 80; config brightness; config nightshift
brightness = 60
config nightshift; config nightshift off; config brightness 100; config nightwarmth 50; config brightness
brightness = 100
config brightness 5
brightness: invalid value '5'
config menuextras sound,display,focus; config menuextras; config menuextras network,sound,search
menuextras = sound,display,focus
config menuextras wifi
menuextras: invalid value 'wifi'
config ccitems lock:2x1,sound:2x1,media; config ccitems; config ccitems default
ccitems = lock:2x1,sound:2x1,media:4x1
config ccitems sound:3x3
ccitems: invalid value 'sound:3x3'
config ccitems sound,sound
ccitems: invalid value 'sound,sound'
config glassstrength 25; config glassstrength; config glassstrength 70
glassstrength = 25
config snap off; config snap; config snap on
snap = off
config animspeed 140; config animspeed; config animspeed 100
animspeed = 140
config animspeed 5
animspeed: invalid value '5'
config dockpreviews off; config dockpreviews; config dockpreviews on
dockpreviews = off
config cornertr mission; config cornerbl lock; config cornertr; config cornertr off; config cornerbl off
cornertr = mission
config cornerbr nothing
cornerbr: invalid value 'nothing'
config shotfolder pictures; config shotdelay 5; config shotthumb off; config shotdelay; config shotdelay 0
shotdelay = 5
config shotfolder; config shotfolder desktop; config shotthumb on
shotfolder = pictures
config network off; ping -c 1 10.0.2.2 | grep -c "bytes from"; config network
network = off
config network on; sleep 1; ping -c 1 10.0.2.2 | grep from
64 bytes from 10.0.2.2
topng /system/samples/Formats/Photo.jpg /tmp/mist.png; imginfo /tmp/mist.png
320x200, 1 frame, average #788aa0
topng /system/samples/Formats/Photo.jpg /tmp/dune.png | grep -c bytes; imginfo /tmp/dune.png; rm /tmp/dune.png /tmp/mist.png
320x200, 1 frame, average #788aa0
topng /mnt/hdb/flat.bmp /tmp/flat.png | grep -v bytes; imginfo /tmp/flat.png; rm /tmp/flat.png
12x1, 1 frame, average #ffffff
screenshot
screenshot: the desktop is not running
screenrec start
screenrec: the desktop is not running
screenrec
not recording
cp /apps/wintest.exe /tmp/vc_redist.x64.exe; /tmp/vc_redist.x64.exe
the Visual C++ runtime is built into SynthOS, nothing to install
rules add at 09:30 mon,fri -- echo weekly-fired; rules add every 15 -- echo interval-fired; rules run at 09:30 5; rules run at 09:45 2; rules remove 2; rules remove 1
weekly-fired
rules add at 09:30 mon -- echo not-today; rules run at 09:30 2; rules remove 1
no rule fits
rules add every 15 -- echo interval-fired; rules run at 10:45 1; rules remove 1
interval-fired
lsdev
Host bridge
format nosuch fat32 --yes
format: no device nosuch
format hda fat32
everything on hda is lost; add --yes to go on
config rotation 90,180; config uiscale auto,2; config rotation; config uiscale; config rotation 0; config uiscale auto
auto,2
config rotation 45
config: rotation: invalid value '45'
mkdir -p /home/apps/kept; restore point base; mkdir -p /home/apps/later; restore to 1; ls /home/apps
back to "base": 1 apps removed, 0 to install again
restore list
Before going back to "base"
clip set hello clipboard; clip; clip info
text 15 bytes
clip; clip set two; clip
hello clipboard
clip image /system/samples/Formats/Photo.jpg; clip info; clip save /tmp/clip.png; imginfo /tmp/clip.png; rm /tmp/clip.png
320x200, 1 frame, average #788aa0
clip info
image 320x200
config termstatus off; config termstatus
termstatus = off
config dockapps 'Files|/home/notes.txt|Terminal'; grep mist ~/.dock
mist Files|/home/notes.txt|Terminal
config dockapps default; config dockapps
Launchpad|Files|Chromium|Terminal
config chromeauto off; config chromeauto; config chromeauto on
off
config dockstyle side; config statusbar menubar; head -n 1 ~/.looks
mist dock=side status=menubar
config dockstyle corner; config statusbar pill; config dockstyle
corner
config dockmode autohide; config dockhide
on
config dockmode off; config dockmode
off
config dockmode show; config dockmode; config dockhide
show
config docksleep 5; config docksleep; config docksleep 0
docksleep = 5
config dockhalo off; config dockhalo; config dockhalo on
dockhalo = off
config dockfx vivid; config dockfx; config dockfx normal
dockfx = vivid
config statusbar islands; config statusbar; config statusbar menubar
statusbar = islands
config appearance schedule; config appearance; config appearance auto
appearance = schedule
config colorfilter invert; config colorfilter; config colorfilter none
colorfilter = invert
config shortcuts windows; config shortcuts; config shortcuts both
shortcuts = windows
config filesmode windows; config filesmode; config filesmode synthos
filesmode = windows
config wallpaper saturn; config wallpaper; config wallpaper auto
wallpaper = saturn
config look; config wallpaper
mist
which ls hello
hello: /bin/hello.sx
formats | grep -c DOS
2
true && echo chain-ok
chain-ok
false || echo fallback-ok
fallback-ok
! false && echo negate-ok
negate-ok
echo /home/src/*.inc
/home/src/synth.inc
countdown 1
Lift off!
mem
Memory
date | wc -w
5
echo a:b:c:d | cut -d : -f 2,4
b:d
echo hello | tr a-z A-Z
HELLO
cal 2 2024 | tail -n 1
 25 26 27 28 29
whoami
root
winpath 'C:\Windows\System32\kernel32.dll' 'C:\Program Files\App' 'c:\users\bob\Desktop'
/system/win32/kernel32.dll
winpath /home/a.txt /tmp /apps/x
C:\Users\root\a.txt
winpath 'C:\HOME\SRC\HELLO.SASM'
/home/src/hello.sasm
shortcut /apps/wintest.exe 'Win Test' info; shortcut -l '/home/Desktop/Win Test.lnk' | grep target
target: C:\apps\wintest.exe
shortcut -l '/home/Desktop/Win Test.lnk' | grep arguments
arguments: info
winhello one 7; echo win=$?
win=0
winhello 9 > /tmp/w.txt; echo st=$?; grep -c arg /tmp/w.txt
st=9
winhello x | grep pi=
pi=3.14159 e=2.71828 big=1.234568e+04
winfiles | grep cwd=
cwd=C:\Temp\wtest files=3
winfiles | grep "file dialog"
file dialog hr=0 options=20 item=C:\Temp\wtest
winfiles | grep "open dialog"
open dialog without desktop=0
winfiles | grep stream
stream write=1 read=0
winfiles | grep "file operation"
file operation hr=0 aborted=0 moved=1 left=0
wincpp | grep caught
caught: boom
wincpp | grep area | head -n 1
square area 9.00
echo 2 3.5 0 | wincalc | grep count
count=2 sum=5.50 mean=2.750
wincalc < /dev/null | grep sscanf
sscanf: 12 30 name
windll | head -n 1
hello from greet.dll, 2+3=5, counter=42
wintest crash; echo crash=$?
crash=5
wintest dxgi
dxgi made=1 vendor=1414 device=8c software=1 more=1 outputs=1 umd=1 Microsoft Basic Render Driver
wintest raise | grep filter
filter saw 0xe0001234
wintest system | grep -c Windows
2
wintest | grep build
Windows 10.0 build 19045
wintest compat | grep logfontw
logfontw=92 face=ok ncm=ok
wintest compat | grep lstrcmpW
lstrcmpW null=1,1,1
wintest compat | grep section
section read-only=ok write-dup=denied write-view=denied
wintest clipboard | grep text=
clipboard text=clip text formats=2
wintest clipboard | grep image=
clipboard image=2x2 first=ff0000 text=0
wintest registry | grep create
reg create=0 disp=1
wintest registry | grep ansi
reg ansi=wide size=5 type=1
wintest registry | grep dword
reg dword=42 expand=C:\Windows\x
wintest registry | grep enum
reg enum=Sub more=259 values=3
wintest registry | grep classes
reg classes=SynthTest.File
wintest shell | grep find
find name=Program Files
wintest shell | grep ini
ini default=1
wintest shell | grep version
version win10=1 win11=0
wintest shell | grep assoc
assoc exe=C:\apps\wintest.exe
wintest shell | grep shellexec
shellexec ok=1 process=1 code=7
wintest extra | grep shlwapi-a
shlwapi-a name=wintest.exe ext=.exe rel=1 unc=1 root=C:\
wintest extra | grep rebar
rebar bands=1 height=28 window=28 child=rebar
wintest extra | grep placement
placement size=200x150 visible=0
wintest extra | grep comboex
comboex count=2 item=beta data=9 text=C:\x short=1
wintest extra | grep menuex
menuex top=1 id=100 label=Open
wintest extra | grep compact
compact=C:\...\file.txt size=1.50 KB hls=0,120,240 back=0000ff
wintest extra | grep bessel
bessel j0=0.7652 j1=0.4401 y0=0.0883 jn=0.1149
wintest extra | grep apc
apc before=0 after=5 wait=c0
wintest extra | grep readfileex
readfileex ok=1 bytes=64 wait=c0 mz=1
wincxxeh
cxx 43242 destroyed 5
wintest props | grep propstore
propstore hr=0 count=1 same=1
wintest props | grep clsid
clsid hr=0 vt=72 same=1
wintest props | grep flip
flip lines=2 top=112233 bottom=445566
wintest props | grep stockicon
stockicon hr=0 icon=1 path=1
wintest crypto | grep sha256
sha256 ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
wintest crypto | grep hmac
hmac-sha1 de7c9b85b8b78aa6bc8a7a36f70a90701c9db4d9
wintest crypto | grep aes
aes enc=0 32 dec=0 27 same=1
wintest crypto | grep md5
md5 900150983cd24fb0d6963f7d28e17f72
wintest crypto | grep base64
base64 ok=1 'hello world'
wintest crypto | grep username
username ok=1 slash=1
msiexec /i C:/apps/synthtest.msi /qn | grep Installed
Installed 3 files, 1 shortcuts and 3 registry values.
msiexec /i C:/apps/synthtest.msi /qn > /dev/null; echo rc=$?
rc=0
cat 'C:/Program Files/SynthTest/data.txt' | wc -c
7800
reg query HKLM/Software/SynthCo/SynthTest /v Level
    Level    REG_DWORD    0x7
reg query HKLM/Software/SynthCo/SynthTest /v Install
    Install    REG_SZ    C:\Program Files\SynthTest
shortcut -l 'C:/ProgramData/Microsoft/Windows/Start Menu/Programs/Synth Test/Synth Test.lnk' | grep target
target: C:\Program Files\SynthTest\readme.txt
reg query HKLM/SOFTWARE/Microsoft/Windows/CurrentVersion/Uninstall/{B64FA32C-49B5-417C-9420-B141332C48FE} /v DisplayName
    DisplayName    REG_SZ    Synth Test App
msiexec /x {B64FA32C-49B5-417C-9420-B141332C48FE} | grep Removed
Removed 3 files, 1 shortcuts and 3 registry values.
cat 'C:/Program Files/SynthTest/data.txt' 2>/dev/null; echo gone=$?
gone=1
reg query HKLM/Software/SynthCo/SynthTest /v Level 2>/dev/null; echo regone=$?
regone=-1
start C:/apps/synthtest.msi | grep Installed
Installed 3 files, 1 shortcuts and 3 registry values.
msiexec /x C:/apps/synthtest.msi | grep Removed
Removed 3 files, 1 shortcuts and 3 registry values.
msiexec /i C:/apps/synthca.msi /qn | grep opened
opened hi
msiexec /i C:/apps/synthca.msi /qn | grep Ran
Ran 4 custom actions, skipped 1.
cat 'C:/Program Files/SynthCA Moved/readme.txt' | wc -c; reg query HKLM/Software/SynthCo/SynthCA /v Greeting
hi Synth CA
msiexec /x {6A0C1E52-7D11-4B8E-9C2A-5B1D3E4F6A70} | grep Removed
Removed 1 files, 0 shortcuts and 1 registry values.
msiexec /i C:/apps/synthfail.msi /qn | grep opened
opened undo
msiexec /i C:/apps/synthfail.msi /qn > /dev/null; echo rc=$?; ls 'C:/Program Files/SynthFail' 2>/dev/null | wc -l
rc=1603
wintest registry | grep delete
reg delete=5 tree=0 gone=2
reg add HKCU/Software/Test /v Count /t REG_DWORD /d 42 > /dev/null; reg query HKCU/Software/Test /v Count
    Count    REG_DWORD    0x2a
reg query 'HKLM/SOFTWARE/Microsoft/Windows NT/CurrentVersion' /v CurrentBuild
    CurrentBuild    REG_SZ    19045
wintest gecko | grep snwprintf
snwprintf exact=4 over=-1
wintest gecko | grep cpusets
cpusets len=32 first=0 got=1 size=32
wintest gecko | grep view
view taken=refused err=487 free=same
wintest gecko | grep object
object status=0 type=Event
wintest gecko | grep basic
object basic=0 readonly=yes
wintest gecko | grep owner
owner ok=1 valid=1
wintest gecko | grep reserved
dll over reserved=no
wintest compat | grep power
power=ok oleacc=ok
wintest compat | grep mapped
mapped view=bbaa
wintest compat | grep image
image code=20 data=8 protected=2
wintest compat | grep object
object type=Section self=handle
wintest compat | grep reparent
reparent loop=refused move=ok children=2
wintest compat | grep gdi
gdi region=2 box=0,0,20,20 and=5,5,10,10 dc=ok world=identity current=ok blend=ok 80007f
wintest compat | grep certs
certs roots=many disallowed=0 collection=live sha1=found usage=any
wintest compat | grep registered
registered wait=ok hits=1 timeouts=ok unregister=ok
wintest shortcut | grep shortcut
shortcut saved=ok path=C:\Windows\notepad.exe args=--flag "a b"
wintest shortcut | grep misc
misc muldiv=11,-11 vartime=46311 2026-10-16 12:00 url=ok:dl.google.com:8443/chrome/install
wintest font | grep collection
collection hr=0 families=1 found=yes glyph=1
wintest font | grep bounds
glyph bounds=2,-14,13,1 center=255 outside=0
winipc | tail -n 1
sent ok, reply: child got 'hello', child exit 0
winevt | grep -c "ok,"
4
winipc2
duplicate ok/ok, child a exit 0, child b exit 0
wininst | grep ini
ini name=Valve count=42 keys=Name,Count/11 other=gone
wininst | grep "named first"
named first=0 second=183 same=1 wait=0 missing=0/2 wrong=0
wininst | grep search
search found=1 part=setup.ini system=1 none=0
wininst | grep fileop
fileop copy=0 copied=1 delete=0 gone=1 reboot-delete=1
wininst | grep poll
poll child exit=7 done=1
wininst | grep enumdelete
enumdelete seen=12 removed=1
for i in 1 2 3 4 5 6 7 8; wininst | grep -c i >> /tmp/wi.txt; end; grep -c 7 /tmp/wi.txt; rm /tmp/wi.txt
8
wininst | grep wow
wow64=1 native=9 machine=14c host=8664 env=AMD64 copyex=1/0
config w32wow64 off; wininst | grep wow; config w32wow64 on
wow64=0 native=0 machine=0 host=14c env= copyex=1/0
wintest chain | grep root
root chain elements=1 errors=0 policy=0
wintest chain | grep self
self chain elements=1 errors=20 policy=800b0109
wintest chain | grep junk
junk context=0 info=1
echo long > /home/a123456789b123456789c123456789d123456789e123456789f123456789g123456789h123456789.txt && cat /home/a123456789b123456789c123456789d123456789e123456789f123456789g123456789h123456789.txt
long
mv /home/a123456789b123456789c123456789d123456789e123456789f123456789g123456789h123456789.txt /home/a123456789b123456789c123456789d123456789e123456789f123456789g123456789h123456789-moved.txt && ls /home | grep moved
a123456789b123456789c123456789d123456789e123456789f123456789g123456789h123456789-moved.txt
mkdir -p /home/etc && echo '10.1.2.3 example.test # test' > /home/etc/hosts && host example.test
example.test has address 10.1.2.3
ls C:/Windows/System32 | grep -c dll
kernel32.dll
cd 'C:\Program Files'; pwd; cd
/apps
launch | grep Monitor
Memory, storage, windows and kernel log
appbench Photos
appbench: the desktop is not running
launch paint
the desktop is not running
desktop
no graphics mode available
displays
no displays (text console only)
useradd -p secret bob Bob Builder
user bob created, home /home/bob
users | grep Builder
Bob Builder
su bob; echo I am $USER in $PWD; su
I am bob in /home/bob
su bob; echo no > /etc/bob.txt; su
permission denied
su bob; cat /home/.users; su
permission denied
su bob; echo mine > ~/note.txt; cat ~/note.txt /system/etc/hosts 2>/dev/null | head -n 1; su
mine
su bob; acl allow bob write /etc; su
only an administrator can change file access
useradd -a -p bosspw boss > /dev/null; su bob; echo wrong | sudo -S mkdir /etc/bobdir; su
the password for boss is not right
su bob; echo bosspw | sudo -S mkdir /etc/bobdir; ls -d /etc/bobdir; su
/etc/bobdir
acl allow bob write /etc/bobdir; acl check bob /etc/bobdir/x
bob: read and write
acl check bob /home/.users; acl check bob /system
bob: no access
acl check bob /system; acl deny everyone read /tmp/secret; acl check bob /tmp/secret/a
bob: no access
acl check bob /system/etc
bob: read only
su bob; echo shared > /etc/bobdir/s.txt; cat /etc/bobdir/s.txt; su
shared
acl remove 2; acl remove 1; acl; rm -r /etc/bobdir; userdel boss
no rules: the defaults apply
passwd -p topsecret bob
password for bob updated
userdel bob
user bob deleted
winmem
blocks, verified
mem | grep Paging
Paging  PAE
winthread | head -n 1
threads done: total=20000 counter=20000 code=5000
winthread | grep preemption
preemption: ok
winthread | grep -c ok
2
winthread | grep tls
tls: 1234 5678 errors=77,0 depth=2 free=1 tid=1
winthread | grep crt
crt: aabcdexx 8 1 1 0
winthread | grep semaphore
semaphore: got=3 waiter=7
winthread | grep condition
condition variable: consumed=5
winthread | grep fibers
fibers: steps=6 back=1
wingdi | head -n 2 | tail -n 1
red rect=100
wingdi | grep ellipse
ellipse round
wingdi | grep line=
line=64
wingdi | grep dib
dib pixel=ff0000
wingdi | grep section
section dib=123456
config logserial on; config logserial; config logserial off
on
spell "The quick brown fox jumps over the lazy dog's back, doesn't it?"
all spelled right
spell 'Teh speling is wierd' | tr a-z A-Z
SPELING: SPELLING, SPIELING
spell recieve occured adress | tr a-z A-Z
OCCURED: OCCURRED
spell "NASA, Paris, colour and color: naïve test123 foo_bar"
all spelled right
spell Synthos; spell add Synthos; spell Synthos | tr a-z A-Z
ALL SPELLED RIGHT
echo ocr-right-$(ocr --test "Read me: 42 cats, (quick) brown-fox!" | grep -c "read right")
ocr-right-12
config stickykeys on; config stickykeys; config stickykeys off
stickykeys = on
speak --sounds Close button
K L OW Z | B AH T AX N
config zoom 300; config zoom; config zoom off
zoom = 300
config highcontrast on; config highcontrast; config highcontrast off
highcontrast = on
w32ps
no Windows programs are running
winhello one 7 > /tmp/w.txt; schedstat | grep -c "switches.*waits"
1
config w32precise | head -n 1
w32precise = on
prof start; calc 6 * 7; prof stop | grep -c "prof: .* samples"
1
prof -s calc 111 * 3 | grep -x 333
333
config w32errors on; config w32errors | head -n 1
w32errors = on
config w32errors off; config w32trace | head -n 1
w32trace = off
wingdi | grep extent
text extent ok, ink ok
wingdi | grep glyph
glyph ok, outline metrics ok
wingdi | grep "display mode"
display mode ok
wingdi | grep uniscribe
uniscribe items=1 glyphs=11 pending=1 width ok break=2
wingdi | grep blit
blit red=100
wingdi | grep stretch
stretch red=25
wingdi | grep bpp
bitmap 64x64 32bpp
winwindow
needs the SynthOS desktop
winmenu | grep "menu count"
menu count=5 item=Print id=40 state=3 cch=5
winmenu | grep "menu string"
menu string=Close all id1=16 sub=-1
winmenu | grep radio
menu radio=010
winmenu | grep "menu default"
menu default=-1 submenu=1 left=3 gone=1
winmenu | grep point
point child=1 outside=1 empty=1 hidden=1/1
winmenu | grep queue
queue before=0 after=8 got=1 pos=1
menu64 | grep -c "=1"
4
wintime | grep periodic
mmtimer periodic=1 user=1 id=1 stopped=1
wintime | grep event
mmtimer event=1 delay=1 kill=0 bad=11
time64 | grep -c "=1 "
2
sys64 | grep cpuinfo
cpuinfo first=0 err=122 ok=1 stride=0 cores=1 caches=4 l2=256k
sys64 | grep uilang
uilang thread=409 class=1 proc=1 name=1
sys64 | grep dcwindow
dcwindow screen=1 memory=0
sys64 | grep dxgi
dxgi made=1 vendor=1414 device=8c software=1 more=1 outputs=1 umd=1 Microsoft Basic Render Driver
tpio64 | grep "tpio read"
tpio read 1 0 wait 0 calls 1 result 0 bytes 13 data pool io works
tpio64 | grep "tpio bind"
tpio bind 1 wait 0 result 0 bytes 6 data thread
pty64
pty made 0 1 resize 0 output [child got hello]
k32more64 | grep binary
k32more binary 1 6 numa 1 1 1 1 group 0 node 0 large 1
k32more64 | grep duration
k32more duration 9 01:02:05
sys64 | grep codehook
codehook protect=1 old=20 rwx=40 result=40
sys64 | grep sandbox
sandbox token=1 dup=1 restricted=1 set=1 thread=1 pe=8664 status=0 size=48 peb=1 pid=1 handles=1
config w32headless on; sys64 | grep tabs | cut -d " " -f 2-; config w32headless off
del=1 count=2 text=Three param=33 page=1 click=0 notify=1
config w32headless on; proc64; config w32headless off
proc64 create=1 custom=1 r=42 enum=1 timer=1
winshell2 | grep volume
volume ok=1 prefix=1 same=1 next=0/18 paths=1 C:\ need=5
winshell2 | grep dosdevice
dosdevice \Device\HarddiskVolume1 n=25 list=C: bad=0
winshell2 | grep "fileinfo r"
fileinfo r=1 name=Windows type=File folder folder=1
winshell2 | grep "fileinfo type"
fileinfo type=TXT File icon=1 exe=PE missing=0
config w32headless on; winshell2 | grep sysmenu; config w32headless off
sysmenu count=7 close=&Close same=1 reverted=7
config w32headless on; winshell2 | grep track; config w32headless off
track ok=1 leave=1 hover=1 query=0
config w32headless on; winctl | grep listbox; config w32headless off
listbox count=3 first=apple find=2 cur=2 data=77 len=4
config w32headless on; winctl | grep ownerdraw; config w32headless off
ownerdraw measured=2 data=5678 top=22 bottom=44
config w32headless on; winctl | grep combo; config w32headless off
combo count=2 cur=1 text=green shown=green short=1
config w32headless on; winctl | grep richedit | cut -d " " -f 1-4,6-8; config w32headless off
richedit chars=25 text=Hello bold||Café end euro=1 lines=2
config w32headless on; winctl | grep subclass; config w32headless off
subclass calls=1 notify=1
config w32headless on; winctl | grep tabs; config w32headless off
tabs del=1 count=2 text=Three param=33 page=1 click=0 notify=1
config w32headless on; winctl | grep listview; config w32headless off
listview count=3 first=gamma sub=a1.1 find=1 sel=2 changed=1 virtual=500 text=a420.1
config w32headless on; winctl | grep treeview; config w32headless off
treeview first=Email sel=1 down=3 notify=3 expanding=1 deleted=3 count=1
config w32headless on; winctl | grep mdi; config w32headless off
mdi hook=3 active=1 next=1 left=1 id=101 fill=1 activations=4 top=1
config w32headless on; winctl | grep rebar; config w32headless off
rebar width=1 height=1 mixed=1
config w32headless on; winctl | grep header; config w32headless off
header count=3 first=Entry width=80 extra=data
config w32headless on; winctl | grep dlgclass; config w32headless off
dlgclass init=1 list=ListBox count=1
config w32headless on; winctl | grep richfind; config w32headless off
richfind at=6 found=7 end=11 name=<Host> text=Name:|SYNTH|end fits=1 tall=1 tabs=1 tips=1
config w32headless on; winctl | grep wallpaper; config w32headless off
wallpaper set=1 now=C:\pic.bmp
config w32headless on; winctl | grep "icon clear"; config w32headless off
icon clear=0000ff solid=ff0000 info=1 size=4x4 list=ff0000/0000ff mask=ffffff/000000
config w32headless on; winctl | grep buttons; config w32headless off
buttons owner=1 image=1
config w32headless on; winctl | grep datetime; config w32headless off
datetime set=1 got=0 2025-02-28 dow=5 notify=2025 none=1
winctl | grep "shlwapi wild"
shlwapi wild=4 sep=8 url=1 file=0 path=C:\a b\c.txt hr=0 text=1
winctl | grep "menu text"
menu text=&File  sub=1 count=1
winctl | grep msvcp60
msvcp60 text=>hello world len=12 find=7 eq=1
winctl | grep shlwapi2
shlwapi2 rel=..\c\d.txt 1 esc=http://x/a%20b% un=http://x/a b% common=C:\a\b/6 trim=[trim me] times=1
config w32headless on; winctl | grep toolbar; config w32headless off
toolbar count=3 cmd=102 checked=1 status=3 files parts=2 strip=1
config w32headless on; winctl | grep findtext; config w32headless off
findtext shown=needle next=1 case=1 text=hay term=1 gone=1
config w32headless on; winctl | grep dialogs; config w32headless off
dialogs color=1 rgb=10,20,30 sheet=1 inits=1 applies=1
wincompat exports
exports walk=1 match=1 ntdll=1
wincompat processes
processes system=1 self=1 enum=1
wincompat timerqueue
timerqueue made=1 repeats=1 stopped=1
wincompat actctx
actctx query=1 context=1 activate=1
wincompat tables
tables size=122 tcp=0 udp=0
wincompat odbc
odbc connect=-1 state=IM002
wincompat scm
scm open=1 service=0 err=1060 listed=1 count=0
wincompat mbs
mbs CurrPorts cmp=0
config w32headless on; wincompat gdiplus; config w32headless off
gdiplus ok=1 inside=ff336699 outside=00000000
winctl | grep floodfill
floodfill ok=1 inside=0000ff outside=ffffff
winctl | grep palette
palette entries=4 green=255 nearest=2 count=4
winctl | grep dibsection
dibsection size=84 bits=1 bpp=24 pitch=16 height=3 ddb=24
winctl | grep atom
atom high=1 same=1 name=SynthAtom num=42
winctl | grep profile
profile value=Value9 int=17
winctl | grep profstruct
profstruct ok=1 same=1 short=0 text=78563412070000001B var=0/8002000a/4000000000/-16
store info weather
Weather 1.0 by SynthOS (Utilities, get)
store get clock; modules | grep clock
clock        Clock                shown
store info clock
Clock 1.0 by SynthOS (Utilities, installed)
store remove clock; modules | grep clock
clock        Clock                hidden
modules load nothere
modules: nothere: no such file or directory
modules | grep -E "^(console|sysinfo|netutil|diskutil) " | grep -c shown
4
grep -c "Open Font License" /system/LICENSES.txt
2
winctl | grep safearray
safearray dims=2 ub1=2 ub2=4 value=99
winctl | grep imagelist
imagelist first=0 count=2 size=16x16
windialog | head -n 1
strings: Greeter / Hello from a string table
windialog | grep resource
dialog resource: found
windialog | tail -n 1
dialog needs the SynthOS desktop
winsock | head -n 1
winsock 2.2 SynthOS sockets
winsock | grep tcp
tcp: echo: ping
winsock | grep udp
udp: datagram from 127.0.0.1
winsock | grep getaddrinfo
getaddrinfo: 127.0.0.1 port 80
winsock | grep refused
refused: pending=1 ready=1 error=10061
ifconfig | grep inet
inet 10.0.2.15 netmask 255.255.255.0 gateway 10.0.2.2
ping -c 1 10.0.2.2 | grep from
64 bytes from 10.0.2.2: icmp_seq=1
ping -c 1 localhost | grep loss
1 packets sent, 1 received
ifconfig eth0 | grep -c inet6
2
ping -c 1 fec0::2 | grep from
64 bytes from fec0::2: icmp_seq=1
ifconfig eth1 | grep 2001
inet6 2001:db8:1:0:5054:ff:fe12:3457/64 router fe80::1 dns 2001:db8:1::53
ping -c 1 2001:db8:1::1 | grep from
64 bytes from 2001:db8:1::1: icmp_seq=1 ttl=64
wget -O - http://[2001:db8:1::1]/hi.txt
hello over ipv6
config dnsserver 2001:db8:1::53; nslookup six.test; config dnsserver auto
six.test has IPv6 address 2001:db8:1::1
config dnsserver 2001:db8:1::53; wget -O - http://six.test/x | tail -n 1; config dnsserver auto; config dnsserver
dnsserver = auto
dhcpv6 | grep "eth1: the router"
eth1: the router hands out addresses by DHCPv6 (M)
dhcpv6 ask | grep "address 2001"
address 2001:db8:1::100, valid 7200 s
dhcpv6 | grep -c "search domains test.lan"
1
dhcpv6 | grep "DNS server fec0"
DNS server fec0::3
config ipv6 off; ping -c 1 fec0::2 | grep -c from; config ipv6 on
0
vpn import /mnt/hdb/test-vpn.conf; vpn list
test-vpn
vpn up test-vpn | head -n 1
VPN test-vpn: connected
ping -c 1 10.99.0.1 | grep from
64 bytes from 10.99.0.1: icmp_seq=1
wget -O - http://10.99.0.1/hi.txt
hello through the tunnel
nslookup vpn.test
vpn.test has address 10.99.0.1
ping -c 1 fd00:99::1 | grep from
64 bytes from fd00:99::1: icmp_seq=1
wget -O - http://[fd00:99::1]/six.txt
hello through the tunnel
vpn status | grep -c fd00:99::2
1
vpn status | grep -c handshake; ping -c 1 10.0.2.2 | grep -c from
1
vpn down; ping -c 1 10.99.0.1 | grep -c from; nslookup vpn.test | grep -c 10.99
0
config vpn test-vpn; echo via-setting $(ping -c 1 10.99.0.1 | grep -c from)
via-setting 1
config vpn off; config vpn
vpn = off
vpn key | grep -c Key
2
echo nope > /tmp/bad.conf; vpn import /tmp/bad.conf
vpn: no valid PrivateKey in [Interface]
lsusb
QEMU USB Keyboard
hello64 a b | grep longjmp
longjmp returned 42
hello64 | grep 'pointer size'
pointer size 8, long long 123456789012345, hex fedcba9876
hello64 | grep threads
threads 2000, tls 5 6 7
hello64 | grep sockets
sockets: SynthOS sockets 127.0.0.1 port 80, select 1 set 1
hello64 | grep 'window class'
window class: proc same, extra 16
hello64 | grep 'raw input'
raw input: registered 1, sent 2, messages 2, moved 7 -3, button 1, buffer 1 up 1
hello64u a | grep math
math 1.4142 0.8415 3.162e+20
hello64u a | grep sockets
sockets: SynthOS sockets 127.0.0.1 port 80, select 1 set 1
hello64 > /tmp/h64.txt; echo rc64=$?; grep -c . /tmp/h64.txt
rc64=7
hello64 | grep math; winhello after64 | grep 'arg 1'
arg 1: after64
echo one > /tmp/talk.txt; echo two >> /tmp/talk.txt; talk -t 2 /tmp/talk.txt hello64 echo | grep -c echo
2
talk -t 1 /tmp/talk.txt hello64 echo | grep two
echo two
cpp64
~g3 ~v1 ~g2 ~g1 | caught 'deep 5' alive=0
cpp64 | grep map
caught 500, map: apple=1 fig=2 pear=1
cpp64 | grep rethrown
inner 42, rethrown 42
dll64
dll tls main=1244 thread=1235 again=1244 flags=7
himem64
himem pool=1 data=1 api=1 io=1 query=1 decommit=1 placed=1 freed=1
himem64 | grep view
himem view shared=1 mapped=1 odd=1 unmapped=1
dwrite64
dwrite families=1 name=1 arial=1 opens=1 glyphs=1 advance=1 upem=1 head=1 path=1 raster=1 same=1
dwrite64 | grep dwrite3
dwrite3 factory2=1 factory3=1 collection=1 fallback=1 gray=1
spawn64
spawn64 held=ping child=7010 map=pong dll32=0/193 overlapped=1 3 678
sock6
sock6 ok=1 family=23 len=28 port=1 recv=hi6 peer=::1 afd=AFD
sock6 | grep acceptex
sock6 acceptex pending=1 completed=1 data=ping named=1 back=pong owner=1
cat '/mnt/hdb/Long Name Note.txt'
hello from fat
mkdir '/mnt/hdb/My Folder'; echo saved > '/mnt/hdb/My Folder/Mixed Case.txt'; cat '/mnt/hdb/my folder/mixed case.txt'
saved
mv '/mnt/hdb/Long Name Note.txt' /mnt/hdb/n.txt; cat /mnt/hdb/n.txt | tr a-z A-Z
HELLO FROM FAT
browse /mnt/hdb/page.html | grep link
A bold word and a link[1].
unzip -l /mnt/hdb/t.zip
pkg/sub/a.txt
appx info /mnt/hdb/tool.msixbundle | grep app:
app: Sample Tool (bin
appx install /mnt/hdb/tool.msix; appx list
Sample Tool                  1.2.3.0      Synth.SampleTool
shortcut -l '/home/programdata/Microsoft/Windows/Start Menu/Programs/Sample Tool.lnk'
My Tool.exe
appx install /mnt/hdb/uwp.msix
is a Universal Windows app
appx remove Synth.SampleTool; appx list
no MSIX packages installed
scicalc 2 + 3 * 4 ^ 2
50
scicalc sin(30) + cos(60) + 5!
121
scicalc -r 2pi + ln(e^3) - sqrt(16)
5.283185307
scicalc log(1000) * (1 + 2
9
scicalc 1/0
Cannot divide by zero
progcalc '0xFF and 0x0F or 0b10000 xor 1 << 8' | head -n 2
hex 11F
progcalc -8 200 + 100 | grep dec
dec 44
progcalc -16 not 0 | grep bin
bin 1111 1111 1111 1111
convert 100 km mi
62.1371192237 mi
convert 100 f c; convert 1 GiB MB
1073.741824 MB
convert 5 kg mi
kg is Weight and mi is Length
tips all | grep -c .
30
tips off; cat /home/etc/tips
off
tips on; tips
Launchpad
apropos wireguard vpn
vpn import my.conf
apropos zzqqxx
nothing matches zzqqxx
fonts info /system/fonts/DejaVuSans.ttf
family: DejaVu Sans
fonts info /mnt/hdb/inter.otf | grep outlines
outlines: CFF
fonts render /system/fonts/DejaVuSans.ttf H 16 | grep -c '#'
12
fonts render /mnt/hdb/inter.otf Synth 16
pixels inked
fonts install /mnt/hdb/inter.otf; fonts list | grep -c Inter
Installed into /
fonts list | grep Inter
Inter
fonts remove Inter; fonts list | grep -c Inter
Removed Inter
mkdir -p /home/Pictures/t; cp /mnt/hdb/face.png /mnt/hdb/face2.png /mnt/hdb/red.png /mnt/hdb/tall.png /home/Pictures/t/; photos index
faces found
photos faces | grep face.png
t/face.png  160x120  faces: ?
photos name /home/Pictures/t/face.png Alice; photos people
Alice                    2 pictures
photos search alice green
t/face2.png  160x120  faces: Alice
photos search red landscape
t/red.png  120x80
photos search portrait blue
t/tall.png  60x120
photos favorite /home/Pictures/t/red.png; photos album Trip add /home/Pictures/t/tall.png; photos album
Trip                     1
photos search favorite; photos search trip
t/tall.png
photos album Trip remove; photos search zzqq
no pictures match
thunderbolt
No Thunderbolt or USB4 host router
thunderbolt | grep Keyboard
QEMU USB Keyboard  [0627:0001
docks rescan
nothing new behind the hot-plug ports
unzip -q -d /tmp/z /mnt/hdb/t.zip; cat /tmp/z/pkg/sub/a.txt /tmp/z/pkg/readme.txt
Azipped hello zipped
pkg list
Git for Windows
seq 1 1300000 > /home/big.txt; tail -n 1 /home/big.txt
1300000
wc -c /home/big.txt; rm /home/big.txt
9288896
seq 1 1300000 > /home/big.txt; time rm /home/big.txt
real 0.
pkg list | grep chrome
Google Chrome (32-bit)
autostart add Notepad; autostart add !echo hi; autostart list
2  !echo hi
autostart remove 1; autostart remove 1; autostart list
nothing starts at login
echo hi > /tmp/auto.txt; autostart add /tmp/auto.txt; autostart list
1  /tmp/auto.txt
autostart folder | head -n 1
C:\Users\root\AppData\Roaming\Microsoft\Windows\Start Menu\Programs\Startup
ls 'C:/Users/root/AppData/Roaming/Microsoft/Windows/Start Menu/Programs/Startup'
auto.lnk
autostart remove 1; reg add HKCU/Software/Microsoft/Windows/CurrentVersion/Run /v Tool /t REG_SZ /d 'C:\apps\winhello.exe' > /dev/null; autostart list
1  Tool
autostart remove 1; autostart list
nothing starts at login
install
no disk to install on
part hdb
whole disk
install hdb --whole --yes
The disk is too small
part hda | grep EFI
EFI system
config keyboard us,ru; config keyboard
us,ru
config keyboard us,xx
invalid value
config keyboard ru,us,gr,ru; config keyboard; config keyboard us
keyboard = ru,us,gr
config opentext Viewer; config opentext; config opentext default
opentext = Viewer
config openimage nosuchapp
openimage: invalid value 'nosuchapp'
fetch | grep "Quasar"
SynthOS 1.3 "Quasar"
music list
2  Better Days - SynthOS Lofi
music play 3; music status
Desert Wind - SynthOS Ambient, playing
music play 2; music pause; music status
Better Days - SynthOS Lofi, paused
browse /mnt/hdb/page.html | grep next
   1. file:///mnt/hdb/next.html
browse -n /mnt/hdb/page.html | grep third
  3. third
browse -n /mnt/hdb/page.html | grep Query
[Query____] [Go]
browse -n /mnt/hdb/page.html | grep Caf
Café - AB
browse -n /mnt/hdb/page.html | wc
      17      23     125
EOF

# SynthFS read-ahead and cache must not serve old data after the file is rewritten and appended to
cat >> "$work/cases" <<EOF
seq 1 20000 > /home/ra.txt; sha256sum /home/ra.txt; seq 7 20006 > /home/ra.txt; tail -n 1 /home/ra.txt; echo end >> /home/ra.txt; sha256sum /home/ra.txt
$( (seq 7 20006; echo end) | sha256sum | cut -c1-64)  /home/ra.txt
EOF

apps="$(dirname "$(dirname "$image")")/rootfs/apps"
if [ -f "$apps/winbench.exe" ]; then
    cat >> "$work/cases" <<EOF
cp /apps/winbench.exe /mnt/hdb/wb.exe; cp /mnt/hdb/wb.exe /mnt/hdb/wb2.exe; sha256sum /mnt/hdb/wb2.exe
$(sha256sum "$apps/winbench.exe" | cut -c1-64)  /mnt/hdb/wb2.exe
winbench /tmp /tmp/wb.txt; grep total /tmp/wb.txt
(check 0 0 0)
EOF
fi

if command -v 7z >/dev/null; then
    cat >> "$work/cases" <<EOF
un7z /mnt/hdb/lz.7z /tmp/7a; cat /tmp/7a/pkg/hello.txt
seven zip hello
un7z /mnt/hdb/copy.7z /tmp/7b; tail -n 1 /tmp/7b/pkg/sub/numbers.txt
20000
un7z /mnt/hdb/bcj2.7z /tmp/7c; sha256sum /tmp/7c/pkg/sub/numbers.txt
$(sha256sum "$work/7z/pkg/sub/numbers.txt" | cut -c1-64)
un7z /mnt/hdb/page.html
not a 7z archive
EOF
fi

if command -v xz >/dev/null; then
    cat >> "$work/cases" <<EOF
tar -t /mnt/hdb/t.tar | grep readme
proj/docs/readme.md
tar -C /tmp/ta /mnt/hdb/t.tar; cat /tmp/ta/proj/docs/readme.md
hello from tar
tar -C /tmp/tb /mnt/hdb/t.tgz; sha256sum /tmp/tb/proj/data.bin
$(sha256sum "$work/tar/proj/data.bin" | cut -c1-64)
tar -C /tmp/tc /mnt/hdb/t.tar.xz; sha256sum /tmp/tc/proj/data.bin /tmp/tc/proj/notes.txt | tail -n 1
$(sha256sum "$work/tar/proj/notes.txt" | cut -c1-64)
tar -C /tmp/tc /mnt/hdb/t.tar.xz
Extracted 3 files
unxz -C /tmp /mnt/hdb/notes.txt.xz; tail -n 1 /tmp/notes.txt
line 400 of the notes
rm /tmp/notes.txt; tar -C /tmp /mnt/hdb/notes.txt.lzma; sha256sum /tmp/notes.txt
$(sha256sum "$work/tar/proj/notes.txt" | cut -c1-64)
tar /mnt/hdb/page.html
not an archive
tar -t /mnt/hdb/evil.tar | wc -l
1
tar -C /tmp/te/a /mnt/hdb/evil.tar; cat /tmp/te/a/ok/inner.txt
inner ok
zip /tmp/z.zip /tmp/tc/proj; unzip -l /tmp/z.zip | grep notes
proj/notes.txt
unzip -q -d /tmp/zx /tmp/z.zip; sha256sum /tmp/zx/proj/data.bin
$(sha256sum "$work/tar/proj/data.bin" | cut -c1-64)
EOF
fi

server=""
if command -v openssl >/dev/null; then
    port=$((20000 + $$ % 20000))
    mkdir -p "$work/www"
    echo "secret over tls" > "$work/www/hello.txt"
    cp rootfs/system/wallpapers/Saturn.jpg "$work/www/starry-night.jpg"
    printf 'subjectAltName=IP:10.0.2.2\nbasicConstraints=CA:FALSE\n' > "$work/ext.cnf"
    openssl req -x509 -newkey rsa:2048 -sha256 -days 30 -nodes -keyout "$work/ca.key" -out "$work/ca.pem" \
        -subj "/CN=SynthOS Test CA" 2>/dev/null
    openssl ecparam -name prime256v1 -genkey -noout -out "$work/srv.key"
    openssl req -new -key "$work/srv.key" -out "$work/srv.csr" -subj "/CN=10.0.2.2" 2>/dev/null
    openssl x509 -req -in "$work/srv.csr" -CA "$work/ca.pem" -CAkey "$work/ca.key" -CAcreateserial -days 30 \
        -sha256 -extfile "$work/ext.cnf" -out "$work/srv.pem" 2>/dev/null
    mcopy -i "$work/fat.img" "$work/ca.pem" ::/test-ca.pem
    (cd "$work/www" && exec openssl s_server -accept "$port" -cert "$work/srv.pem" -key "$work/srv.key" -WWW -quiet) \
        >/dev/null 2>&1 &
    server=$!
    (cd "$work/www" && exec openssl s_server -accept "$((port + 1))" -cert "$work/srv.pem" -key "$work/srv.key" -WWW \
        -quiet -tls1_2 -cipher ECDHE-ECDSA-AES256-GCM-SHA384) >/dev/null 2>&1 &
    server="$server $!"
    cp "$work/page.html" "$work/www/page.html"
    sfx=$([ "$KERNEL64" = 1 ] && echo "" || echo 32)
    sys=$(dirname "$image")
    mkdir -p "$work/www/new"
    BUILD_ID=test python3 -I tools/mkupdate.py "$work/www/synthos-update$sfx.sup" $([ "$KERNEL64" = 1 ] && echo 64 || echo 32) \
        "$sys/stage1.bin" "$sys/stage2.bin" "$sys/kernel.bin" "$sys/esp.img" >/dev/null
    cp "$work/www/synthos-update$sfx.sup" "$work/www/new/"
    sed 's/^kernel-sha256=.*/kernel-sha256=0000/' "$work/www/synthos-update$sfx.txt" > "$work/www/new/synthos-update$sfx.txt"
    printf 'SYNUPD01 broken' > "$work/www/bad.sup"
    # what the News, Stocks and Sports widgets read
    cat > "$work/www/feed.xml" <<'XEOF'
<?xml version="1.0"?><rss version="2.0"><channel><title><![CDATA[Test Wire]]></title>
<item><title><![CDATA[Rain &amp; wind expected]]></title><link>https://example.com/rain</link>
<pubDate>Fri, 13 Nov 2026 06:12:00 GMT</pubDate></item>
<item><title>Caf&#233; opens on the moon</title><link>https://example.com/moon</link></item>
</channel></rss>
XEOF
    printf '<feed xmlns="http://www.w3.org/2005/Atom"><title>Atom Desk</title><entry><title>First entry</title><link href="https://example.com/1"/><updated>2026-11-13T06:12:00Z</updated></entry></feed>' > "$work/www/atom.xml"
    printf 'Symbol,Date,Time,Open,High,Low,Close,Volume\r\nAAPL.US,2026-11-13,22:00:00,200.00,206,199,205.50,1000\r\nMSFT.US,2026-11-13,22:00:00,400,401,390,396.00,900\r\n' > "$work/www/quotes.csv"
    printf '{"leagues":[{"name":"Test League"}],"events":[{"id":"1","uid":"s:600~l:700~e:1","shortName":"AAA @ BBB","competitions":[{"id":"1","uid":"s:600~l:700~e:1~c:1","competitors":[{"id":"9","homeAway":"home","score":"2","team":{"id":"9","abbreviation":"BBB"}},{"id":"8","homeAway":"away","score":"1","team":{"id":"8","abbreviation":"AAA"}}]}],"status":{"type":{"shortDetail":"FT"}},"links":[{"href":"https://example.com/match/_/gameId/1"}]},{"id":"2","uid":"s:600~l:700~e:2","shortName":"CCC @ DDD","competitions":[{"id":"2","uid":"s:600~l:700~e:2~c:2","competitors":[{"id":"7","homeAway":"home","score":"0","team":{"id":"7","abbreviation":"DDD"}},{"id":"6","homeAway":"away","score":"0","team":{"id":"6","abbreviation":"CCC"}}]}],"status":{"type":{"shortDetail":"Sat 3:00 PM"}}}]}' > "$work/www/scores.json"
    mkdir -p "$work/www/cjk"
    python3 -I tests/cjk.py "$work/www/cjk"
    python3 -I tests/proxy.py "$((port + 3))" >/dev/null 2>&1 &
    server="$server $!"
    mkdir -p "$work/www/store"
    python3 -I -c 'import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("hello/readme.txt", "hello from the store\n")
    z.writestr("hello/bin/tool.txt", "a store tool in bin\n")' "$work/www/store/hello.zip"
    hello_sum=$(sha256sum "$work/www/store/hello.zip" | cut -c1-64)
    printf 'one file, no archive\n' > "$work/www/store/single.txt"
    single_sum=$(sha256sum "$work/www/store/single.txt" | cut -c1-64)
    cat > "$work/www/store/store-catalog.txt" <<EOF
[hello]
name = Hello
developer = SynthOS tests
category = Testing
version = 1.0
summary = A tiny app for the tests
kind = zip
url = https://10.0.2.2:$port/store/hello.zip
sha256 = $hello_sum
strip = hello
post = autohotkey
check = readme.txt

[single]
name = Single
category = Testing
version = 1.0
summary = One program to keep as it is
kind = zip
url = https://10.0.2.2:$port/store/single.txt
sha256 = $single_sum
file = single.txt
check = single.txt

[broken]
name = Broken
category = Testing
version = 1.0
summary = Its checksum is wrong
kind = zip
url = https://10.0.2.2:$port/store/hello.zip
sha256 = 0000000000000000000000000000000000000000000000000000000000000000
EOF
    if command -v python3 >/dev/null; then
        cat > "$work/cookie.py" <<'PYEOF'
import gzip, http.server, sys

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        if self.path == "/set":
            self.send_header("Set-Cookie", "session=abc123; Path=/; HttpOnly")
            self.send_header("Set-Cookie", "theme=dark; Max-Age=3600")
            body = "<p>set</p>"
        elif self.path == "/drop":
            self.send_header("Set-Cookie", "theme=; Max-Age=0")
            body = "<p>dropped</p>"
        elif self.path == "/gz":
            text = ("packed " * 4000 + "end of gzip\n").encode()
            data = gzip.compress(text) if "gzip" in self.headers.get("Accept-Encoding", "") else text
            if data is not text:
                self.send_header("Content-Encoding", "gzip")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        else:
            body = "<p>cookie=[%s]</p>" % self.headers.get("Cookie", "none")
        data = body.encode()
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass

http.server.HTTPServer(("", int(sys.argv[1])), Handler).serve_forever()
PYEOF
        python3 -I "$work/cookie.py" "$((port + 2))" >/dev/null 2>&1 &
        server="$server $!"
        cat >> "$work/cases" <<EOF
browse -n http://10.0.2.2:$((port + 2))/set; browse -n http://10.0.2.2:$((port + 2))/echo
cookie=[session=abc123; theme=dark]
browse -n http://10.0.2.2:$((port + 2))/drop; browse -n http://10.0.2.2:$((port + 2))/echo
cookie=[session=abc123]
cookies
1 cookie stored
cookies clear; browse -n http://10.0.2.2:$((port + 2))/echo
cookie=[none]
wget -O /tmp/gz.txt http://10.0.2.2:$((port + 2))/gz >/dev/null; wc -c /tmp/gz.txt; grep -c "end of gzip" /tmp/gz.txt
28012
EOF
    fi
    cat >> "$work/cases" <<EOF
wget -O - https://10.0.2.2:$port/hello.txt
certificate is not trusted
mkdir /home/certs; cp /mnt/hdb/test-ca.pem /home/certs/; certs reload | grep -c trusted; wget -O - https://10.0.2.2:$port/hello.txt
secret over tls
proxy set http://10.0.2.2:$((port + 3)); wget -O - https://10.0.2.2:$port/hello.txt
wget: 10.0.2.2: permission denied
proxy set http://test:pw@10.0.2.2:$((port + 3)); wget -O - https://10.0.2.2:$port/hello.txt
secret over tls
wget -O - http://proxy.test/hi
served by the proxy for http://proxy.test:80/hi
proxy set http://test:wrong@10.0.2.2:$((port + 3)); proxy bypass 10.0.2.2 .example.com
direct: 10.0.2.2,.example.com
wget -O - https://10.0.2.2:$port/hello.txt
secret over tls
proxy off; wget -O - https://10.0.2.2:$port/hello.txt
proxy: none, downloads go direct
languages install https://10.0.2.2:$port/cjk/
installed: 10 characters to show
languages | grep pack
Chinese, Japanese and Korean pack: installed
languages type ko gksrmf
(U+D55C U+AE00)
languages type ko dkssudgktpdy
(U+C548 U+B155 U+D558 U+C138 U+C694)
languages type ko rkqt^^ | grep composing
(U+AC00)
languages type zh nihao_
(U+4F60 U+597D)
languages type zh zhong
choices: 1 U+4E2D 2 U+8846 3 U+5FE0
languages type zh zhong2guo1
(U+8846 U+56FD)
languages type ja konnichiha
(U+3053 U+3093 U+306B U+3061 U+306F)
languages type ja nihon_
(U+65E5 U+672C)
languages type ja naka_
choices: 1 U+4E2D 2 U+30CA U+30AB 3 U+306A U+304B
languages type ja kitte, toukyou.
(U+304D U+3063 U+3066 U+3001 U+3068 U+3046 U+304D U+3087 U+3046 U+3002)
languages type ja hito_ga
(U+4EBA U+304C)
feeds news https://10.0.2.2:$port/feed.xml
Rain & wind expected                     13 Nov 06:12
feeds news https://10.0.2.2:$port/feed.xml | grep moon
opens on the moon
feeds news https://10.0.2.2:$port/atom.xml
First entry                              11-13 06:12
feeds stocks https://10.0.2.2:$port/quotes.csv | grep MSFT
396.00 -1.00%
feeds stocks https://10.0.2.2:$port/quotes.csv | grep AAPL
205.50 +2.75%
feeds sports https://10.0.2.2:$port/scores.json
AAA 1 - 2 BBB
feeds sports https://10.0.2.2:$port/scores.json | grep CCC
CCC @ DDD                                Sat 3:00 PM
feeds news https://10.0.2.2:$port/missing.xml
Nothing could be read from 10.0.2.2
wallpaper https://10.0.2.2:$port/starry-night.jpg
Wallpapers/starry-night.jpg and set it as the wallpaper
config wallpaper
/Pictures/Wallpapers/starry-night.jpg
wallpaper https://10.0.2.2:$port/hello.txt
not a picture
wget -O /tmp/t.txt https://10.0.2.2:$port/hello.txt | grep TLS
TLS 1.3, AES-128-GCM, certificate for 10.0.2.2 (verified)
sha256sum /tmp/t.txt
$(sha256sum "$work/www/hello.txt" | cut -c1-64)  /tmp/t.txt
wget -O /tmp/t12.txt https://10.0.2.2:$((port + 1))/hello.txt | grep TLS; cat /tmp/t12.txt
TLS 1.2, AES-256-GCM, certificate for 10.0.2.2 (verified)
browse -n https://10.0.2.2:$port/page.html | grep bold
A bold word and a link.
config updateurl https://10.0.2.2:$port/; update check
SynthOS is up to date (test)
config updateurl https://10.0.2.2:$port/new/; update check
SynthOS test is available
wget -O /tmp/bad.sup https://10.0.2.2:$port/bad.sup >/dev/null; update verify /tmp/bad.sup; rm /tmp/bad.sup
update: not a SynthOS update
EOF
    # the 32-bit test machine has 64 MB with a fragmented heap: no room for a 5 MB package in one piece there
    [ "$KERNEL64" = 1 ] && cat >> "$work/cases" <<EOF
wget -O /tmp/u.sup https://10.0.2.2:$port/synthos-update$sfx.sup >/dev/null; update verify /tmp/u.sup | grep -c checksum
1
rm /tmp/u.sup; update install | tail -n 1
Updated to test (boot sectors, EFI partition). Restart to use it.
EOF
    cat >> "$work/cases" <<EOF
store info firefox
Firefox latest by Mozilla (Browsers, get)
config storeurl https://10.0.2.2:$port/store/; store refresh
The catalog has 3 apps
store info hello
Hello 1.0 by SynthOS tests (Testing, get)
store get hello | tail -n 1
Hello 1.0 is installed in /home/apps/hello
cat /home/apps/hello/readme.txt
hello from the store
cat /home/apps/hello/bin/tool.txt
a store tool in bin
ls /home/apps/hello | tr A-Z a-z
autohotkey64.ahk
cat /home/apps/hello/AutoHotkey32.ahk | grep Single
#SingleInstance Force
store info hello
Hello 1.0 by SynthOS tests (Testing, installed)
store get single | tail -n 1; cat /home/apps/single/single.txt
one file, no archive
store get broken
the download of Broken is damaged (its checksum does not match)
store remove hello | tr a-z A-Z; store info hello | tr a-z A-Z
HELLO 1.0 BY SYNTHOS TESTS (TESTING, GET)
rm /home/etc/store/catalog.txt; config storeurl default; store info python
Python 3.12.10 by Python Software Foundation (Developer Tools, get)
config updateurl default; config updateurl
updateurl = https://github.com/ssane-labs/synthos/releases/latest/download/
cd /tmp; winnet https://10.0.2.2:$port/hello.txt | grep wininet
wininet: status 200, 16 bytes, first line 'secret over tls'
cd /tmp; winnet64 https://10.0.2.2:$port/hello.txt | grep winhttp
winhttp: status 200, 16 bytes
cd /tmp; winnet64 https://10.0.2.2:$port/hello.txt | grep urlmon
urlmon: ok, 16 bytes
EOF
fi

# KERNEL64=1: the 64-bit kernel; NO_WIN32=1 leaves out the Windows cases (a build without the Windows subsystem),
# NO_WIN64=1 the cases of 64-bit Windows programs
# AFD socket polling (tokio/mio programs) is in the 64-bit kernel's native calls only
if [ "$KERNEL64" = 1 ]; then
    sed -i -e 's/^Paging  PAE$/Paging  4-level/' -e 's/ afd=AFD$/ afd=1/' "$work/cases"
    # NVIDIA cards: none in QEMU; a video BIOS laid out like a GTX 1660 Ti's from a file (tests/nvrom.py)
    cat >> "$work/cases" <<'EOF'
mf64 | grep attributes
mf64 attributes u=7 q=1 d=2.5 guid=1 text=name blob=abcd missing=c00d36e6 copied=6 same=1
mf64 | grep stream
mf64 stream id=3 types=1 type=1 video=1
mf64 | grep sample
mf64 sample max=16 total=6 joined=onetwo untimed=c00d36c8 time=1234
mf64 | grep released
mf64 queue=c00d3e80 released=1
gpu
no NVIDIA graphics card
gpu /mnt/hdb/gtx.rom | grep "video BIOS"
video BIOS 90.16.20.00.4c (64 KB image) from the file, DCB 4.1
gpu /mnt/hdb/gtx.rom | grep -c "output"
3
gpu /mnt/hdb/gtx.rom | grep "output 2"
output 2: TMDS (DVI/HDMI) on connector 1 (HDMI), I2C port 2, heads f
gpu /mnt/hdb/page.html
not a video BIOS of an NVIDIA card
EOF
    # monitors: the EDID QEMU's standard VGA gives (a "QEMU Monitor" with 1280x800 as its native mode), read with no
    # screen of our own, and as Windows programs see it
    cat >> "$work/cases" <<'EOF'
monitors | head -n 1
QEMU VGA: QEMU Monitor
monitors | grep maker
maker RHT (Red Hat), product 1234
monitors | grep native
native 1280x800 @ 74.99 Hz
monitors | grep -c 1920x1080@60
1
EOF
    [ "$NO_WIN32" != 1 ] && [ "$NO_WIN64" != 1 ] && cat >> "$work/cases" <<'EOF'
monitor64 > /tmp/mon.txt; grep "monitor64 adapter" /tmp/mon.txt
monitor64 adapter \\.\DISPLAY1, monitor 1 \\.\DISPLAY1\Monitor0 | QEMU Monitor | MONITOR\RHT1234\{4d36e96e-e325-11ce-bfc1-08002be10318}\0000
grep "monitor64 target" /tmp/mon.txt
monitor64 target 0 "QEMU Monitor" edid 1 maker RHT product 1234, source 0 \\.\DISPLAY1, 60/1 Hz
grep "monitor64 query" /tmp/mon.txt
monitor64 query 0 1 paths 2 modes
EOF
    # a stand-in display miniport: it registers with \Device\DxgKrnl the way a Windows graphics driver does
    [ "$NO_WIN32" != 1 ] && [ "$NO_WIN64" != 1 ] && cat >> "$work/cases" <<'EOF'
kdxg64 > /tmp/kdxg.txt; grep "kdxg start" /tmp/kdxg.txt
kdxg start 1 err 0
grep "kdxg stop" /tmp/kdxg.txt
kdxg stop 1
mkdir -p /tmp/gpu/nv_test; cp /apps/synthdxg.sys /tmp/gpu/nv_test; gpudriver start /tmp/gpu/nv_test/synthdxg.sys /tmp/gpu.log | grep -c "done: the log"
1
grep -c "the card started: 1 picture sources, 1 outputs" /tmp/gpu.log
1
grep -c "DxgkCbGetHandleData, which is not implemented" /tmp/gpu.log
1
gpudriver stop
the driver is stopped
grep -c "DxgkDdiStopDevice returned 0" /tmp/gpu.log
1
EOF
    # a Windows kernel driver (synthtst.sys) in the driver host, through the service manager and DeviceIoControl
    [ "$NO_WIN32" != 1 ] && [ "$NO_WIN64" != 1 ] && cat >> "$work/cases" <<'EOF'
kdrv64 > /tmp/kdrv.txt; grep "kdrv start" /tmp/kdrv.txt
kdrv start 1 err 0
grep "kdrv echo" /tmp/kdrv.txt
kdrv echo 1 6 fedcba
grep "kdrv sum" /tmp/kdrv.txt
kdrv sum 1 4 256
grep "kdrv info" /tmp/kdrv.txt
kdrv info 1 16 pid 1 opens 1 pool 1 time 1
grep "kdrv bad" /tmp/kdrv.txt
kdrv bad 0 err 1
grep "kdrv rw" /tmp/kdrv.txt
kdrv rw 1 6 1 6 stored
grep "kdrv disk" /tmp/kdrv.txt
kdrv disk open 1 geo 1 512 len 1 1 read 1 sector 1 seek 1 512 odd 0 87 write 0 prop 1 1
grep "kdrv volume" /tmp/kdrv.txt
kdrv volume open 1 extents 1 1 disk 0 number 1 0 type 7
grep "kdrv registry" /tmp/kdrv.txt
kdrv registry 1 type 1 params 4207 values 1 read 1 loaded 1
grep "kdrv timer" /tmp/kdrv.txt
kdrv timer 1 ticks 1 wait 7
grep "kdrv stop" /tmp/kdrv.txt; grep "kdrv gone" /tmp/kdrv.txt
kdrv gone 1
grep "kdrv missing" /tmp/kdrv.txt
kdrv missing 0 err 2
grep "kdrv ntload" /tmp/kdrv.txt
kdrv ntload 0 open 1 unload 0
kdrvhw64 > /tmp/hwdrv.txt; grep "hwdrv start" /tmp/hwdrv.txt
hwdrv start 1 err 0
grep "hwdrv thread" /tmp/hwdrv.txt
hwdrv thread 1 ticks 1 system 3 stopped 0 object 1
grep "hwdrv handshake" /tmp/hwdrv.txt
hwdrv handshake 1 pong 0 ended 0 ids 1 create 0
grep "hwdrv again" /tmp/hwdrv.txt
hwdrv again 1 pong 0 ended 0
grep "hwdrv work" /tmp/hwdrv.txt
hwdrv work 1 io 0 ex 0 value 37 item 1
grep "hwdrv irq" /tmp/hwdrv.txt
hwdrv irq 1 found 3 line 1 connect 0 isr 1 status 5 dpc 5 wait 0 sync 101
grep "hwdrv stop" /tmp/hwdrv.txt
hwdrv stop 1 state 1 thread end 0
kpnp64 > /tmp/pnp.txt; grep "pnp install" /tmp/pnp.txt
pnp install 1 copied 1 err 0 reboot 0
grep "pnp service" /tmp/pnp.txt
pnp service 1 state 4
grep "pnp state" /tmp/pnp.txt
pnp state 1 started 1 memory 1 irq 1 id 1 connect 0 iface 0 stack 2 hwid 1
grep "pnp raise" /tmp/pnp.txt
pnp raise 1 wait 0 isr 1 dpc 9
grep "pnp dma" /tmp/pnp.txt
pnp dma 1 1 bus 0 config 1 regs 2 to card 1 elements 1 back 4096 high 0 align 1 same 4096
grep "pnp interface" /tmp/pnp.txt
pnp interface 1 edu 1 open 1 started 1
grep "pnp stop" /tmp/pnp.txt
pnp stop 1 state 1 removed 1 interface 0
kmdf64 > /tmp/kmdf.txt; grep "kmdf install" /tmp/kmdf.txt
kmdf install 1 copied 1 err 0
grep "kmdf service" /tmp/kmdf.txt
kmdf service 1 state 4 loaded 1 globals 1
grep "kmdf interface" /tmp/kmdf.txt
kmdf interface 1 edu 1 open 1
grep "kmdf state" /tmp/kmdf.txt
kmdf state 1 started 1 memory 1 irq 1 id 1 from 5 creates 1 context 1 stack 2 driver 1 param 1 target 1 interrupt 1
grep "kmdf again" /tmp/kmdf.txt
kmdf again 1 context 1
grep "kmdf raise" /tmp/kmdf.txt
kmdf raise 1 bytes 8 status 55 dpc 1
grep "kmdf timer" /tmp/kmdf.txt
kmdf timer 1 bytes 4 runs 1
grep "kmdf work" /tmp/kmdf.txt
kmdf work 1 bytes 8 value 77 passive 1
grep "kmdf unknown" /tmp/kmdf.txt
kmdf unknown 0 err 1
grep "kmdf control" /tmp/kmdf.txt
kmdf control 1 1 v115 1 v199 0 memory 1 magic 5eed
grep "kmdf stop" /tmp/kmdf.txt
kmdf stop 1 state 1 closed 1 d0exit 5 released 1 cleaned 1 unloaded 1 interface 0 control 0
ksys64 > /tmp/ksys.txt; grep "ksys start" /tmp/ksys.txt
ksys start 1 err 0
grep "ksys state" /tmp/ksys.txt
ksys state 1 secure 1 sdsize 1 sddacl 1 sidtext 1 luid 10 level 16384 lookaside 1 lookex 1 slist 1 modules 3 mz 1 export 1 page 4096 nodebugger 1 dpc 1 etw 1 time 1 guid 1 wdm 1
grep "ksys phys" /tmp/ksys.txt
ksys phys 1 size 1 same 1 jump 1
grep "ksys unmap" /tmp/ksys.txt
ksys unmap 1 gone 1
grep "ksys share" /tmp/ksys.txt
ksys share 1 pattern 1 back 1 seen 5eed1234
grep "ksys user" /tmp/ksys.txt
ksys user modules c0000004 short 1 count 1 ntoskrnl 1 synthsys 1
grep "ksys files" /tmp/ksys.txt
ksys files 1 create 1 append 1 size 17 read 1 eof 1 rename 1 attrs 17 delete 1 gone 1 inside 1 rmdir 1 rmgone 1 own 1 keep 1 program 1
grep "ksys process" /tmp/ksys.txt
ksys process 1 spawned 1 found 1 id 1 name 1 copy 1 attach 1 write 1 partial 1 basic 1 path 1 self 1 system 1 child 0
grep "ksys vm" /tmp/ksys.txt
ksys vm 1 filled 1 query 1 program 1 free 1 gone 1
grep "ksys seh" /tmp/ksys.txt
ksys seh 1 read 1 fault 1 filter 1 continue 1 finally 1 raise 1 probe 1 1 1 copy 1 1 unwind 1
grep "ksys extra" /tmp/ksys.txt
ksys extra 1 bitmap 1 avl 1 generic 1 strings 1 rundown 1 event 1 names 1 threads 1 copy 1 cpus 1 apc 1 csq 1
grep "ksys extra2" /tmp/ksys.txt
ksys extra2 registry 1 threads 1 queue 1 compress 1 protect 1
grep "ksys stop" /tmp/ksys.txt
ksys stop 1 state 1
kflt64 > /tmp/kflt.txt; grep "kflt load" /tmp/kflt.txt
kflt load 1 hr 0
grep "kflt connect" /tmp/kflt.txt
kflt connect 1 refused 1 none 1
grep "kflt blocked" /tmp/kflt.txt
kflt blocked 1 err 5 absent 1
grep "kflt write" /tmp/kflt.txt
kflt write 1 readonly 1 err 5
grep "kflt change" /tmp/kflt.txt
kflt change keep 1 err 5 kept 1 moved 1 there 1 gone 1
grep "kflt ask" /tmp/kflt.txt
kflt ask 1 err 5 pending 1 heard 1 replied 1
grep "kflt counters" /tmp/kflt.txt
kflt counters 1 size 1 creates 1 writes 7 renames 1 deletes 1 blocked 1 stream 5 renamedto 1 cleanups 1 asked 1 denied 1 connects 2 pids 1
grep "kflt unload" /tmp/kflt.txt
kflt unload 1 hr 0 again 1
knet64 > /tmp/knet.txt; grep "knet device" /tmp/knet.txt
knet device created 1 hwid 1 registered 1 copied 1
grep "knet install" /tmp/knet.txt
knet install 1 err 0 reboot 0
grep "knet adapter" /tmp/knet.txt
knet adapter found "SynthOS Virtual Ethernet Adapter"
grep "knet address 0" /tmp/knet.txt
knet address 0 up 1
grep "knet ping" /tmp/knet.txt
knet ping answered 3 matched 3
grep "knet driver" /tmp/knet.txt
knet driver read 1 inits 1 restarts 1 link 1 filter 0xb pdo 1 opens 1
grep "knet traffic" /tmp/knet.txt
knet traffic arps 1 echoes 1 indicated 1 returned 1 reshaped 1
grep "knet netcfg staged" /tmp/knet.txt
knet netcfg staged 1 locked 1 init 1 install 0x0 apply 0x0 component 1
grep "knet netcfg find" /tmp/knet.txt
knet netcfg find 1 id 1 name 1 class 1 chars 0x40000 hkr compression cards 1
grep "knet filter started" /tmp/knet.txt
knet filter started 1 vnet 1 cards 1 restarted 1 named 1
grep "knet filter ping" /tmp/knet.txt
knet filter ping answered 3 out 3 in 3
grep "knet filter drop" /tmp/knet.txt
knet filter drop answered 0 dropped 2
grep "knet filter pass" /tmp/knet.txt
knet filter pass answered 1
grep "knet filter inject" /tmp/knet.txt
knet filter inject sent 1 completed 1 driver 1 answer 1
grep "knet filter oid" /tmp/knet.txt
knet filter oid 1 address 0 mac 1 frame 0 1500 set 0 filter 0x2b link 1
grep "knet filter gateway" /tmp/knet.txt
knet filter gateway 1 sends 2 receives 2
grep "knet filter stopped" /tmp/knet.txt
knet filter stopped 1 control gone 1 ping 1
grep "knet netcfg removed" /tmp/knet.txt
knet netcfg removed 1 apply 0x0 absent 1 service gone 1 unlocked 1 unstaged 1
grep "knet protocol installed" /tmp/knet.txt
knet protocol installed 1 staged 1 bound 1 vnet 1 cards 1 named 1 control 1
grep "knet protocol ping" /tmp/knet.txt
knet protocol ping answered 3 seen 1
grep "knet protocol arp" /tmp/knet.txt
knet protocol arp sent 1 completed 1 driver 1 answer 1
grep "knet protocol mute" /tmp/knet.txt
knet protocol mute set 1 status 0x0 back 0x0 answered 1 seen 0
grep "knet protocol filter" /tmp/knet.txt
knet protocol filter restored 0x9
grep "knet protocol oid" /tmp/knet.txt
knet protocol oid 1 status 0x0 bytes 6 mac 1
grep "knet protocol unbind" /tmp/knet.txt
knet protocol unbind 1 unbound 1 paused 1 vnet 0 others 1 ping 1
grep "knet protocol removed" /tmp/knet.txt
knet protocol removed 1 find 1 apply 0x0 control gone 1 ping 1 unstaged 1
grep "knet address deleted" /tmp/knet.txt
knet address deleted 0 up 0
grep "knet removed" /tmp/knet.txt
knet removed 1 adapter gone 1 control gone 1
wfp64 > /tmp/wfp64.txt; grep "wfp64 open" /tmp/wfp64.txt
wfp64 open 0x0
grep "wfp64 setup" /tmp/wfp64.txt
wfp64 setup txn 0x0 provider 0x0 sublayer 0x0 again 0x80320009 commit 0x0
grep "wfp64 baseline" /tmp/wfp64.txt
wfp64 baseline connect 0 other 0 udp 0
grep "wfp64 block" /tmp/wfp64.txt
wfp64 block add 0x0 id 1 connect 10013 other 0
grep "wfp64 udp" /tmp/wfp64.txt
wfp64 udp add 0x0 sendto 10013 10013 0
grep "wfp64 permit" /tmp/wfp64.txt
wfp64 permit app 0x0 id 1 add 0x0 connect 0
grep "wfp64 sublayer" /tmp/wfp64.txt
wfp64 sublayer add 0x0 filter 0x0 connect 10013 inuse 0x8032000a delete 0x0 0x0 connect 0
grep "wfp64 get 0x" /tmp/wfp64.txt
wfp64 get 0x0 keys 1 name 1 conds 2 port 47001 proto 6 action 0x1001 weight 5 effective 1 id 1
grep "wfp64 get permit" /tmp/wfp64.txt
wfp64 get permit app 1 mask 0x7f000000 0xff000000 freed 1
grep "wfp64 enum" /tmp/wfp64.txt
wfp64 enum 3 named 3 accept 0
grep "wfp64 deleted" /tmp/wfp64.txt
wfp64 deleted 0x0 0x0 0x0 again 0x80320003 connect 0 sendto 0
grep "wfp64 listen" /tmp/wfp64.txt
wfp64 listen add 0x0 listen 10013 after 0
grep "wfp64 accept" /tmp/wfp64.txt
wfp64 accept add 0x0 connect 0 accepted 0 after 0 1
grep "wfp64 txn" /tmp/wfp64.txt
wfp64 txn 0x0 again 0x8032000e add 0x0 connect 10013 abort 0x0 get 0x80320003 connect 0
grep "wfp64 persistent" /tmp/wfp64.txt
wfp64 persistent 0x8032000b
grep "wfp64 close" /tmp/wfp64.txt
wfp64 close 0x0 connect 10013 reopen 0x0 sublayer 0x80320007 mine 0 connect 0
kwfp64 > /tmp/kwfp.txt; grep "kwfp start" /tmp/kwfp.txt
kwfp start 1 err 0
grep "kwfp setup" /tmp/kwfp.txt
kwfp setup 1 bfe 3 inject 0x0 register 0x0 id 1 open 0x0 txn 0x0 sublayer 0x0 callout 0x0 same 1 absent 0x0 filters 0x0 0x0 commit 0x0 adds 1
grep "kwfp connect" /tmp/kwfp.txt
kwfp connect 47101 10013 47102 0 47103 0 47105 10013 47106 0 47107 0 calls 4
grep "kwfp classify" /tmp/kwfp.txt
kwfp classify layer 48 count 41 protocol 6 addr 1 port 47107 app 1 pid 1 rights 1 context 1 callout 1 filter 1
grep "kwfp callout" /tmp/kwfp.txt
kwfp callout open 0x0 get 0x0 id 1
grep "kwfp mine" /tmp/kwfp.txt
kwfp mine 0x0 0x0 0x0 0x0 notified 1 connect 47102 0 47103 10013 47104 10013
grep "kwfp closed" /tmp/kwfp.txt
kwfp closed deleted 1 connect 47104 0
grep "kwfp stopped" /tmp/kwfp.txt
kwfp stopped 1 connect 47101 0 callout 0x80320001
kvio64 > /tmp/kvio.txt; grep "kvio install" /tmp/kvio.txt
kvio install 1 copied 1 err 0
grep "kvio adapter" /tmp/kvio.txt
kvio adapter found "SynthOS Virtio Network Adapter"
grep "kvio dhcp" /tmp/kvio.txt
kvio dhcp 10.0.3.15
grep "kvio ping" /tmp/kvio.txt
kvio ping answered 3 matched 3
grep "kvio card" /tmp/kvio.txt
kvio card read 1 inits 1 ports 1 irq 1 vendor 1af4 device 1000 queue 1 mac 1 below4g 2
grep "kvio traffic" /tmp/kvio.txt
kvio traffic interrupts 1 dpcs 1 sent 1 done 1 received 1 returned 1 pieces 1 restarts 1
grep "kvio stopped" /tmp/kvio.txt
kvio stopped 1 adapter gone 1 control gone 1
kusb64 > /tmp/kusb.txt; grep "usb device" /tmp/kusb.txt
usb device USB\VID_0403&PID_6001&REV_0400 compat USB\Class_FF&SubClass_FF&Prot_FF class USB service -
grep "usb install" /tmp/kusb.txt
usb install 1 copied 1 err 0 reboot 0
grep "usb device" /tmp/kusb.txt
usb device USB\VID_0403&PID_6001&REV_0400 compat USB\Class_FF&SubClass_FF&Prot_FF class Ports service SynthUsb
grep "usb service" /tmp/kusb.txt
usb service 1 state 4
grep "usb state" /tmp/kusb.txt
usb state 1 started 1 ids 1 select 0 pipes 2 vendor 6 high 0 port 3 product 1
grep "usb bus" /tmp/kusb.txt
usb bus 0 frame 1 hwid 1 type 1
grep "usb echo" /tmp/kusb.txt
usb echo 1 bytes 77 same 1
grep "usb reads" /tmp/kusb.txt
usb reads 1 timeouts 0 status bytes 1
grep "usb idle" /tmp/kusb.txt
usb idle 1 status c0000120 length 0 cancelled 1
grep "usb unplug" /tmp/kusb.txt
usb unplug echo 0 error 1 gone 1
grep "usb list" /tmp/kusb.txt
usb list 0
grep "usb stop" /tmp/kusb.txt
usb stop 1 state 1 removed 1 gone 1
khid64 > /tmp/khid.txt; grep "hid install" /tmp/khid.txt
hid install created 1 registered 1 installed 1 copied 1 err 0
grep "hid collections" /tmp/khid.txt
hid collections 1 new 1
grep "hid instance" /tmp/khid.txt
hid instance HID\VID_1209&PID_5348\ desc "HID-compliant game controller"
grep "hid open" /tmp/khid.txt
hid open 1
grep "hid attributes" /tmp/khid.txt
hid attributes 1 vid 1209 pid 5348 version 0102
grep "hid strings" /tmp/khid.txt
hid strings "SynthOS Gamepad" "SynthOS Labs" "SH-0001"
grep "hid caps 110000" /tmp/khid.txt
hid caps 110000 usage 1:5 lengths 5 3 5
grep "hid caps buttons" /tmp/khid.txt
hid caps buttons 1 values 3 indices 11 output values 1 feature values 1 nodes 1
grep "hid button" /tmp/khid.txt
hid button caps 110000 n 1 page 9 range 1 1-8 id 1 indices 0-7
grep "hid value" /tmp/khid.txt
hid value caps 110000 n 3 x -127..127 bits 8 hat 1 null 1 physical 0..315 units 14
grep "hid nodes" /tmp/khid.txt
hid nodes 110000 n 1 usage 1:5 type 1 max usages 8
grep "hid write" /tmp/khid.txt
hid write 1 bytes 3
grep "hid read" /tmp/khid.txt
hid read 1 bytes 5 id 1
grep "hid buttons" /tmp/khid.txt
hid buttons 110000 n 2 1 3 x 110000 32 y 110000 -32 hat 110000 135
grep "hid data" /tmp/khid.txt
hid data 110000 n 5
grep "hid output" /tmp/khid.txt
hid output report 110000 110000 sent 1 read 1 button 8 released 1 3 pressed 8
grep "hid input" /tmp/khid.txt
hid input report 1 same 1
grep "hid feature 1" /tmp/khid.txt
hid feature 1 11 22 33 44
grep "hid feature set" /tmp/khid.txt
hid feature set 1 read 1 01 02 03 04
grep "hid buffers" /tmp/khid.txt
hid buffers 1 32 set 1 64
grep "hid queued" /tmp/khid.txt
hid queued read 1 bytes 15 buttons 1 2 4
grep "hid removed" /tmp/khid.txt
hid removed 1 collections 0 gone 1
usbdriver 0627:0001 windows
0627:0001: with Windows drivers
lsusb | grep Keyboard | grep windows | tr a-z A-Z
QEMU USB KEYBOARD                480 MB/S WINDOWS
khidusb64 > /tmp/khidusb.txt; grep "hidusb device" /tmp/khidusb.txt
hidusb device "USB Input Device" service HidUsb
grep "hidusb collections" /tmp/khidusb.txt
hidusb collections 1 desc "HID Keyboard Device"
grep "hidusb attributes" /tmp/khidusb.txt
hidusb attributes 1 vid 0627 pid 0001
grep "hidusb strings" /tmp/khidusb.txt
hidusb strings "QEMU USB Keyboard" "QEMU"
grep "hidusb caps" /tmp/khidusb.txt
hidusb caps 110000 usage 1:6 lengths 9 2
dmesg | grep 'Xbox 360' | tr a-z A-Z
USB: XBOX 360 CONTROLLER 045E:028E IS PLAYER 1
lsusb | grep 028e | tr a-z A-Z
CONTROLLER                       12 MB/S  XPAD
xinput64 > /tmp/xinput.txt; grep "xinput caps" /tmp/xinput.txt
xinput caps 0 type 1 sub 1 buttons f3ff vibration 255 255 others 1167 1167
grep "xinput held" /tmp/xinput.txt
xinput held 0 buttons 1201 triggers 200 0 sticks 12345 -23456 -32768 32767
grep "xinput keys held" /tmp/xinput.txt
xinput keys held 5800d0 5804d0 5806d0 5810d0 empty 1
grep "xinput battery" /tmp/xinput.txt
xinput battery 0 type 1 level 3
grep "xinput rumble" /tmp/xinput.txt
xinput rumble 0 newer 1
grep "xinput answer" /tmp/xinput.txt
xinput answer 0 buttons 2000 triggers 64 192 sticks 6 0 0 0
grep "xinput keys answer" /tmp/xinput.txt
xinput keys answer 5800u0 5801d0 5804u0 5807d0 5810u0 empty 1
grep "xinput disabled" /tmp/xinput.txt
xinput disabled 0 buttons 0000 same packet 1
grep "xinput enabled" /tmp/xinput.txt
xinput enabled 0 buttons 2000
grep "hidusb input" /tmp/khidusb.txt
hidusb input report 1 keys 0
grep "hidusb output" /tmp/khidusb.txt
hidusb output report 1
grep "hidusb read" /tmp/khidusb.txt
hidusb read pending 1 waited 1 cancelled 1
usbdriver 0627:0001 system
0627:0001: with the system's drivers
lsusb | grep Keyboard | tr a-z A-Z
QEMU USB KEYBOARD                480 MB/S HID
wfp32 > /tmp/wfp32.txt; grep "wfp32 open" /tmp/wfp32.txt
wfp32 open 0x0
grep "wfp32 setup" /tmp/wfp32.txt
wfp32 setup txn 0x0 provider 0x0 sublayer 0x0 again 0x80320009 commit 0x0
grep "wfp32 baseline" /tmp/wfp32.txt
wfp32 baseline connect 0 other 0 udp 0
grep "wfp32 block" /tmp/wfp32.txt
wfp32 block add 0x0 id 1 connect 10013 other 0
grep "wfp32 udp" /tmp/wfp32.txt
wfp32 udp add 0x0 sendto 10013 10013 0
grep "wfp32 permit" /tmp/wfp32.txt
wfp32 permit app 0x0 id 1 add 0x0 connect 0
grep "wfp32 sublayer" /tmp/wfp32.txt
wfp32 sublayer add 0x0 filter 0x0 connect 10013 inuse 0x8032000a delete 0x0 0x0 connect 0
grep "wfp32 get 0x" /tmp/wfp32.txt
wfp32 get 0x0 keys 1 name 1 conds 2 port 47001 proto 6 action 0x1001 weight 5 effective 1 id 1
grep "wfp32 get permit" /tmp/wfp32.txt
wfp32 get permit app 1 mask 0x7f000000 0xff000000 freed 1
grep "wfp32 enum" /tmp/wfp32.txt
wfp32 enum 3 named 3 accept 0
grep "wfp32 deleted" /tmp/wfp32.txt
wfp32 deleted 0x0 0x0 0x0 again 0x80320003 connect 0 sendto 0
grep "wfp32 listen" /tmp/wfp32.txt
wfp32 listen add 0x0 listen 10013 after 0
grep "wfp32 accept" /tmp/wfp32.txt
wfp32 accept add 0x0 connect 0 accepted 0 after 0 1
grep "wfp32 txn" /tmp/wfp32.txt
wfp32 txn 0x0 again 0x8032000e add 0x0 connect 10013 abort 0x0 get 0x80320003 connect 0
grep "wfp32 persistent" /tmp/wfp32.txt
wfp32 persistent 0x8032000b
grep "wfp32 close" /tmp/wfp32.txt
wfp32 close 0x0 connect 10013 reopen 0x0 sublayer 0x80320007 mine 0 connect 0
wincompat driver
driver start=1/0 open=1 global=1 thread=1/1/3 work=1/37 stop=1/1 ntload=0/1/0
EOF
    cat >> "$work/cases" <<'EOF'
ls /mnt/hdcp1; cat /mnt/hdcp1/README.txt
hello from exfat
ls /mnt/hdcp1/docs | grep -c Report
1
sha256sum /mnt/hdcp1/big.bin
c0ee3d75b5c48bca2bad6910a1425b61759d186b275a800729e9a4e0a1988228
cat /mnt/hdcp2/readme.txt
hello from ntfs!
ls /mnt/hdcp2/Docs | grep -c Report
1
sha256sum /mnt/hdcp2/big.bin
c0ee3d75b5c48bca2bad6910a1425b61759d186b275a800729e9a4e0a1988228
df | grep hdcp
/mnt/hdcp2 ntfs
echo exfat-write-ok | tr a-z A-Z > /mnt/hdcp1/new.txt; cat /mnt/hdcp1/new.txt
EXFAT-WRITE-OK
cp /mnt/hdcp1/big.bin /mnt/hdcp1/copy.bin; sha256sum /mnt/hdcp1/copy.bin
c0ee3d75b5c48bca2bad6910a1425b61759d186b275a800729e9a4e0a1988228  /mnt/hdcp1/copy.bin
mkdir '/mnt/hdcp1/Holiday Photos From The Summer'; echo x > '/mnt/hdcp1/Holiday Photos From The Summer/a.txt'; ls '/mnt/hdcp1/holiday photos from the summer'
a.txt
mv /mnt/hdcp1/new.txt '/mnt/hdcp1/Docs/A much longer name after moving.txt'; cat '/mnt/hdcp1/Docs/A much longer name after moving.txt' | tr -d -
EXFATWRITEOK
echo one > /mnt/hdcp1/frag.txt; echo two > /mnt/hdcp1/blocker.txt; cat /mnt/hdcp1/big.bin >> /mnt/hdcp1/frag.txt; sha256sum /mnt/hdcp1/frag.txt
ceea5241b6e9677d08498dc13060f689c188dbe5b5f4a48f158510924abf6a7a  /mnt/hdcp1/frag.txt
echo small > /mnt/hdcp1/copy.bin; rm /mnt/hdcp1/blocker.txt; mkdir /mnt/hdcp1/full; echo z > /mnt/hdcp1/full/z; rmdir /mnt/hdcp1/full
directory not empty
echo ntfs-write-ok | tr a-z A-Z > /mnt/hdcp2/new.txt; cat /mnt/hdcp2/new.txt
NTFS-WRITE-OK
cp /mnt/hdcp2/big.bin /mnt/hdcp2/copy.bin; sha256sum /mnt/hdcp2/copy.bin
c0ee3d75b5c48bca2bad6910a1425b61759d186b275a800729e9a4e0a1988228  /mnt/hdcp2/copy.bin
mkdir '/mnt/hdcp2/Holiday Photos'; echo x > '/mnt/hdcp2/Holiday Photos/a.txt'; ls '/mnt/hdcp2/holiday photos'
a.txt
mv /mnt/hdcp2/new.txt '/mnt/hdcp2/Docs/A much longer name.txt'; cat '/mnt/hdcp2/Docs/A much longer name.txt' | tr -d -
NTFSWRITEOK
mv '/mnt/hdcp2/Long Windows Name.txt' /mnt/hdcp2/short.txt; ls /mnt/hdcp2 | grep -c -i long
0
echo one > /mnt/hdcp2/frag.txt; echo two > /mnt/hdcp2/blocker.txt; cat /mnt/hdcp2/big.bin >> /mnt/hdcp2/frag.txt; sha256sum /mnt/hdcp2/frag.txt
ceea5241b6e9677d08498dc13060f689c188dbe5b5f4a48f158510924abf6a7a  /mnt/hdcp2/frag.txt
echo small > /mnt/hdcp2/copy.bin; rm /mnt/hdcp2/blocker.txt; mkdir /mnt/hdcp2/full; echo z > /mnt/hdcp2/full/z; rmdir /mnt/hdcp2/full
directory not empty
mkdir /mnt/hdcp2/many; cd /mnt/hdcp2/many; echo 1 > 'a file with a long name number 1.txt'; echo 2 > 'a file with a long name number 2.txt'; echo 3 > 'a file with a long name number 3.txt'; echo 4 > 'a file with a long name number 4.txt'; echo 5 > 'a file with a long name number 5.txt'; echo 6 > 'a file with a long name number 6.txt'; echo 7 > 'a file with a long name number 7.txt'; echo 8 > 'a file with a long name number 8.txt'; cd /; ls /mnt/hdcp2/many | wc -l
       8
cd /mnt/hdcp2/many; echo 9 > 'a file with a long name number 9.txt'; echo 10 > 'a file with a long name number 10.txt'; echo 11 > 'a file with a long name number 11.txt'; echo 12 > 'a file with a long name number 12.txt'; echo 13 > 'a file with a long name number 13.txt'; echo 14 > 'a file with a long name number 14.txt'; echo 15 > 'a file with a long name number 15.txt'; echo 16 > 'a file with a long name number 16.txt'; cd /; ls /mnt/hdcp2/many | wc -l
      16
cd /mnt/hdcp2/many; echo 17 > 'a file with a long name number 17.txt'; echo 18 > 'a file with a long name number 18.txt'; echo 19 > 'a file with a long name number 19.txt'; echo 20 > 'a file with a long name number 20.txt'; echo 21 > 'a file with a long name number 21.txt'; echo 22 > 'a file with a long name number 22.txt'; echo 23 > 'a file with a long name number 23.txt'; echo 24 > 'a file with a long name number 24.txt'; cd /; ls /mnt/hdcp2/many | wc -l
      24
cd /mnt/hdcp2/many; echo 25 > 'a file with a long name number 25.txt'; echo 26 > 'a file with a long name number 26.txt'; echo 27 > 'a file with a long name number 27.txt'; echo 28 > 'a file with a long name number 28.txt'; echo 29 > 'a file with a long name number 29.txt'; echo 30 > 'a file with a long name number 30.txt'; echo 31 > 'a file with a long name number 31.txt'; echo 32 > 'a file with a long name number 32.txt'; cd /; ls /mnt/hdcp2/many | wc -l
      32
cd /mnt/hdcp2/many; echo 33 > 'a file with a long name number 33.txt'; echo 34 > 'a file with a long name number 34.txt'; echo 35 > 'a file with a long name number 35.txt'; echo 36 > 'a file with a long name number 36.txt'; echo 37 > 'a file with a long name number 37.txt'; echo 38 > 'a file with a long name number 38.txt'; echo 39 > 'a file with a long name number 39.txt'; echo 40 > 'a file with a long name number 40.txt'; cd /; ls /mnt/hdcp2/many | wc -l
      40
rm '/mnt/hdcp2/many/a file with a long name number 1.txt' '/mnt/hdcp2/many/a file with a long name number 33.txt'; ls /mnt/hdcp2/many | wc -l
      38
rm -r /mnt/hdcp2/many; dmesg | grep 'is written' | tr a-z A-Z; ls /mnt/hdcp2 | grep many
HDCP2 IS WRITTEN TO (ITS JOURNAL WAS RESET)
wifi
wifi: no Wi-Fi adapter SynthOS has a driver for
wifi simulate; wifi scan | grep Cafe
channel  11   -63 dBm  open
wifi scan | grep SynthNet
channel   6   -42 dBm  WPA2
wifi connect "Neighbour 5G" whatever123
does not support yet (WPA3 only
wifi connect SynthNet short
a WPA2 password has 8 to 63 characters
wifi connect SynthNet wrongpassword
the password for SynthNet is wrong
wifi connect SynthNet "correct horse"
connected to SynthNet, channel 6, -42 dBm, WPA2, address 192.168.77.50, group key 1
ping -c 1 192.168.77.1
1 received
wifi simulate rekey; ping -c 1 192.168.77.1 | grep -c '1 received'
group key 2 (1 new)
dmesg | grep -c 'answered a broadcast'
2
wifi connect "Cafe Guest"; ping -c 1 10.9.0.1 | grep -c '1 received'
open, address 10.9.0.50
grep -c 53796e74684e6574 /home/etc/wifi.conf
1
grep -c horse /home/etc/wifi.conf | tr 0 N
N
wifi disconnect; wifi connect SynthNet
connected to SynthNet, channel 6
wifi disconnect; wifi forget SynthNet; wifi connect SynthNet
SynthNet needs a password
wifi off; wifi scan; wifi on
scan: Wi-Fi is off
vault
no vault yet: vault create MB
vault create 4 secretpass > /tmp/v.txt; echo hello vault > /home/Vault/a.txt; cat /home/Vault/a.txt | tr a-z A-Z
HELLO VAULT
vault lock; ls /home/Vault
ls: /home/Vault: no such file or directory
grep -c 'hello vault' /home/.vault | tr 0 N
N
vault unlock wrongpass
vault: wrong password or recovery key
vault unlock secretpass; cat /home/Vault/a.txt | tr a-z A-Z
HELLO VAULT
vault password secretpass newpass12; vault lock; vault unlock newpass12; vault
vault: 4 MB, unlocked at /home/Vault
vault lock; vault unlock --recovery $(grep recovery /tmp/v.txt | cut -d ' ' -f 3 | tr a-f A-F | tr -d -); ls /home/Vault
a.txt
vault lock; vault unlock --recovery 00000-11111
vault: wrong password or recovery key
crypt format hdd secret12
this erases everything on hdd; add --yes
crypt format hdd secret12 --yes > /tmp/c.txt; crypt
hdd: encrypted, closed (crypt open hdd)
crypt open hdd secret12; echo inside > /mnt/crypt0/x.txt
hdd is open as crypt0, mounted at /mnt/crypt0
crypt close crypt0; ls /mnt | grep -c crypt | tr 0 N
N
crypt open hdd --recovery $(grep recovery /tmp/c.txt | cut -d ' ' -f 3); cat /mnt/crypt0/x.txt | tr a-z A-Z
INSIDE
crypt password hdd secret12 other123; crypt close hdd; crypt open hdd secret12
crypt: hdd: wrong password or recovery key
crypt open hdd other123; cat /mnt/crypt0/x.txt | tr a-z A-Z; crypt close hdd
INSIDE
d3d64
d3d11 level=b000 adapter=SynthOS Graphics modes=1 shaders=1 map=1 samples=2048 left=ff8040 right=0000ff present=-1 get=1 deferred=1 drawn=40ff00 so=1 newer=1 dynamic=1
audio64
wasapi: Speakers (SynthOS Audio), flow 0, 1 device, mic no, 48000 Hz 2 ch float, buffer ok, again refused, early refused, full refused, volume 0.5, wakes ok, paced 1, clock 1, after stop kept, s16 ok, mp3 refused, resampled 1
sys64 | grep dinput
dinput load=1 create=0 devices=2 kbd=0 acquire=0 state=0 events=0 mouse=0 xinput=0
sys64 | grep devices64
devices64 found=1 devinst=1 hw=PCI\VEN_1234&DEV_1111 need>0=1 path=\\?\pci
sys64 | grep inf64
inf64 open=1 class=Net key=Second int=16 fields=3
wincompat devices
devices count>0=1 display=PCI\VEN_1234&DEV_1111&SUBSYS_11001AF4&REV_02 class=Display instance=PCI\VEN_1234&DEV_1111 iface=\\?\pci#ven_1234&dev_111 cm=1 root=HTREE\ROOT\0 started=1 listed=1
wincompat inf
inf class=Display desc=SynthOS Test Display int=42 text=hello,   world strings=3 oem=1/oem part=1 update=1/0 reboot=0 devdesc=SynthOS Test Display service=synthtst file=1 type=1 value=42 image=\SystemRoot\System32\drivers\synthtst.sys none=0/e000020b
EOF
else
    # Direct3D 11, Core Audio and DirectInput for 64-bit programs are in the 64-bit kernel only: here they say so
    sed -i 's/ afd=AFD$/ afd=0/' "$work/cases"
    cat >> "$work/cases" <<'EOF'
d3d64
d3d11 create failed
audio64
wasapi: no enumerator
sys64 | grep dinput
dinput load=0 create=80004005 devices=0 kbd=80004005 acquire=80004005 state=80004005 events=-1 mouse=80004005 xinput=0
EOF
fi
# an OpenVPN server on the host when the tests run as root with openvpn and a tun device (tests/ovpnserver.sh)
ovpn=""
if [ "$(id -u)" = 0 ] && [ -c /dev/net/tun ] && command -v openvpn >/dev/null && command -v ip >/dev/null &&
    ! ip link show tunsy >/dev/null 2>&1; then
    mkdir -p "$work/ovpn"
    sh tests/ovpnserver.sh "$work/ovpn" "$((wgport + 9000))" >/dev/null 2>&1 &
    ovpn=$!
    for i in $(seq 40); do ip addr show tunsy 2>/dev/null | grep -q 10.88.0.1 && break; sleep 0.25; done
    mcopy -i "$work/fat.img" "$work/ovpn/test.ovpn" ::/test.ovpn
    cat >> "$work/cases" <<EOF
openvpn up /mnt/hdb/test.ovpn test wrong
the user name or password was not accepted
openvpn up /mnt/hdb/test.ovpn test secret
OpenVPN test: connected
ping -c 1 10.88.0.1 | grep from
64 bytes from 10.88.0.1
wget -O - http://10.88.0.1:8088/hi.txt
hello through openvpn
openvpn status | grep tls-crypt
AES-256-GCM, tls-crypt, routes pushed by the server
openvpn down
OpenVPN disconnected
EOF
fi
# an IKEv2 server (strongSwan with userspace ESP) on the host when the tests run as root with charon (tests/ikeserver.sh)
ikesrv=""
if [ "$(id -u)" = 0 ] && [ -c /dev/net/tun ] && [ -x /usr/sbin/charon-systemd ] && command -v swanctl >/dev/null &&
    [ -f /usr/lib/ipsec/plugins/libstrongswan-kernel-libipsec.so ] &&
    [ -f /usr/lib/ipsec/plugins/libstrongswan-eap-mschapv2.so ] && ! pgrep -x charon-systemd >/dev/null; then
    ikeport=$((wgport + 9100))
    if sh tests/ikeserver.sh "$work/ike" "$ikeport" >/dev/null 2>&1; then
        ikesrv="$(cat "$work/ike/run/pid") $(cat "$work/ike/run/http.pid")"
        mcopy -i "$work/fat.img" "$work/ike/ikeca.pem" ::/ikeca.pem
        cat >> "$work/cases" <<EOF
ikev2 up 10.0.2.2:$ikeport test wrong --ca /mnt/hdb/ikeca.pem --remote-id vpn-server
the user name or password was not accepted
ikev2 up 10.0.2.2:$ikeport test secret --ca /mnt/hdb/ikeca.pem --remote-id vpn-server
IKEv2 10.0.2.2: connected
wget -O - http://10.66.0.1:8089/
hello through ikev2 from 10.77.0.
ikev2 status | grep EAP
EAP-MSCHAPv2
ikev2 up 10.0.2.2:$ikeport --psk wrongkey --id client@test --remote-id vpn-server
the user name, password or key was not accepted
ikev2 up 10.0.2.2:$ikeport --psk presharedkey123 --id client@test --remote-id vpn-server
pre-shared key
wget -O - http://10.66.0.1:8089/ | grep ikev2
hello through ikev2 from 10.77.0.
sleep 14; wget -O - http://10.66.0.1:8089/rekeyed | grep ikev2
from 10.77.0.2 (/rekeyed)
ikev2 status | grep renewed | grep -v "renewed: 0"
ESP keys renewed:
ikev2 down
IKEv2 disconnected
EOF
    fi
fi
if [ -f "$work/cases.txt" ]; then
    cat "$work/cases.txt" >> "$work/cases"
    # with the whole tool list the tiny model's prompt is thousands of tokens: too slow on the 32-bit test machine
    [ "$KERNEL64" = 1 ] && printf 'ai ask -n 3 hi\n[3 tokens, 0 tool calls\n' >> "$work/cases"
    printf 'ai unload\nmodel unloaded\n' >> "$work/cases"
fi
# Tab completion without a model: real sites only (Obscura, 64-bit), the address book
[ "$KERNEL64" = 1 ] && printf 'ai complete --url githu\ncompletion: [b.com]\nai complete --url huggingf\ncompletion: [ace.co]\nai complete --url qqzzxq\ncompletion: []\n' >> "$work/cases"
cat >> "$work/cases" <<'EOF'
echo "221B Baker Street, London" > /home/addresses.txt; ai complete --address 221b Bak
completion: [er Street, London]
EOF
cat >> "$work/cases" <<'EOF'
ai tool run_command '{"command": "echo ab    zq"}'
result: ab zq
ai tool run_command '{"command": "rm /home/nothing.txt"}'
Run: rm /home/nothing.txt needs approval; add --yes
ai tool write_file '{"path": "/home/aiw.txt", "content": "first\nsecond"}' --yes
wrote /home/aiw.txt (12 bytes)
ai tool read_file '{"path": "/home/aiw.txt"}' | grep result
result: first
ai tool setting '{"name": "dnd"}'
Look at setting dnd
ai tool open '{"target": "/no/such/thing"}'
nothing called /no/such/thing to open
echo '<html><head><title>Shop</title></head><body><p>Hi <a href="b.html">next page</a></p><form action="b.html"><input name="q" placeholder="Find"><input type="submit" value="Go"></form></body></html>' > /home/wa.html; echo '<html><body><p>Second page here</p></body></html>' > /home/b.html; web /home/wa.html | grep next
Hi next page[1]
web show | grep Find
{1 field "Find" = ""} {2 button "Go"}
web type 1 red shoes
field 1 = "red shoes"
web press 2 | grep Second
Second page here
web link 3
web: there is no link 3
web page /home/wa.html
Obscura is not showing a web page
ai tool web '{"do": "page"}' | grep result
result: web: Obscura is not showing
ai tool web '{"do": "link", "target": "1"}' | grep result
result: web: there is no link 1
ai tool screen '{"do": "click", "target": "4"}'
Screen: click 4 needs approval; add --yes
screen
screen: the desktop is not running
config aiinput voice; config aiinput; config aiinput smart
aiinput = voice
config aicomplete text,url; config aicomplete; config aicomplete all
aicomplete = text,url
config aivoice; config aianswer; config aistyle
aivoice = ryan
config aiallow ask; ai tool read_file '{"path": "/home/x.txt"}'; config aiallow look
Read /home/x.txt needs approval; add --yes
config ai off; config ai; config ai on
ai = off
ai listen 1
ai: no microphone
ai voice-test | grep vad:
vad: ok
ai voice-test | grep aec:
aec: ok
ai voice-test | grep barge-in:
barge-in: ok
ai reply 'Sure.<function name="run_command"><param name="command">echo "hi"</param></function>'
call: run_command {"command": "echo \"hi\""}
ai reply 'Done:<function name="write_file"><param name="path">/home/a.txt</param><param name="content"><![CDATA[x<y]]></param></function>' | grep text
text: Done:
ai reply 'Done:<function name="write_file"><param name="path">/home/a.txt</param><param name="content"><![CDATA[x<y]]></param></function>' | grep call
call: write_file {"path": "/home/a.txt", "content": "x<y"}
ai reply 'Ok <tool_call>{"name": "open", "arguments": {"target": "x"}}</tool_call>'
call: open {"target": "x"}
EOF
# mail against an IMAP and SMTP server on the host (tests/mailserver.py)
mailport=$((30000 + $$ % 9000))
smbport=$((mailport + 3))
smbport2=$((mailport + 4))
cat >> "$work/cases" <<EOF
mail setup test@example.com secret --imap 10.0.2.2:$mailport --smtp 10.0.2.2:$((mailport + 1)) --plain
signed in
mail sync
INBOX: 4 messages, 4 new, 3 unread
mail read 3 | grep From: > /tmp/m1.txt; sha256sum /tmp/m1.txt
d247beef724526024dce8875d0309cc7cff6a48ee7238aa73ccd6c9f2505eb70
mail read 3 | grep soft > /tmp/m2.txt; sha256sum /tmp/m2.txt
8598606286be282ad5c0663ebcd97c26bcde9a45a94a7f1a82e0ce3fb758eb7d
mail read 2 | grep Attached
Attached: report.pdf
mail read 2 | grep world
Hello HTML world
mail read 1 | grep Windows > /tmp/m3.txt; sha256sum /tmp/m3.txt
6411f293a123624dcbe4737719b01bf659eda9f205ae8fd1eb6f82d8d16617c3
mail send test@example.com Ping one two; mail sync
INBOX: 5 messages, 1 new, 1 unread
mail read 1 | grep Subject
Subject: Ping
mail delete 5; echo lunch-\$(mail list | grep -c Lunch)
lunch-0
mail sync Sent
Sent: 1 messages, 1 new, 0 unread
events setup http://10.0.2.2:$((mailport + 2))/cal/ test secret
3 events on the server, 0 changes sent
events add 2030-01-02 09:00 30 Launch party; events sync
4 events on the server, 1 changes sent
events 1500 | grep Launch
Launch party
events 1500 | grep -c standup
3
events 1500 | grep Year
New Year, at home
events 1500 | grep review
Room 4
backup setup /mnt/hdb
backups go to /mnt/hdb/SynthOS Backups
mkdir -p /home/bk/w; cd /home/bk; echo one > w/a.txt; echo same > b.txt; echo same > c.txt; echo made-\$(ls | grep -c t)
made-2
cd; backup only /home/bk; echo only-\$(backup only)
only-/home/bk
echo first-\$(backup now | grep -c "2 copied")
first-1
backup files latest bk
-  w/
echo two > /home/bk/w/a.txt; sleep 1; echo second-\$(backup now | grep -c ", 1 copied")
second-1
rm -r /home/bk/w; backup restore 2 bk/w
1 file restored
echo a-\$(cat /home/bk/w/a.txt)
a-one
backup restore latest bk/w/a.txt --to /tmp; echo b-\$(cat /tmp/a.txt)
b-two
echo hist-\$(backup history /home/bk/w/a.txt | grep -c "backup restore")
hist-2
cd "/mnt/hdb/SynthOS Backups/snapshots"; pwd
/mnt/hdb/SynthOS Backups/snapshots
for n in 2025-01-06-100000 2025-01-07-100000; cp \$(ls | tail -n 1) \$n; end; echo snaps-\$(ls | grep -c 0)
snaps-4
for n in 2026-11-01-100000 2026-11-01-120000; cp \$(ls | tail -n 1) \$n; end; echo snaps-\$(ls | grep -c 0)
snaps-6
cd; sleep 1; backup now >/dev/null; echo kept-\$(backup list | grep -c 0)
kept-5
echo oldest-\$(backup files 5 bk | grep -c txt)
oldest-2
smb connect //10.0.2.2:$smbport/public --user alice --password wonderland
//10.0.2.2:$smbport/public is at /mnt/public
cat /mnt/public/readme.txt
hello from the server
echo top-\$(ls /mnt/public | grep -c -v nothing-like-this)
top-2
echo big-\$(sha256sum /mnt/public/Docs/big.bin)
big-ff41b7e9cc397e9de1484b9ba8bd73b47c1bdfbc363d738bde401789cca5ef56
echo written > /mnt/public/new.txt; mkdir /mnt/public/Dir2; mv /mnt/public/new.txt /mnt/public/Dir2/n.txt; ls /mnt/public/Dir2
n.txt
echo moved-\$(cat /mnt/public/Dir2/n.txt)
moved-written
cp /mnt/public/Docs/big.bin /tmp/b.bin; cp /tmp/b.bin /mnt/public/Dir2/c.bin; echo copy-\$(sha256sum /mnt/public/Dir2/c.bin)
copy-ff41b7e9cc397e9de1484b9ba8bd73b47c1bdfbc363d738bde401789cca5ef56
rm -r /mnt/public/Dir2; echo gone-\$(ls /mnt/public | grep -c Dir2)
gone-0
smb shares //10.0.2.2:$smbport --user alice --password wonderland | grep everyone
public               disk     Files for everyone
net use //10.0.2.2:$smbport2/public wrong /user:alice
the user name or password is wrong
net use '\\\\10.0.2.2:$smbport2\\public' wonderland '/user:WORKGROUP\alice' /persistent:yes
//10.0.2.2:$smbport2/public is at /mnt/public-2
echo two-\$(cat /mnt/public-2/readme.txt); echo drives-\$(smb | grep -c /mnt/public)
drives-2
net use /mnt/public-2 /delete; smb disconnect public; echo left-\$(ls /mnt | grep -c public)-\$(smb | grep -c saved)
left-0-0
EOF
if [ "$NO_WIN32" = 1 ]; then
    awk 'NR % 2 == 1 { cmd = $0; next }
         cmd !~ /(^|[ ;|(])(win[a-z0-9]+|w32ps|hello64u?|cpp64|dll64|himem64|dwrite64|d3d64|audio64|spawn64|sock6|mf64|menu64|time64|proc64|sys64|kdrv64|kdrvhw64|kpnp64|kdxg64|kmdf64|ksys64|kflt64|knet64|kwfp64|kvio64|kusb64|khid64|khidusb64|xinput64|monitor64|tpio64|pty64|k32more64|msiexec|reg|start)( |$)|C:\/|config w32|autostart remove/ { print cmd; print }' \
        "$work/cases" | sed -e 's|^1  /tmp/auto.txt$|  /tmp/auto.txt|' > "$work/cases.native" &&
        mv "$work/cases.native" "$work/cases"
elif [ "$NO_WIN64" = 1 ]; then
    awk 'NR % 2 == 1 { cmd = $0; next }
         cmd !~ /(^|[ ;|(])(hello64u?|cpp64|dll64|himem64|dwrite64|d3d64|audio64|spawn64|sock6|mf64|winnet64|menu64|time64|proc64|sys64|kdrv64|kdrvhw64|kpnp64|kdxg64|kmdf64|ksys64|kflt64|knet64|kwfp64|kvio64|kusb64|khid64|khidusb64|xinput64|monitor64|tpio64|pty64|k32more64)( |$)|wininst \| grep wow|w32wow64/ { print cmd; print }' \
        "$work/cases" > "$work/cases.native" && mv "$work/cases.native" "$work/cases"
fi

awk 'NR % 2 == 1' "$work/cases" > "$work/input"
echo "shutdown" >> "$work/input"

# a second network card leads to an IPv6 router and host (tests/v6peer.py) over a UDP socket
v6port=$((40000 + $$ % 20000))
python3 -I tests/v6peer.py "$v6port" "$((v6port + 1))" >/dev/null 2>&1 &
v6peer=$!
python3 -I tests/wgpeer.py "$wgport" >/dev/null 2>&1 &
v6peer="$v6peer $!"
python3 -I tests/mailserver.py "$mailport" "$((mailport + 1))" >/dev/null 2>&1 &
v6peer="$v6peer $!"
python3 -I tests/davserver.py "$((mailport + 2))" >/dev/null 2>&1 &
v6peer="$v6peer $!"
python3 -I tests/smbserver.py "$smbport" >/dev/null 2>&1 &
v6peer="$v6peer $!"
# a USB serial adapter (QEMU's usb-serial, an FTDI FT232) with a loopback plug: tests/usbecho.py, listening before
# QEMU connects to it
usbport=$((mailport + 5))
python3 -I tests/usbecho.py "$usbport" "$work/usbecho.ready" >/dev/null 2>&1 &
v6peer="$v6peer $!"
# a wired Xbox 360 controller (tests/xpadredir.py through QEMU's usb-redir) holding A, RB, up and the left trigger
padport=$((mailport + 6))
python3 -I tests/xpadredir.py "$padport" "$work/xpad.ready" >/dev/null 2>&1 &
v6peer="$v6peer $!"
for i in $(seq 50); do [ -e "$work/usbecho.ready" ] && [ -e "$work/xpad.ready" ] && break; sleep 0.1; done
# the 64-bit machine gets 96 MB: the update test holds the whole package (over 11 MB) in one piece of the heap, and
# at 64 MB that only just fit, so any new program or USB device on the machine tipped it over
mem=64
[ "$KERNEL64" = 1 ] && mem=96
timeout 300 "$qemu" -drive format=raw,file="$work/disk.img" -drive format=raw,file="$work/fat.img" $foreign -m $mem \
    -device qemu-xhci,id=usb -device usb-kbd,bus=usb.0 -nic user,model=e1000 -display none -serial stdio \
    -chardev socket,id=us,host=127.0.0.1,port=$usbport -device usb-serial,bus=usb.0,chardev=us \
    -chardev socket,id=xp,host=127.0.0.1,port=$padport -device usb-redir,chardev=xp,bus=usb.0 \
    -netdev socket,id=v6,udp=127.0.0.1:$v6port,localaddr=127.0.0.1:$((v6port + 1)) \
    -device e1000,netdev=v6,mac=52:54:00:12:34:57 -device edu \
    -netdev user,id=vn,net=10.0.3.0/24 -device virtio-net-pci,netdev=vn,mac=52:54:00:12:34:58 < "$work/input" > "$work/output" 2>&1
kill $v6peer 2>/dev/null

[ -n "$server" ] && kill $server 2>/dev/null
[ -n "$ovpn" ] && kill $ovpn 2>/dev/null
if [ -n "$ikesrv" ]; then
    kill $ikesrv 2>/dev/null
    for i in $(seq 40); do pgrep -x charon-systemd >/dev/null || break; sleep 0.25; done
fi

pass=0
fail=0
while IFS= read -r command && IFS= read -r expected; do
    if grep -qF -- "$expected" "$work/output"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        printf '  FAIL  %s\n        expected: %s\n' "$command" "$expected"
    fi
done < "$work/cases"

if command -v mdir >/dev/null && ! mdir -i "$work/fat.img" "::/My Folder" | grep -q "Mixed Case.txt"; then
    fail=$((fail + 1))
    echo "  FAIL  FAT image written by SynthOS is not readable on the host"
fi

# what SynthOS wrote to the exFAT and NTFS volumes must pass checks as careful as fsck's and chkdsk's
if [ -n "$foreign" ] && ! python3 -I tests/exfatcheck.py "$work/foreign.img" > "$work/exfat.txt"; then
    fail=$((fail + 1))
    echo "  FAIL  the exFAT volume after writing:"
    cat "$work/exfat.txt"
fi
if [ -n "$foreign" ] && ! python3 -I tests/ntfscheck.py "$work/foreign.img" > "$work/ntfs.txt"; then
    fail=$((fail + 1))
    echo "  FAIL  the NTFS volume after writing:"
    cat "$work/ntfs.txt"
fi

# what was written into the encrypted volume must not be on the disk as it is
if [ -n "$foreign" ] && grep -q inside "$work/spare.img"; then
    fail=$((fail + 1))
    echo "  FAIL  plain text on the encrypted drive"
fi

# program threads on several processors (arch/x86/64/apthread.c): a boot of its own, with four of them
if [ "$KERNEL64" = 1 ] && [ "$NO_WIN32" != 1 ]; then
    programs="smp32"
    [ "$NO_WIN64" != 1 ] && programs="smp64 smp32"
    cp "$image" "$work/smp.img"
    { for p in $programs; do printf '%s\n%s crash\n' "$p" "$p"; done; printf 'config w32smp off\nsmp32\nshutdown\n'; } |
        timeout 300 "$qemu" -drive format=raw,file="$work/smp.img" -m 256 -smp 4 -display none -serial stdio \
            > "$work/smp.out" 2>&1
    {
        for p in $programs; do
            printf '%s\n' "$p processors=4 used=" "$p ran on several processors" "$p computed right" \
                "$p shared locked=1800 atomic=5400 memory=right" "$p locked=8000 tls, ids and last errors right" \
                "$p written=2000 clocks, fls, shared locks and heap right" \
                "$p crowd of 24 ran=24" "$p thread stopped=1 resumed=1 ended=1 code=5" "$p leaving" \
                "$p.exe: crashed: access violation"
        done
        echo "smp32 processors=1 used=1"
    } > "$work/smp.expect"
    missing=0
    while IFS= read -r expected; do
        if grep -qF -- "$expected" "$work/smp.out"; then
            pass=$((pass + 1))
        else
            fail=$((fail + 1))
            missing=1
            printf '  FAIL  with 4 processors\n        expected: %s\n' "$expected"
        fi
    done < "$work/smp.expect"
    [ "$missing" = 1 ] && cat "$work/smp.out"
fi

if [ "$fail" -ne 0 ]; then
    echo "--- output ---"
    cat "$work/output"
fi
echo "tests: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
