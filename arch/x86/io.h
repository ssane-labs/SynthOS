#ifndef SYNTH_X86_IO_H
#define SYNTH_X86_IO_H

#include <synth/types.h>

static inline void outb(uint16_t port, uint8_t v)
{
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outw(uint16_t port, uint16_t v)
{
    __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void outl(uint16_t port, uint32_t v)
{
    __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint32_t inl(uint16_t port)
{
    uint32_t v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static inline void io_wait(void)
{
    outb(0x80, 0);
}

static inline void cpu_cli(void)
{
    __asm__ volatile("cli" ::: "memory");
}

static inline void cpu_sti(void)
{
    __asm__ volatile("sti" ::: "memory");
}

static inline void cpu_halt(void)
{
    __asm__ volatile("sti; hlt" ::: "memory");
}

static inline uint32_t cpu_irq_save(void)
{
    uintptr_t flags;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags) : : "memory");
    return (uint32_t)flags;
}

static inline void cpu_irq_restore(uint32_t flags)
{
    if (flags & 0x200)
        cpu_sti();
}

static inline bool cpu_irqs_enabled(void)
{
    uintptr_t flags;
    __asm__ volatile("pushf; pop %0" : "=r"(flags));
    return flags & 0x200;
}

/* Waits for the next interrupt when that is allowed: a device that raises one on completion wakes us at once,
   instead of the CPU spinning on its registers (each read is a trap in a virtual machine). */
static inline void cpu_wait(bool device_irq)
{
    if (device_irq && cpu_irqs_enabled())
        __asm__ volatile("hlt");
}

static inline void cpu_barrier(void)
{
#ifdef __x86_64__
    __asm__ volatile("lock; orl $0, (%%rsp)" : : : "memory");
#else
    __asm__ volatile("lock; orl $0, (%%esp)" : : : "memory");
#endif
}

static inline uint64_t cpu_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

#ifdef __x86_64__
/* the frame the 64-bit interrupt stubs build; the 32-bit names alias the full registers */
struct regs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    union { uint64_t rbp, ebp; };
    union { uint64_t rdi, edi; };
    union { uint64_t rsi, esi; };
    union { uint64_t rdx, edx; };
    union { uint64_t rcx, ecx; };
    union { uint64_t rbx, ebx; };
    union { uint64_t rax, eax; };
    uint64_t vector, error;
    union { uint64_t rip, eip; };
    uint64_t cs;
    union { uint64_t rflags, eflags; };
    union { uint64_t rsp, esp; };
    uint64_t ss;
};
#else
struct regs {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t vector, error;
    uint32_t eip, cs, eflags;
};
#endif

#ifdef __x86_64__
/* the 64-bit kernel runs at its physical address + KERNEL_OFFSET; the ramdisk pack waits where entry.asm put it */
#define KERNEL_OFFSET 0xb0000000u
extern uint32_t boot_pack;
#define PACK_LOCATION boot_pack
#else
/* the ramdisk pack: at 4 MiB, where entry.asm moves it, or where the UEFI loader put it */
#define KERNEL_OFFSET 0u
extern uint32_t boot_pack;
#define PACK_LOCATION boot_pack
#endif

struct x86_bootinfo {
    uint32_t magic;
    uint32_t drive;
    uint32_t mmap_addr;
    uint32_t mmap_count;
    uint32_t kernel_sectors;
    uint32_t kernel_lba;
    uint32_t flags;
    uint32_t fb_addr;
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t fb_pitch;
    uint32_t fb_bpp;
    uint8_t fb_shift[4];
    uint32_t system_lba;
    uint32_t system_sectors;
    uint32_t id[2];
    uint32_t fb_addr_high;
    uint32_t boot_nonce;
    uint32_t more_count;
    struct {
        uint32_t addr, addr_high, width, height, pitch, bpp;
        uint8_t shift[4];
    } more[3];
    uint32_t acpi_rsdp, acpi_rsdp_high;
    uint32_t pack_addr; /* with BOOT_PACK: where the UEFI loader put the ramdisk pack */
};

#define BOOT_UEFI 0x1u
#define BOOT_SYSTEM 0x2u
#define BOOT_FB_HIGH 0x4u
#define BOOT_SAFE 0x8u
#define BOOT_MORE_FB 0x10u
#define BOOT_ACPI 0x20u
#define BOOT_PACK 0x40u

static inline uint64_t x86_fb_phys(const struct x86_bootinfo *bi)
{
    return bi->fb_addr | ((bi->flags & BOOT_FB_HIGH) ? (uint64_t)bi->fb_addr_high << 32 : 0);
}

struct e820_entry {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t attributes;
} __attribute__((packed));

typedef void (*irq_handler)(struct regs *r);

struct cpu_info {
    bool cpuid;
    bool tsc;
    bool fpu;
    bool sse;
    bool pae;
    bool pat;
    bool long_mode;
    bool emulated;
    bool apic;
    uint32_t family;
};

#define MAX_CPUS 64

void cpu_ap_init(int index);
void cpu_set_gate(int vector, uintptr_t handler);

/* inter-processor interrupts */
#define AP_WAKE_VECTOR 0xf0    /* work for a sleeping processor (smp.c) */
#define AP_NOTIFY_VECTOR 0xf1  /* to the first: a program thread came back (apthread.c) */
#define AP_CONTROL_VECTOR 0xf2 /* to a processor running a thread: stop or give it back */
#define AP_SPURIOUS_VECTOR 0xff
void *vmm_map_uncached(uint64_t phys, size_t size);

void cpu_init(void);
void cpu_tss_cr3(uint32_t root);
void cpu_df_init(void);
const struct cpu_info *cpu_info(void);
uint16_t pit_counter(void);
void pit_bios_mode(bool bios);
void pit_advance_ms(uint32_t ms);
void pic_program(uint8_t master, uint8_t slave);

struct bios_regs {
    uint32_t eax, ebx, ecx, edx, esi, edi;
    uint16_t ds, es;
    uint32_t eflags;
    uint32_t intno;
    uint32_t ticks_before, ticks_after;
};

#define BIOS_SCRATCH 0x1f40u
#define BIOS_BOUNCE 0x20000u
#define BIOS_BOUNCE_SIZE 0x8000u

void bios_init(void);
bool bios_available(void);
bool bios_call(uint8_t intno, struct bios_regs *r);
void biosdisk_init(uint8_t drive);

struct framebuffer;

struct pci_device {
    uint8_t bus, dev, fn;
    uint16_t vendor, device;
    uint8_t class_code, subclass, prog_if;
    volatile uint8_t *ecam;
};

uint32_t pci_read(const struct pci_device *d, uint8_t offset);
void pci_write(const struct pci_device *d, uint8_t offset, uint32_t value);
void pci_foreach(void (*fn)(const struct pci_device *d, void *ctx), void *ctx);

/* a PCI function as plain numbers, the same in 64-bit and x32 code (the Windows subsystem's device tree) */
struct pci_info {
    uint8_t bus, dev, fn, rev;
    uint16_t vendor, device, subvendor, subdevice;
    uint8_t class_code, subclass, prog_if, irq;
};
int pci_list(struct pci_info *out, int max);
void pci_power_on(const struct pci_device *d);
void pci_foreach_storage(void (*fn)(const struct pci_device *d, void *ctx), void *ctx);
bool pci_is_vmd(const struct pci_device *d);
bool pci_relocate_bar64(const struct pci_device *d, uint8_t offset, uint32_t *out);
bool pci_bar_base(const struct pci_device *d, uint8_t offset, uint64_t *out);
void ahci_init(void);
void ahci_flush_all(void);
struct display_mode;
bool vbe_enter(int width, int height, struct framebuffer *fb);
int vbe_modes(struct display_mode *out, int max);
void vbe_leave(void);
const struct framebuffer *uefi_framebuffer(void);
const struct framebuffer *uefi_more_framebuffer(int index);
void nvme_init(void);
bool xhci_attach(const struct pci_device *d);
void e1000_init(void);
void realtek_init(void);
bool e1000_supports(uint16_t device);
bool realtek_supports(uint16_t vendor, uint16_t device);
void irq_install(int irq, irq_handler handler);
irq_handler irq_current(int irq);
void irq_remove(int irq);
void pit_init(uint32_t hz);
void keyboard_init(void);
int keyboard_read(void);
int keyboard_modifiers(void);
int keyboard_sticky(int set);
void i8042_drain(void);
void mouse_init(void);
void mouse_byte(uint8_t data);
void serial_init(void);
bool serial_ready(void);
int serial_getc(void);
void serial_write(const char *s, size_t n);
void vga_init(void);
void vga_text_mode(void);
void arch_guard_catch(int vector, uintptr_t pc, uintptr_t address);
bool arch_guard_tick(uintptr_t pc);
void arch_guard_escape(void);
#ifdef __x86_64__
uintptr_t arch_guard_redirect(uintptr_t pc);
#endif
extern volatile uint64_t guard_sas_at;
void vga_load_font(int codepage);
struct display *vga_display(void);
struct display *serial_display(void);
int serial_key(void);
const struct x86_bootinfo *x86_boot_info(void);
void acpi_init(void);
void acpi_poweroff(void);
void acpi_reset(void);
int acpi_service(void);
void ata_init(void);

/* sleep (sleep.c). A driver whose device has to be set up again after S3 (the device lost its registers) gives the
   function that does it; with fn NULL the device cannot come back, and the machine sleeps without S3. */
void resume_register(const char *name, bool (*fn)(void));
/* the start-up code (smpboot.asm) in its page below 1 MB: processors take stacks[first..max) and call entry */
uint32_t smp_trampoline(void (*entry)(int), void **stacks, int first, int max);
void smp_resume(void);

#ifdef __x86_64__
/* smp.c */
uint32_t smp_apic_id(void);
void smp_ipi(uint32_t apic_id, uint32_t vector);
void smp_nmi(uint32_t apic_id);
void smp_eoi_local(void);
/* apthread.c: program threads on the other processors */
void ap_thread_hello(int index);
bool ap_thread_poll(int index);
void ap_threads_setup(void);
void ap_threads_reset(void);
void arch_ap_pause(void); /* around page table changes; they nest */
void arch_ap_unpause(void);
/* cpu.c: the frame of the interrupt the first processor is in, NULL outside one */
struct regs *cpu_irq_frame(void);
/* paging.c: the page tables a processor running a program sees */
struct vmm_space;
bool vmm_ap_init(void);
uint64_t vmm_ap_view(const struct vmm_space *s, uint64_t *pml4, uint64_t *pdpt, uint64_t *pd);
uint64_t vmm_kernel_root(void);
#endif
void cpu_resume(void);
void pit_resume(void);
bool acpi_s3_ready(char *why, size_t cap);
/* the panel's backlight through ACPI video (_BCM), the level nearest percent; false without one */
bool acpi_backlight(int percent);
bool acpi_s3_prepare(uint32_t vector);
void acpi_s3_enter(void);
void acpi_s3_resume(void);
bool display_can_sleep(char *why, size_t cap);
void display_resume(void);
void keyboard_inject(int key);
void virtio_input_init(void);
void i2c_hid_init(void);
void *paging_init(uint32_t table_start, uint32_t table_limit, uint32_t start, uint32_t end, size_t *size);

#endif
