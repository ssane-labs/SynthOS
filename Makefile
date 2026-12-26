#  SynthOS build
#
#  make            build the bootable disk image (build/vga/synthos.img, 64-bit; ARCH=i686 for old PCs)
#  make usb        the image for a USB stick (build/synthos-usb.img)
#  make update     a system update for installed copies (build/synthos-update.sup)
#  make run        boot it in QEMU
#  make test       build a serial-console image and run the automated tests
#  make clean      remove build output

include config.mk

# The build needs a Linux toolchain (ELF binutils, clang's x32 target, GNU objcopy); in Windows that is WSL. Made
# with Windows tools the 64-bit kernel builds but its Windows subsystem comes out broken.
ifeq ($(OS),Windows_NT)
ifneq ($(SYNTH_ALLOW_WINDOWS_HOST),1)
$(error Build SynthOS in Linux or WSL (wsl --install, then INSTRUCTIONS.md section 2), or download the ready images: Releases -> latest)
endif
endif

BUILD    ?= build
# the 64-bit kernel by default; ARCH=i686 builds the 32-bit one for old PCs (i486 and up: build/vga32, build/serial32,
# build/synthos-usb32.img)
ARCH     ?= x86_64
X64      := $(filter x86_64,$(ARCH))
SUFFIX   := $(if $(X64),,32)
OUT      := $(BUILD)/$(if $(SERIAL),serial,vga)$(SUFFIX)
IMAGE    := $(OUT)/synthos.img

ifneq ($(X64),)
ifneq ($(shell command -v x86_64-elf-gcc 2>/dev/null),)
CROSS    ?= x86_64-elf-
endif
W32 ?= 1
ifneq ($(W32),1)
CONFIG_WIN32 := 0
CONFIG_DEFINES := $(subst -DCONFIG_WIN32=1,-DCONFIG_WIN32=0,$(CONFIG_DEFINES))
endif
else ifneq ($(shell command -v i686-elf-gcc 2>/dev/null),)
CROSS    ?= i686-elf-
endif

CC        = $(CROSS)gcc
LD        = $(CROSS)ld
OBJCOPY   = $(CROSS)objcopy
NASM     ?= nasm
HOSTCC   ?= cc
QEMU     ?= qemu-system-x86_64
QEMU_SOUND ?= -audiodev none,id=snd -device intel-hda -device hda-duplex,audiodev=snd

ifneq ($(X64),)
ARCH_FLAGS := $(if $(CROSS),,-m64) -march=x86-64 -mno-red-zone -mcmodel=small -mno-sse -mno-mmx -mno-80387
else
ARCH_FLAGS := $(if $(CROSS),,-m32) -march=i486 -mtune=i686 -mno-sse -mno-mmx -mno-80387
endif
CFLAGS := $(ARCH_FLAGS) -std=gnu11 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
          -fno-pic -fno-pie -fno-strict-aliasing -fno-tree-loop-distribute-patterns \
          -fno-asynchronous-unwind-tables -fno-omit-frame-pointer \
          -Wall -Wextra -Wno-override-init -Wno-unused-parameter \
          -Iinclude $(CONFIG_DEFINES) $(if $(SERIAL),-DCONFIG_SERIAL_CONSOLE)
# the 64-bit kernel runs at 0xb0100000, above what -mcmodel=small reaches with absolute addresses: position
# independent code keeps every access RIP-relative
ifneq ($(X64),)
CFLAGS := $(filter-out -fno-pic -fno-pie,$(CFLAGS)) -fpie
endif
LDFLAGS := $(if $(CROSS),,$(if $(X64),-m elf_x86_64 -z max-page-size=4096 -no-pie --no-relax,-m elf_i386)) -nostdlib \
           -T arch/x86/$(if $(X64),64/)linker.ld $(shell $(LD) --help 2>/dev/null | grep -q no-warn-rwx && echo --no-warn-rwx-segments)
HOSTCFLAGS := -std=gnu11 -O2 -Wall -Wextra -Iinclude -DSYNTH_TOOL

KERNEL_SRC := $(shell find kernel -name '*.c') $(wildcard arch/x86/*.c)
ifneq ($(X64),)
KERNEL_SRC := $(filter-out arch/x86/cpu.c arch/x86/paging.c arch/x86/libgcc.c,$(KERNEL_SRC)) \
              $(wildcard arch/x86/64/*.c)
endif
ifeq ($(CONFIG_DOS),0)
KERNEL_SRC := $(filter-out kernel/dos/%,$(KERNEL_SRC))
endif
ifeq ($(CONFIG_SXVM),0)
KERNEL_SRC := $(filter-out kernel/vm/%,$(KERNEL_SRC))
endif
ifeq ($(CONFIG_WIN32),0)
KERNEL_SRC := $(filter-out kernel/win32/%,$(KERNEL_SRC))
endif
ifeq ($(CONFIG_GUI),0)
KERNEL_SRC := $(filter-out kernel/gui/%,$(KERNEL_SRC))
endif
ifeq ($(CONFIG_EDITOR),0)
KERNEL_SRC := $(filter-out kernel/apps/edit.c,$(KERNEL_SRC))
endif
# apps outside the kernel image (kernel/gui/module.c): position-independent objects linked against this kernel's
# symbols, put in a second ramdisk (/system/apps/*.sxm) after the system files
MOD_SRC    := $(if $(filter 0,$(CONFIG_GUI)),,$(wildcard kernel/gui/optional/*.c))
MOD_SRC    := $(if $(X64),$(MOD_SRC),$(filter-out kernel/gui/optional/gpu3d_fp.c,$(MOD_SRC))) # the 3D pipeline is 64-bit
KERNEL_SRC := $(filter-out kernel/gui/optional/%,$(KERNEL_SRC))
MOD_BIN    := $(MOD_SRC:kernel/gui/optional/%.c=$(OUT)/modules/system/apps/%.sxm)
KERNEL_ASM := arch/x86/entry.asm arch/x86/isr.asm arch/x86/win32.asm arch/x86/long.asm
ifneq ($(X64),)
KERNEL_ASM := arch/x86/64/entry.asm arch/x86/64/isr.asm arch/x86/64/apthunk.asm $(if $(filter 1,$(W32)),arch/x86/64/win32.asm arch/x86/64/w64.asm)
endif
NASM_OBJ   := $(if $(X64),elf64,elf32)
KERNEL_OBJ := $(KERNEL_SRC:%.c=$(OUT)/obj/%.o) $(KERNEL_ASM:%.asm=$(OUT)/obj/%.o) $(OUT)/obj/biosblob.o \
              $(if $(and $(X64),$(filter 1,$(W32))),$(OUT)/obj/x32/fmt.o)

SX_SRC   := $(wildcard programs/sx/*.sasm)
SX_BIN   := $(SX_SRC:programs/sx/%.sasm=$(BUILD)/rootfs/bin/%.sx)
DOS_SRC  := $(wildcard programs/dos/*.asm)
EXE_SRC  := $(wildcard programs/dos/exe/*.asm)
DOS_BIN  := $(DOS_SRC:programs/dos/%.asm=$(BUILD)/rootfs/dos/%.com) $(EXE_SRC:programs/dos/exe/%.asm=$(BUILD)/rootfs/dos/%.exe)
W32CC    ?= $(shell command -v i686-w64-mingw32-gcc 2>/dev/null)
W32CXX   ?= $(if $(W32CC),$(W32CC:%gcc=%g++))
W32_SRC  := $(wildcard programs/win32/*.c programs/win32/*.cpp)
W32_DLL  := $(patsubst programs/win32/dll/%.c,$(BUILD)/rootfs/apps/%.dll,$(wildcard programs/win32/dll/*.c))
W32_BIN  := $(patsubst programs/win32/%,$(BUILD)/rootfs/apps/%.exe,$(basename $(W32_SRC))) $(W32_DLL)
MSVC_SRC := $(wildcard programs/win32/msvc/*.cpp)
W32_BIN  += $(MSVC_SRC:programs/win32/msvc/%.cpp=$(BUILD)/rootfs/apps/%.exe)
CLANG    ?= $(shell command -v clang 2>/dev/null)
LLDLINK  ?= $(shell command -v lld-link 2>/dev/null)
DLLTOOL  ?= $(shell command -v llvm-dlltool 2>/dev/null)
W64CC    ?= $(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null)
W64CXX   ?= $(shell command -v x86_64-w64-mingw32-g++ 2>/dev/null)
W64_SRC  := $(wildcard programs/win64/*.c programs/win64/*.cpp)
W32_BIN  += $(patsubst programs/win64/%,$(BUILD)/rootfs/apps/%.exe,$(basename $(W64_SRC))) $(BUILD)/rootfs/apps/hello64u.exe
ROOTFS_SRC := $(shell find rootfs -type f)

TOOLS := $(BUILD)/tools/mkrd $(BUILD)/tools/sasm
SASM_SRC := tools/sasm.c kernel/vm/asm.c kernel/vm/opcodes.c kernel/lib/strutil.c kernel/lib/fmt.c

.DELETE_ON_ERROR:
.PHONY: all run run-serial run-uefi test test-hw test-ai test-crypto test-touch test-nvbios test-edid fuzz test-gpu test-virgl clean tools programs usb windows update
all: $(IMAGE)

ESP_LBA     := 8192
ESP_SECTORS := 24576
SYSTEM_SECTORS := $(shell echo $$(( $(ESP_LBA) + $(ESP_SECTORS) )))

# The desktop image carries its browser as a bundle after the system area; the first boot unpacks it into
# /home/apps/<name>. The 64-bit image takes the Obscura engine (Rust + V8, Apache-2.0), the 32-bit one Chromium (its
# own 32-bit Windows snapshot, BSD-licensed): Obscura is a 64-bit program. BUNDLE=0 or no network leaves it out.
CHROMIUM_REV ?= 1721499
OBSCURA_VER  ?= 0.2.2
# what the downloads must hash to (checked before they go into an image); another revision or version needs its own
CHROMIUM_SHA256 ?= $(if $(filter 1721499,$(CHROMIUM_REV)),d5abe94ac0d3ba1b5b1a3b40e3046a65a1f74107be43227c800eeeadde3721cf)
OBSCURA_SHA256  ?= $(if $(filter 0.2.2,$(OBSCURA_VER)),db5a3c951f7172eb8f25e6d71bd7120c7128f70f6daed55a6cc4caaabe1674d6)
BROWSER      ?= $(if $(filter i686,$(ARCH)),chromium,obscura)
BUNDLE       ?= $(if $(SERIAL),0,1)
BUNDLE_NAME  := $(if $(filter obscura,$(BROWSER)),obscura-$(OBSCURA_VER),chromium-$(CHROMIUM_REV))
BUNDLE_FILE  := $(if $(filter 1,$(BUNDLE)),$(BUILD)/cache/$(BUNDLE_NAME).bundle)
BUNDLE_SECTORS = $(if $(BUNDLE_FILE),$(shell echo $$(( $$(stat -c %s $(BUNDLE_FILE) 2>/dev/null || echo 0) / 512 ))),0)
DISK_SECTORS   = $(if $(filter 0,$(BUNDLE_SECTORS)),$(IMAGE_SECTORS),$(shell echo $$(( $(SYSTEM_SECTORS) + $(BUNDLE_SECTORS) + 4194304 ))))

$(BUILD)/cache/chrome-win-$(CHROMIUM_REV).zip:
	@mkdir -p $(@D)
	@echo "  FETCH   Chromium $(CHROMIUM_REV) (32-bit Windows snapshot)"
	@if curl -fsSL --retry 3 -o $@.part https://commondatastorage.googleapis.com/chromium-browser-snapshots/Win/$(CHROMIUM_REV)/chrome-win.zip; then \
	    if [ -z "$(CHROMIUM_SHA256)" ] || echo "$(CHROMIUM_SHA256)  $@.part" | sha256sum -c --quiet -; then mv $@.part $@; \
	    else rm -f $@.part; echo "Chromium $(CHROMIUM_REV) does not match its SHA-256: not using it"; exit 1; fi; \
	else rm -f $@.part; echo "  SKIP    no network: the image goes without Chromium"; : > $@; fi

$(BUILD)/cache/chromium-$(CHROMIUM_REV).bundle: $(BUILD)/cache/chrome-win-$(CHROMIUM_REV).zip tools/mkbundle.py
	@if [ -s $< ]; then python3 -I tools/mkbundle.py $< $@ "Chromium" chrome-win/ _tests.exe; else : > $@; fi

$(BUILD)/cache/obscura-$(OBSCURA_VER).zip:
	@mkdir -p $(@D)
	@echo "  FETCH   Obscura $(OBSCURA_VER) (64-bit Windows engine)"
	@if curl -fsSL --retry 3 -o $@.part https://github.com/h4ckf0r0day/obscura/releases/download/v$(OBSCURA_VER)/obscura-x86_64-windows.zip; then \
	    if [ -z "$(OBSCURA_SHA256)" ] || echo "$(OBSCURA_SHA256)  $@.part" | sha256sum -c --quiet -; then mv $@.part $@; \
	    else rm -f $@.part; echo "Obscura $(OBSCURA_VER) does not match its SHA-256: not using it"; exit 1; fi; \
	else rm -f $@.part; echo "  SKIP    no network: the image goes without Obscura"; : > $@; fi

$(BUILD)/cache/obscura-$(OBSCURA_VER).bundle: $(BUILD)/cache/obscura-$(OBSCURA_VER).zip tools/mkbundle.py
	@if [ -s $< ]; then python3 -I tools/mkbundle.py $< $@ "Obscura" ""; else : > $@; fi
EFICC       ?= $(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null)
HAVE_ESP    := $(and $(shell command -v mkfs.fat 2>/dev/null),$(shell command -v mcopy 2>/dev/null))

$(IMAGE): $(OUT)/stage1.bin $(OUT)/stage2.bin $(OUT)/kernel.bin $(if $(HAVE_ESP),$(OUT)/esp.img) $(BUNDLE_FILE)
	@echo "  IMAGE   $@"
	@$(if $(HAVE_ESP),,test $$(( $$(wc -c < $(OUT)/kernel.bin) / 512 + 17 )) -le $(ESP_LBA) || (echo "the kernel needs the EFI partition, and making it needs mkfs.fat and mcopy:"; \
	    echo "install dosfstools and mtools (apt install dosfstools mtools, dnf install dosfstools mtools, pacman -S dosfstools mtools)"; exit 1))
	@cat $(OUT)/stage1.bin $(OUT)/stage2.bin $(OUT)/kernel.bin > $@
	@dd if=/dev/zero of=$@ bs=512 count=0 seek=$(DISK_SECTORS) 2>/dev/null
	@if [ -s "$(BUNDLE_FILE)" ]; then dd if=$(BUNDLE_FILE) of=$@ bs=1M oflag=seek_bytes seek=$$(($(SYSTEM_SECTORS) * 512)) conv=notrunc,sparse 2>/dev/null; fi
ifneq ($(HAVE_ESP),)
	@dd if=$(OUT)/esp.img of=$@ bs=512 seek=$(ESP_LBA) conv=notrunc 2>/dev/null
	@echo "  ready   $@ ($$(( $$(wc -c < $(OUT)/kernel.bin) / 1024 )) KB kernel, BIOS + UEFI)"
else
	@echo "  ready   $@ ($$(( $$(wc -c < $(OUT)/kernel.bin) / 1024 )) KB kernel, BIOS only: install dosfstools and mtools for UEFI)"
endif

# Secure Boot: the loader on the EFI partition carries the SHA-256 of its kernel and is signed with the key in
# $(SB_DIR) (made on the first build, kept across "make clean"); \SYNTHOS\synthos-key.cer next to the kernel is the
# certificate to enroll (docs/INSTALL.md): a long lower-case name, since MokManager wants ".cer" and some firmware
# cannot lower-case the 8.3 name. SB_KEY/SB_CERT pick another key, SB=0 leaves the loader unsigned.
SB_DIR      ?= keys
SB_KEY      ?= $(SB_DIR)/db.key
SB_CERT     ?= $(SB_DIR)/db.crt
SB          ?= $(if $(and $(shell command -v openssl 2>/dev/null),$(shell python3 -c 'import cryptography' 2>/dev/null && echo y)),1,0)

$(SB_DIR)/db.key:
	@mkdir -p $(@D)
	@echo "  KEYGEN  $(SB_DIR) (Secure Boot signing key, keep it private)"
	@openssl req -new -x509 -newkey rsa:2048 -nodes -sha256 -days 3650 -subj "/CN=SynthOS Secure Boot $$(hostname)/" \
	    -keyout $(SB_DIR)/db.key -out $(SB_DIR)/db.crt 2>/dev/null

$(OUT)/BOOTX64.EFI: $(BUILD)/efi/BOOTX64.EFI $(OUT)/kernel.bin tools/sbsign.py $(if $(filter 1,$(SB)),$(SB_KEY))
	@echo "  SIGN    $@$(if $(filter 1,$(SB)),, (sealed, not signed))"
	@python3 -I tools/sbsign.py $(if $(filter 1,$(SB)),--key $(SB_KEY) --cert $(SB_CERT)) --seal $(OUT)/kernel.bin $< $@
	@$(if $(filter 1,$(SB)),openssl x509 -in $(SB_CERT) -outform DER -out $(OUT)/SYNTHOS.CER,rm -f $(OUT)/SYNTHOS.CER)

# shim: the first stage that firmware with Microsoft's keys starts under Secure Boot (Ubuntu's build, signed by
# Microsoft, BSD-licensed). It starts the SynthOS loader (grubx64.efi next to it) once the SynthOS key is in its
# MOK list; MokManager (mmx64.efi) adds the key on the first start, so the firmware settings stay as they are.
# SHIM=0 or no network: the loader alone is BOOTX64.EFI.
SHIM_DEB    := shim-signed_1.58+15.8-0ubuntu1_amd64.deb
SHIM_SHA256 := ba9b5d80e5d886c30664f2bebfb5c2fcce3b9b40f16fc46cba49c19a91c8059c
SHIM        ?= 1
SHIM_DIR    := $(BUILD)/cache/shim
SHIM_FILES  := $(if $(filter 1,$(SHIM)),$(SHIM_DIR)/stamp)

$(SHIM_DIR)/stamp:
	@mkdir -p $(@D)
	@echo "  FETCH   shim (Microsoft-signed first stage for Secure Boot)"
	@if curl -fsSL --retry 3 -o $(@D)/$(SHIM_DEB) http://archive.ubuntu.com/ubuntu/pool/main/s/shim-signed/$(SHIM_DEB) \
	    && echo "$(SHIM_SHA256)  $(@D)/$(SHIM_DEB)" | sha256sum -c --quiet - \
	    && python3 -I tools/debfiles.py $(@D)/$(SHIM_DEB) $(@D) usr/lib/shim/shimx64.efi.dualsigned=shimx64.efi \
	       usr/lib/shim/mmx64.efi usr/share/doc/shim-signed/copyright=SHIM.TXT; then : > $@; \
	else rm -f $(@D)/shimx64.efi; echo "  SKIP    no shim: Secure Boot needs the key in the firmware"; : > $@; fi

$(OUT)/esp.img: $(OUT)/kernel.bin $(OUT)/BOOTX64.EFI $(SHIM_FILES)
	@echo "  ESP     $@"
	@rm -f $@
	@mkfs.fat -F 16 -n SYNTHOS -C $@ $$(( $(ESP_SECTORS) / 2 )) >/dev/null
	@mmd -i $@ ::/EFI ::/EFI/BOOT ::/SYNTHOS
	@if [ -s $(SHIM_DIR)/shimx64.efi ] && [ -n "$(SHIM_FILES)" ]; then \
	    mcopy -i $@ $(SHIM_DIR)/shimx64.efi ::/EFI/BOOT/BOOTX64.EFI; \
	    mcopy -i $@ $(SHIM_DIR)/mmx64.efi ::/EFI/BOOT/mmx64.efi; \
	    mcopy -i $@ $(OUT)/BOOTX64.EFI ::/EFI/BOOT/grubx64.efi; \
	    mcopy -i $@ $(SHIM_DIR)/SHIM.TXT ::/SYNTHOS/SHIM.TXT; \
	else mcopy -i $@ $(OUT)/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI; fi
	@mcopy -i $@ $(OUT)/kernel.bin ::/SYNTHOS/KERNEL.BIN
	@if [ -f $(OUT)/SYNTHOS.CER ]; then mcopy -i $@ $(OUT)/SYNTHOS.CER ::/SYNTHOS/synthos-key.cer; fi

$(BUILD)/efi/BOOTX64.EFI: arch/x86/efi/loader.c arch/x86/efi/trampoline.asm arch/x86/efi/blob.asm
	@mkdir -p $(@D)
ifneq ($(EFICC),)
	@echo "  EFI     $@"
	@$(NASM) -f bin -o $(BUILD)/efi/trampoline.bin arch/x86/efi/trampoline.asm
	@$(NASM) -f win64 -DTRAMPOLINE_FILE='"$(BUILD)/efi/trampoline.bin"' -o $(BUILD)/efi/blob.o arch/x86/efi/blob.asm
	@$(EFICC) -std=gnu11 -O2 -Wall -Wextra -ffreestanding -fno-stack-protector -fshort-wchar -mno-red-zone \
	    -nostdlib -shared -Wl,--subsystem,10 -e efi_main -o $@ arch/x86/efi/loader.c $(BUILD)/efi/blob.o
	@mkdir -p arch/x86/efi/prebuilt && cp $@ arch/x86/efi/prebuilt/
else
	@echo "  COPY    arch/x86/efi/prebuilt/BOOTX64.EFI"
	@cp arch/x86/efi/prebuilt/BOOTX64.EFI $@
endif

# The partition table depends on the bundle and disk size: rebuild stage1 whenever they change.
$(OUT)/layout.txt: $(BUNDLE_FILE) FORCE
	@mkdir -p $(@D)
	@echo "$(DISK_SECTORS) $(BUNDLE_SECTORS)" | cmp -s - $@ || echo "$(DISK_SECTORS) $(BUNDLE_SECTORS)" > $@

$(OUT)/stage1.bin: arch/x86/boot/stage1.asm arch/x86/boot/layout.inc config.mk $(OUT)/layout.txt
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f bin -Iarch/x86/boot/ -DIMAGE_SECTORS=$(DISK_SECTORS) -DBUNDLE_SECTORS=$(BUNDLE_SECTORS) $(BOOT_DEFS) -o $@ $<

$(OUT)/stage2.bin: arch/x86/boot/stage2.asm arch/x86/boot/layout.inc
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f bin -Iarch/x86/boot/ $(BOOT_DEFS) -o $@ $<

$(OUT)/kernel.bin: $(OUT)/kernel.elf $(BUILD)/ramdisk.bin $(OUT)/modules.bin $(BUILD)/tools/mkrd
	@$(OBJCOPY) -O binary $< $(OUT)/image.bin
	@$(BUILD)/tools/mkrd --kernel $(OUT)/image.bin $@ $(BUILD)/ramdisk.bin $(OUT)/modules.bin

MODCFLAGS := $(filter-out -fno-pic -fno-pie -fpie -O2,$(CFLAGS)) -Os -fPIC -fno-plt -fvisibility=hidden -DSYNTH_MODULE -Wa,-mrelax-relocations=no
MODLDFLAGS := $(if $(CROSS),,$(if $(X64),-m elf_x86_64,-m elf_i386)) $(if $(X64),--no-relax) -nostdlib -shared -Bsymbolic -z max-page-size=4096 \
              -z norelro -z noseparate-code -s --version-script=tools/module.ver --hash-style=sysv $(shell $(LD) --help 2>/dev/null | grep -q no-warn-rwx && echo --no-warn-rwx-segments)

$(OUT)/obj/optional/%.o: kernel/gui/optional/%.c
	@mkdir -p $(@D)
	@echo "  CC      $< (module)"
	@$(CC) $(MODCFLAGS) -MMD -MP -c $< -o $@

$(OUT)/modules/system/apps/%.sxm: $(OUT)/obj/optional/%.o $(OUT)/kernel.elf tools/modcheck.py tools/module.ver
	@mkdir -p $(@D)
	@echo "  LD      $@"
	@$(LD) $(MODLDFLAGS) --just-symbols=$(OUT)/kernel.elf -e synth_module_app -o $@ $<
	@python3 -I tools/modcheck.py $@

.SECONDARY: $(MOD_SRC:kernel/gui/optional/%.c=$(OUT)/obj/optional/%.o)

$(OUT)/modules.bin: $(MOD_BIN) $(BUILD)/tools/mkrd
	@mkdir -p $(OUT)/modules
	@$(BUILD)/tools/mkrd $(OUT)/modules $@ >/dev/null

$(OUT)/kernel.elf: $(KERNEL_OBJ) arch/x86/$(if $(X64),64/)linker.ld
	@echo "  LD      $@"
	@$(if $(X64),$(if $(filter 1,$(W32)),python3 -I tools/w32sigcheck.py $(wildcard $(OUT)/obj/kernel/win32/*.sig.h $(OUT)/obj/kernel/win32/*/*.sig.h)))
	@$(if $(X64),$(if $(filter 1,$(W32)),python3 -I tools/x32abicheck.py))
	@$(LD) $(LDFLAGS) -o $@ $(KERNEL_OBJ)

$(OUT)/obj/%_fp.o: CFLAGS += $(if $(X64),-msse -msse2 -mfpmath=sse,-m80387 -mfpmath=387)
$(OUT)/obj/optional/%_fp.o: MODCFLAGS += $(if $(X64),-msse -msse2 -mfpmath=sse,-m80387 -mfpmath=387)
# The 64-bit kernel's Windows subsystem is x32 code (64-bit mode, 4-byte pointers and longs: the structure layouts
# 32-bit programs use), built by clang and turned into ELF64 objects. Every source gets its call gate signatures
# (tools/w32sig.py) appended; references to the few kernel functions whose pointer or size_t out-parameters differ
# go to arch/x86/64/w32abi.c, and formatting uses an x32 copy of kernel/lib/fmt.c.
ifneq ($(X64),)
X32CFLAGS := --target=x86_64-linux-gnux32 -std=gnu11 -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-pic \
             -fno-pie -mno-red-zone -mcmodel=small -mno-sse -mno-mmx -mno-80387 -fno-strict-aliasing \
             -fno-asynchronous-unwind-tables -fno-omit-frame-pointer -ftrivial-auto-var-init=zero -fms-extensions \
             -Wno-microsoft -Wall -Wextra -Wno-override-init -Wno-unused-parameter -Wno-initializer-overrides \
             -Wno-missing-braces -Wno-deprecated-non-prototype -Iinclude $(CONFIG_DEFINES) $(if $(SERIAL),-DCONFIG_SERIAL_CONSOLE)
W32SIG_CC := clang -std=gnu11 -ffreestanding -fno-builtin -fms-extensions -Iinclude $(CONFIG_DEFINES) \
             $(if $(SERIAL),-DCONFIG_SERIAL_CONSOLE)
ifeq ($(filter 1,$(W32)),1)
ifeq ($(shell echo 'int x;' | clang --target=x86_64-linux-gnux32 -x c -c -o /dev/null - 2>/dev/null && echo ok),)
$(error The 64-bit kernel needs clang with the x32 target for its Windows subsystem (or W32=0, or ARCH=i686))
endif
ifeq ($(shell objcopy --info 2>/dev/null | grep -c elf32-x86-64),0)
$(error The 64-bit kernel needs GNU objcopy that knows elf32-x86-64 (binutils), not llvm-objcopy)
endif
endif
$(OUT)/obj/kernel/win32/%_fp.o: X32CFLAGS += -msse -msse2 -mfpmath=sse -m80387
$(OUT)/obj/kernel/win32/%.o: kernel/win32/%.c tools/w32sig.py arch/x86/64/x32.syms
	@mkdir -p $(@D)
	@echo "  CC      $< (x32)"
	@python3 -I tools/w32sig.py $< $(@:.o=.sig.h) $(W32SIG_CC)
	@printf '#include "%s"\n#include "%s"\n' "$(abspath $<)" "$(abspath $(@:.o=.sig.h))" > $(@:.o=.wrap.c)
	@clang $(X32CFLAGS) -MMD -MP -MT $@ -MF $(@:.o=.d) -c $(@:.o=.wrap.c) -o $(@:.o=.x32.o)
	@objcopy -I elf32-x86-64 -O elf64-x86-64 --redefine-syms=arch/x86/64/x32.syms $(@:.o=.x32.o) $@
$(OUT)/obj/x32/fmt.o: kernel/lib/fmt.c arch/x86/64/x32.syms
	@mkdir -p $(@D)
	@echo "  CC      $< (x32)"
	@clang $(X32CFLAGS) -MMD -MP -MT $@ -MF $(@:.o=.d) -c $< -o $(@:.o=.x32.o)
	@objcopy -I elf32-x86-64 -O elf64-x86-64 --redefine-syms=arch/x86/64/x32.syms $(@:.o=.x32.o) $@
endif
$(OUT)/obj/kernel/win32/%.o: CFLAGS += -Os
# desktop code that runs on clicks, not per frame: small rather than fast (the 32-bit kernel must stay below 3.5 MiB)
GUI_SMALL := $(addprefix $(OUT)/obj/kernel/gui/,widgets.o widgetkinds.o control.o screenshot.o mission.o notify.o \
             dockpeek.o setup.o lock.o spotlight.o picker.o installed.o autostart.o wallnet.o quicklook.o appstate.o \
             sysupdate.o progress.o focus.o session.o aiconf.o clipboard.o module.o)
CORE_SMALL := $(addprefix $(OUT)/obj/kernel/,core/install.o core/update.o core/recovery.o core/store.o core/rules.o \
              core/timeline.o core/trash.o core/power.o acpi/aml.o fs/versions.o net/wfp.o) $(OUT)/obj/arch/x86/e1000.o $(OUT)/obj/arch/x86/realtek.o $(OUT)/obj/arch/x86/acpi.o $(OUT)/obj/arch/x86/virtio_gpu.o
$(OUT)/obj/kernel/gui/apps/%.o $(OUT)/obj/kernel/cmds/%.o $(OUT)/obj/kernel/shell/%.o $(GUI_SMALL) $(CORE_SMALL): \
    CFLAGS += -Os
# the 32-bit kernel: the desktop and the Dock small too, to keep room under 3.5 MiB for compiler differences
ifeq ($(X64),)
$(addprefix $(OUT)/obj/kernel/gui/,desktop.o dock.o): CFLAGS += -Os
endif
# the C runtime's hot parts are fast; the rest of it (wrappers the newer runtimes add, time, C++ exceptions) small
$(addprefix $(OUT)/obj/kernel/win32/crt/,crt.o stdio.o stdlib.o format_fp.o math_fp.o): CFLAGS += -O2
$(OUT)/obj/kernel/win32/thread.o $(OUT)/obj/kernel/win32/process.o $(OUT)/obj/kernel/win32/files.o $(OUT)/obj/kernel/win32/pe.o: CFLAGS += -O2

$(OUT)/obj/%.o: %.c
	@mkdir -p $(@D)
	@echo "  CC      $<"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(OUT)/obj/%.o: %.asm
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f $(NASM_OBJ) -o $@ $<

$(OUT)/biosthunk.bin: arch/x86/$(if $(X64),64/)biosthunk.asm
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f bin -o $@ $<

$(OUT)/smpboot.bin: arch/x86/$(if $(X64),64/)smpboot.asm
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f bin -o $@ $<

$(OUT)/obj/biosblob.o: arch/x86/biosblob.asm $(OUT)/biosthunk.bin $(OUT)/smpboot.bin
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f $(NASM_OBJ) -DTHUNK_FILE='"$(OUT)/biosthunk.bin"' -DSMP_FILE='"$(OUT)/smpboot.bin"' -o $@ $<

$(BUILD)/ramdisk.bin: $(BUILD)/tools/mkrd tools/lzmapack.py $(ROOTFS_SRC) $(SX_BIN) $(DOS_BIN) $(W32_BIN) $(wildcard programs/sx/*)
	@mkdir -p $(BUILD)/rootfs
	@for d in system etc docs home; do rm -rf "$(BUILD)/rootfs/$$d"; done
	@cp -r rootfs/. $(BUILD)/rootfs/
	@mkdir -p $(BUILD)/rootfs/home/src
	@cp programs/sx/*.sasm programs/sx/*.inc $(BUILD)/rootfs/home/src/
	@$(BUILD)/tools/mkrd --raw $(BUILD)/rootfs $@.raw && python3 -I tools/lzmapack.py $@.raw $@ || $(BUILD)/tools/mkrd $(BUILD)/rootfs $@

$(BUILD)/rootfs/bin/%.sx: programs/sx/%.sasm programs/sx/synth.inc $(BUILD)/tools/sasm
	@mkdir -p $(@D)
	@echo "  SASM    $<"
	@$(BUILD)/tools/sasm -o $@ $<

$(BUILD)/rootfs/dos/%.com: programs/dos/%.asm
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f bin -o $@ $<

$(BUILD)/rootfs/dos/%.exe: programs/dos/exe/%.asm
	@mkdir -p $(@D)
	@echo "  NASM    $<"
	@$(NASM) -f bin -o $@ $<

$(BUILD)/rootfs/apps/windll.exe: $(BUILD)/rootfs/apps/greet.dll

$(BUILD)/rootfs/apps/%.dll: programs/win32/dll/%.c $(wildcard programs/win32/dll/*.def)
	@mkdir -p $(@D)
ifneq ($(W32CC),)
	@echo "  W32CC   $<"
	@$(W32CC) -Os -s -shared -o $@ $< $(wildcard programs/win32/dll/$*.def)
	@mkdir -p programs/win32/prebuilt && cp $@ programs/win32/prebuilt/
else
	@echo "  COPY    programs/win32/prebuilt/$(@F)"
	@cp programs/win32/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/%.exe: programs/win32/%.c
	@mkdir -p $(@D)
ifneq ($(W32CC),)
	@echo "  W32CC   $<"
	@$(if $(wildcard programs/win32/$*.rc),$(W32CC:%gcc=%windres) -O coff -o $(BUILD)/$*.res.o programs/win32/$*.rc)
	@$(W32CC) -Os -s -o $@ $< $(filter %.dll,$^) $(if $(wildcard programs/win32/$*.rc),$(BUILD)/$*.res.o) -lusp10 -lgdi32 -lws2_32 -lwininet -lwinhttp -lurlmon -lcrypt32 -lole32 -loleaut32 -lshell32 -lshlwapi -lcomdlg32 -lcomctl32 -lbcrypt -lsecur32 -lwinmm -lfwpuclnt
	@mkdir -p programs/win32/prebuilt && cp $@ programs/win32/prebuilt/
else
	@echo "  COPY    programs/win32/prebuilt/$(@F)"
	@cp programs/win32/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/smp32.exe: programs/win64/smp64.c # the 32-bit build of the same source

# Programs built the way Microsoft's compiler builds them (MSVC C++ exceptions), with clang and lld-link.
$(BUILD)/rootfs/apps/%.exe: programs/win32/msvc/%.cpp programs/win32/msvc/msvcrt.def
	@mkdir -p $(@D)
ifneq ($(and $(CLANG),$(LLDLINK),$(DLLTOOL)),)
	@echo "  MSVC    $<"
	@$(CLANG) --target=i686-pc-windows-msvc -O1 -fexceptions -fcxx-exceptions -c $< -o $(BUILD)/$*.obj
	@$(DLLTOOL) -k -m i386 -d programs/win32/msvc/msvcrt.def -l $(BUILD)/msvcrt.lib
	@$(LLDLINK) /nologo /entry:start /subsystem:console /nodefaultlib /out:$@ $(BUILD)/$*.obj $(BUILD)/msvcrt.lib
	@mkdir -p programs/win32/prebuilt && cp $@ programs/win32/prebuilt/
else
	@echo "  COPY    programs/win32/prebuilt/$(@F)"
	@cp programs/win32/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/hello64u.exe: programs/win64/hello64.c
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (UCRT)"
	@$(W64CC) -dumpspecs | sed 's/-lmsvcrt/-lucrt/g' > $(BUILD)/ucrt64.specs
	@$(W64CC) -specs=$(BUILD)/ucrt64.specs -D_UCRT -O2 -s -o $@ $< -lws2_32
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/dll64.exe: $(BUILD)/rootfs/apps/tls64.dll

$(BUILD)/rootfs/apps/kdrv64.exe: $(BUILD)/rootfs/apps/synthtst.sys
$(BUILD)/rootfs/apps/kdrvhw64.exe: $(BUILD)/rootfs/apps/synthhw.sys
$(BUILD)/rootfs/apps/kpnp64.exe: $(BUILD)/rootfs/apps/synthpnp.sys
$(BUILD)/rootfs/apps/kdxg64.exe: $(BUILD)/rootfs/apps/synthdxg.sys
$(BUILD)/rootfs/apps/kmdf64.exe: $(BUILD)/rootfs/apps/synthkmdf.sys
$(BUILD)/rootfs/apps/ksys64.exe: $(BUILD)/rootfs/apps/synthsys.sys
$(BUILD)/rootfs/apps/kflt64.exe: $(BUILD)/rootfs/apps/synthflt.sys
$(BUILD)/rootfs/apps/knet64.exe: $(BUILD)/rootfs/apps/synthvnet.sys $(BUILD)/rootfs/apps/synthlwf.sys \
	$(BUILD)/rootfs/apps/synthprot.sys
$(BUILD)/rootfs/apps/kwfp64.exe: $(BUILD)/rootfs/apps/synthwfp.sys
$(BUILD)/rootfs/apps/kvio64.exe: $(BUILD)/rootfs/apps/synthvio.sys
$(BUILD)/rootfs/apps/kusb64.exe: $(BUILD)/rootfs/apps/synthusb.sys
$(BUILD)/rootfs/apps/khid64.exe: $(BUILD)/rootfs/apps/synthhid.sys

# Windows kernel drivers for the driver host (kernel/ntk)
$(BUILD)/rootfs/apps/synthtst.sys $(BUILD)/rootfs/apps/synthhw.sys $(BUILD)/rootfs/apps/synthpnp.sys $(BUILD)/rootfs/apps/synthsys.sys $(BUILD)/rootfs/apps/synthdxg.sys: $(BUILD)/rootfs/apps/%.sys: programs/win64/drv/%.c
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (driver)"
	@$(W64CC) -I/usr/share/mingw-w64/include/ddk -O2 -s -nostdlib -shared -Wl,--subsystem,native \
		-Wl,--entry,DriverEntry -o $@ $< -lntoskrnl -lhal
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

# a USB driver: imports USBD.SYS's descriptor helpers, from mingw's import library
$(BUILD)/rootfs/apps/synthusb.sys: programs/win64/drv/synthusb.c
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (USB driver)"
	@$(W64CC) -I/usr/share/mingw-w64/include/ddk -O2 -s -nostdlib -shared -Wl,--subsystem,native \
		-Wl,--entry,DriverEntry -o $@ $< -lusbd -lntoskrnl -lhal
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

# a HID minidriver: registers with HIDCLASS.SYS, from mingw's import library
$(BUILD)/rootfs/apps/synthhid.sys: programs/win64/drv/synthhid.c
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (HID minidriver)"
	@$(W64CC) -I/usr/share/mingw-w64/include/ddk -O2 -s -nostdlib -shared -Wl,--subsystem,native \
		-Wl,--entry,DriverEntry -o $@ $< -lhidclass -lntoskrnl -lhal
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

# a file-system minifilter: imports FLTMGR.SYS, whose import library mingw lacks
$(BUILD)/rootfs/apps/synthflt.sys: programs/win64/drv/synthflt.c programs/win64/drv/fltmgr.def
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (minifilter)"
	@$(W64CC:gcc=dlltool) -d programs/win64/drv/fltmgr.def -l $(BUILD)/libfltmgr.a
	@$(W64CC) -I/usr/share/mingw-w64/include/ddk -O2 -s -nostdlib -shared -Wl,--subsystem,native \
		-Wl,--entry,DriverEntry -o $@ $< $(BUILD)/libfltmgr.a -lntoskrnl -lhal
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

# a Windows Filtering Platform callout driver: imports FWPKCLNT.SYS, which mingw has neither headers nor an
# import library for
$(BUILD)/rootfs/apps/synthwfp.sys: programs/win64/drv/synthwfp.c programs/win64/drv/fwpk.h programs/win64/drv/fwpkclnt.def
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (WFP callout driver)"
	@$(W64CC:gcc=dlltool) -d programs/win64/drv/fwpkclnt.def -l $(BUILD)/libfwpkclnt.a
	@$(W64CC) -I/usr/share/mingw-w64/include/ddk -O2 -s -nostdlib -shared -Wl,--subsystem,native \
		-Wl,--entry,DriverEntry -o $@ $< $(BUILD)/libfwpkclnt.a -lntoskrnl -lhal
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

# NDIS 6 drivers, miniports (a virtual Ethernet adapter, a real network card), a lightweight filter, a protocol: they import NDIS.SYS, whose
# NDIS 6 import library mingw lacks
$(BUILD)/rootfs/apps/synthvnet.sys $(BUILD)/rootfs/apps/synthlwf.sys $(BUILD)/rootfs/apps/synthprot.sys \
	$(BUILD)/rootfs/apps/synthvio.sys: $(BUILD)/rootfs/apps/%.sys: programs/win64/drv/%.c programs/win64/drv/ndis6.h programs/win64/drv/ndis.def
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (NDIS driver)"
	@$(W64CC:gcc=dlltool) -d programs/win64/drv/ndis.def -l $(BUILD)/lib$*_ndis.a
	@$(W64CC) -I/usr/share/mingw-w64/include/ddk -O2 -s -nostdlib -shared -Wl,--subsystem,native \
		-Wl,--entry,DriverEntry -o $@ $< $(BUILD)/lib$*_ndis.a -lntoskrnl -lhal
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

# a KMDF driver: FxDriverEntry binds it to the framework through WDFLDR.SYS before its DriverEntry runs
$(BUILD)/rootfs/apps/synthkmdf.sys: programs/win64/drv/synthkmdf.c programs/win64/drv/kmdfmini.h programs/win64/drv/wdfldr.def
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $< (KMDF driver)"
	@$(W64CC:gcc=dlltool) -d programs/win64/drv/wdfldr.def -l $(BUILD)/libwdfldr.a
	@$(W64CC) -I/usr/share/mingw-w64/include/ddk -O2 -s -nostdlib -shared -Wl,--subsystem,native \
		-Wl,--entry,FxDriverEntry -o $@ $< $(BUILD)/libwdfldr.a -lntoskrnl -lhal
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/tls64.dll: programs/win64/dll/tls64.c
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $<"
	@$(W64CC) -O2 -s -shared -o $@ $<
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/%.exe: programs/win64/%.c
	@mkdir -p $(@D)
ifneq ($(W64CC),)
	@echo "  W64CC   $<"
	@$(W64CC) -O2 -s -o $@ $< -lgdi32 -lws2_32 -lwininet -lwinhttp -lurlmon -lwinmm -lcrypt32 -lfltlib -lfwpuclnt -lsetupapi
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/%.exe: programs/win64/%.cpp
	@mkdir -p $(@D)
ifneq ($(W64CXX),)
	@echo "  W64CXX  $<"
	@$(W64CXX) -Os -s -static -o $@ $<
	@mkdir -p programs/win64/prebuilt && cp $@ programs/win64/prebuilt/
else
	@echo "  COPY    programs/win64/prebuilt/$(@F)"
	@cp programs/win64/prebuilt/$(@F) $@
endif

$(BUILD)/rootfs/apps/%.exe: programs/win32/%.cpp
	@mkdir -p $(@D)
ifneq ($(W32CC),)
	@echo "  W32CXX  $<"
	@$(W32CXX) -Os -s -static -o $@ $<
	@mkdir -p programs/win32/prebuilt && cp $@ programs/win32/prebuilt/
else
	@echo "  COPY    programs/win32/prebuilt/$(@F)"
	@cp programs/win32/prebuilt/$(@F) $@
endif

$(BUILD)/tools/mkrd: tools/mkrd.c
	@mkdir -p $(@D)
	@echo "  HOSTCC  $<"
	@$(HOSTCC) $(HOSTCFLAGS) -o $@ $<

$(BUILD)/tools/sasm: $(SASM_SRC) $(wildcard include/synth/*.h)
	@mkdir -p $(@D)
	@echo "  HOSTCC  tools/sasm"
	@$(HOSTCC) $(HOSTCFLAGS) -o $@ $(SASM_SRC)

tools: $(TOOLS)
programs: $(SX_BIN) $(DOS_BIN) $(W32_BIN)

run: $(IMAGE)
	$(QEMU) -drive format=raw,file=$(IMAGE) -m 256 $(QEMU_SOUND) $(QEMU_FLAGS)

run-serial:
	@$(MAKE) --no-print-directory SERIAL=1
	$(QEMU) -drive format=raw,file=$(BUILD)/serial$(SUFFIX)/synthos.img -m 256 -nographic $(QEMU_FLAGS)

test:
	@$(MAKE) --no-print-directory SERIAL=1
	@$(if $(X64),KERNEL64=1 $(if $(filter 1,$(W32)),,NO_WIN32=1) )tests/run.sh $(BUILD)/serial$(SUFFIX)/synthos.img
	@python3 -I tests/acpi.py $(BUILD)/serial$(SUFFIX)/synthos.img

# 3D through the host's graphics card (virtio-gpu with virgl); llvmpipe in Xvfb when the host has none
test-virgl:
	@$(MAKE) --no-print-directory SERIAL=1
	@tests/virgl.sh $(BUILD)/serial/synthos.img

test-gpu:
	@mkdir -p $(BUILD)/tools
	@$(HOSTCC) -O2 -Wall -Wextra -DRS_HOST -Iinclude -o $(BUILD)/tools/gputest tests/gpu/driver.c tests/gpu/dxbc.c tests/gpu/device.c kernel/gpu/raster_fp.c kernel/gpu/dxbc_fp.c kernel/gpu/dxbc_jit_fp.c kernel/gpu/dxbc_tgsi.c \
		kernel/gpu/gd_fp.c kernel/gpu/texture_fp.c kernel/gpu/bc_fp.c kernel/gpu/tess_fp.c -lm
	@$(BUILD)/tools/gputest

# the assistant's engine on the host: integer dot products and the F16 cache on every SIMD path of this processor
# against plain C, then the tiny models of tests/aimodel.py against their numpy reference
test-ai:
	@mkdir -p $(BUILD)/tools
	@$(HOSTCC) -O2 -Wall -Wextra -Wno-unused-function -o $(BUILD)/tools/aitest tests/ai/qdot.c -lm
	@$(BUILD)/tools/aitest
	@$(HOSTCC) -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -o $(BUILD)/tools/llmtest tests/ai/llm.c -lm
	@mkdir -p $(BUILD)/aitest && python3 -I tests/aimodel.py $(BUILD)/aitest > /dev/null
	@python3 -I tests/ai/check.py $(BUILD)/tools/llmtest $(BUILD)/aitest

# the file parsers on the host with AddressSanitizer and UndefinedBehaviorSanitizer, coverage-guided (tests/fuzz):
# FUZZ_SECONDS in all, FUZZ_TARGET for one of them; a failing input is left in build/fuzz/crash-<target>.bin
FUZZ_SECONDS ?= 60
FUZZ_SAN := -fsanitize=address,undefined -fno-sanitize=shift,alignment -fno-sanitize-recover=all -fwrapv \
	-fno-omit-frame-pointer
FUZZ_SRC := tests/fuzz/t_pe.c tests/fuzz/t_lib.c tests/fuzz/t_codecs.c tests/fuzz/t_media.c tests/fuzz/t_doc.c \
	tests/fuzz/t_archive.c $(addprefix kernel/lib/,picture.c png.c jpeg.c gif.c zip.c inflate.c deflate.c lnk.c lzma.c \
	strutil.c fmt.c path.c) tests/fuzz/t_aml.c kernel/acpi/aml.c tests/fuzz/t_hid.c kernel/core/hidmt.c kernel/core/touch.c \
	tests/fuzz/t_nvbios.c kernel/lib/nvbios.c \
	tests/fuzz/t_edid.c kernel/lib/edid.c
fuzz:
	@mkdir -p $(BUILD)/fuzz
	@$(HOSTCC) -O1 -g -Wall -Wextra -Iinclude $(FUZZ_SAN) -c -o $(BUILD)/fuzz/driver.o tests/fuzz/fuzz.c
	@$(HOSTCC) -O1 -g -Wall -Wextra -Iinclude $(FUZZ_SAN) -c -o $(BUILD)/fuzz/host.o tests/fuzz/host.c
	@$(HOSTCC) -O1 -g -Wall -Wextra -Wno-unused-parameter -Iinclude $(FUZZ_SAN) -fsanitize-coverage=trace-pc \
		-o $(BUILD)/fuzz/fuzz $(BUILD)/fuzz/driver.o $(BUILD)/fuzz/host.o $(FUZZ_SRC)
	@python3 -I tests/fuzz/seeds.py $(BUILD)/fuzz/seeds
	@FUZZ_OUT=$(BUILD)/fuzz $(BUILD)/fuzz/fuzz $(FUZZ_SECONDS) $(BUILD)/fuzz/seeds $(FUZZ_TARGET)

test-crypto:
	@mkdir -p $(BUILD)/tools
	@$(HOSTCC) -O2 -Iinclude -o $(BUILD)/tools/cryptotest tests/crypto/driver.c kernel/crypto/hash.c kernel/crypto/blake2s.c kernel/crypto/aes.c kernel/crypto/wpa.c kernel/crypto/xts.c \
	    kernel/crypto/chacha.c kernel/crypto/x25519.c kernel/crypto/pk.c kernel/lib/sha256.c kernel/lib/sha1.c kernel/lib/md5.c
	@python3 -I tests/crypto/check.py $(BUILD)/tools/cryptotest

# the HID multi-touch parser and the gestures on the host (tests/touch)
test-touch:
	@mkdir -p $(BUILD)/tools
	@$(HOSTCC) -O1 -g -Wall -Wextra -Iinclude -fsanitize=address,undefined -o $(BUILD)/tools/touchtest \
	    tests/touch/check.c kernel/core/hidmt.c kernel/core/touch.c
	@$(BUILD)/tools/touchtest

test-nvbios:
	@mkdir -p $(BUILD)/tools
	@$(HOSTCC) -O1 -g -Wall -Wextra -Iinclude -fsanitize=address,undefined -o $(BUILD)/tools/nvbiostest \
	    tests/nvbios/check.c kernel/lib/nvbios.c kernel/lib/fmt.c kernel/lib/strutil.c
	@$(BUILD)/tools/nvbiostest

# the EDID parser on the host (tests/edid)
test-edid:
	@mkdir -p $(BUILD)/tools
	@$(HOSTCC) -O1 -g -Wall -Wextra -Iinclude -fsanitize=address,undefined -o $(BUILD)/tools/edidtest \
	    tests/edid/check.c kernel/lib/edid.c
	@$(BUILD)/tools/edidtest

test-hw:
	@$(MAKE) --no-print-directory SERIAL=1
	@$(if $(X64),KERNEL64=1 $(if $(filter 1,$(W32)),,NO_WIN32=1) )tests/hw.sh $(BUILD)/serial$(SUFFIX)/synthos.img

OVMF ?= $(firstword $(wildcard /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF.fd /usr/share/edk2/ovmf/OVMF.fd /usr/share/qemu/OVMF.fd))
OVMF_CODE ?= $(firstword $(wildcard /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/ovmf/OVMF_CODE.fd))
UEFI_FW = $(if $(OVMF),-bios $(OVMF),-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
	-drive if=pflash,format=raw,file=$(BUILD)/uefi-vars.fd)

run-uefi: $(IMAGE)
	@[ -n "$(OVMF)" ] || [ -f $(BUILD)/uefi-vars.fd ] || cp $(subst CODE,VARS,$(OVMF_CODE)) $(BUILD)/uefi-vars.fd
	qemu-system-x86_64 $(UEFI_FW) -drive format=raw,file=$(IMAGE) -m 256 $(QEMU_SOUND) $(QEMU_FLAGS)

# the image to write to a USB stick (Rufus in DD mode, balenaEtcher or dd); the data partition grows to the stick
usb: $(IMAGE)
	@python3 -I tools/mkusb.py $(IMAGE) $(BUILD)/synthos-usb$(SUFFIX).img

# A system update for installed copies ('update' inside SynthOS reads it from the release): the boot sectors, the
# kernel and the EFI files, with a manifest next to it.
update: $(IMAGE) $(OUT)/esp.img
	@python3 -I tools/mkupdate.py $(BUILD)/synthos-update$(SUFFIX).sup $(if $(X64),64,32) $(OUT)/stage1.bin \
	    $(OUT)/stage2.bin $(OUT)/kernel.bin $(OUT)/esp.img
	@echo "  ready   $(BUILD)/synthos-update$(SUFFIX).sup"

# Install from Windows without a USB stick (tools/windows): the system area and the bundle, the EFI files and the
# scripts that put them next to Windows.
WIN_DIR := $(BUILD)/synthos-windows$(SUFFIX)
# SynthOS Setup.exe (built below): defined before 'windows' needs it as a prerequisite
SETUP_EXE  := $(BUILD)/setup/setup.exe
SETUP_WALL := rootfs/system/wallpapers/Glacier.jpg
windows: $(IMAGE) $(OUT)/esp.img $(SETUP_EXE)
	@echo "  WINDOWS $(WIN_DIR).zip"
	@rm -rf $(WIN_DIR) $(WIN_DIR).zip && mkdir -p $(WIN_DIR)/EFI
	@dd if=$(IMAGE) of=$(WIN_DIR)/system.img bs=512 count=$$(( $(SYSTEM_SECTORS) + $(BUNDLE_SECTORS) )) 2>/dev/null
	@cp tools/windows/*.cmd tools/windows/*.ps1 tools/windows/README.txt $(WIN_DIR)/
	@cp $(OUT)/BOOTX64.EFI $(WIN_DIR)/EFI/grubx64.efi
	@cp $(OUT)/kernel.bin $(WIN_DIR)/EFI/KERNEL.BIN
	@if [ -f $(OUT)/SYNTHOS.CER ]; then cp $(OUT)/SYNTHOS.CER $(WIN_DIR)/EFI/synthos-key.cer; fi
	@if [ -s $(SHIM_DIR)/shimx64.efi ] && [ -n "$(SHIM_FILES)" ]; then \
	    cp $(SHIM_DIR)/shimx64.efi $(SHIM_DIR)/mmx64.efi $(SHIM_DIR)/SHIM.TXT $(WIN_DIR)/EFI/; fi
	@python3 -I tools/mkwinsetup.py pack $(SETUP_EXE) "$(WIN_DIR)/SynthOS Setup.exe" $(SETUP_WALL)
	@cd $(BUILD) && python3 -I -m zipfile -c $(notdir $(WIN_DIR)).zip $(notdir $(WIN_DIR))
	@echo "  ready   $(WIN_DIR).zip ($$(( $$(stat -c %s $(WIN_DIR).zip) >> 20 )) MB)"
	@echo "  SETUP   $(BUILD)/SynthOS-Setup$(SUFFIX).exe"
	@cd $(WIN_DIR) && python3 -I $(CURDIR)/tools/mkwinsetup.py pack $(CURDIR)/$(SETUP_EXE) \
	    $(CURDIR)/$(BUILD)/SynthOS-Setup$(SUFFIX).exe $(CURDIR)/$(SETUP_WALL) install.ps1=install.ps1 \
	    probe.ps1=probe.ps1 uninstall.ps1=uninstall.ps1 system.img=system.img $$(cd EFI && for f in *; do printf 'EFI/%s=EFI/%s ' "$$f" "$$f"; done)
	@echo "  ready   $(BUILD)/SynthOS-Setup$(SUFFIX).exe ($$(( $$(stat -c %s $(BUILD)/SynthOS-Setup$(SUFFIX).exe) >> 20 )) MB)"

# SynthOS Setup.exe: the Windows app that installs (or removes) SynthOS next to Windows. The program is the same for
# both builds; 'windows' appends the system to it (tools/mkwinsetup.py).
W64RES     ?= $(shell command -v x86_64-w64-mingw32-windres 2>/dev/null)
$(SETUP_EXE): tools/windows/setup/setup.c tools/windows/setup/setup.rc tools/windows/setup/setup.manifest \
              tools/mkwinsetup.py
	@echo "  SETUP   $@"
	@mkdir -p $(@D)
	@python3 -I tools/mkwinsetup.py icon $(@D)/setup.ico
	@$(W64RES) -I $(@D) -I tools/windows/setup tools/windows/setup/setup.rc -O coff -o $(@D)/setup.res.o
	@$(W64CC) -std=gnu11 -O2 -Wall -Wextra -municode -mwindows -static -o $@ tools/windows/setup/setup.c \
	    $(@D)/setup.res.o -ldwmapi -lgdi32 -luser32 -lm

clean:
	rm -rf $(BUILD)

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)

FORCE:
