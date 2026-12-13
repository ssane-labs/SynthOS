#include <synth/heap.h>
#include <synth/string.h>
#include <synth/vmm.h>

#include "win32.h"

#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_DECOMMIT 0x4000u
#define MEM_RELEASE 0x8000u
#define MEM_FREE 0x10000u
#define MEM_PRIVATE 0x20000u
#define MEM_MAPPED 0x40000u
#define MEM_IMAGE 0x1000000u
#define MEM_RESET 0x80000u
#define MEM_TOP_DOWN 0x100000u
#define PAGE_READWRITE 0x04u
#define PAGE_EXECUTE_READWRITE 0x40u
#define GRANULARITY 0x10000u
#define VM_LOW 0x01000000u
#define VM_HIGH 0xb0000000u
#define ERROR_INVALID_ADDRESS 487

struct vregion {
    uint32_t base, size;
    uint32_t alloc_protect, protect;
    uint8_t *committed;
    bool mapped;
    struct file_cache *file;
    uint32_t file_page;
};

struct prot_range {
    uint32_t start, end, protect;
};

struct w32_vm {
    struct vregion *regions;
    int count, cap;
    struct prot_range *prot;
    int prot_count, prot_cap;
};

static struct w32_vm *vm(void)
{
    if (!w32->vm)
        w32->vm = kzalloc(sizeof(struct w32_vm));
    return w32->vm;
}

static int find_index(uint32_t a)
{
    struct w32_vm *v = vm();
    int lo = 0, hi = v ? v->count - 1 : -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        struct vregion *r = &v->regions[mid];
        if (a < r->base)
            hi = mid - 1;
        else if (a >= r->base + r->size)
            lo = mid + 1;
        else
            return mid;
    }
    return -1;
}

static struct vregion *region_at(uint32_t a)
{
    int i = find_index(a);
    return i >= 0 ? &w32->vm->regions[i] : NULL;
}

static bool page_committed(const struct vregion *r, uint32_t a)
{
    uint32_t page = (a - r->base) >> 12;
    return r->committed[page >> 3] & (1u << (page & 7));
}

static void mark(struct vregion *r, uint32_t start, uint32_t end, bool on)
{
    for (uint32_t a = start; a < end; a += 4096u) {
        uint32_t page = (a - r->base) >> 12;
        if (on)
            r->committed[page >> 3] |= (uint8_t)(1u << (page & 7));
        else
            r->committed[page >> 3] &= (uint8_t)~(1u << (page & 7));
    }
}

bool w32_vm_committed(uintptr_t address)
{
    if (!w32 || !w32->vm)
        return false;
    struct vregion *r = region_at((uint32_t)address);
    return r && page_committed(r, (uint32_t)address);
}

static bool overlaps_image(uint32_t base, uint32_t size)
{
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (!img->builtin && base < img->base + img->size && img->base < base + size)
            return true;
    return false;
}

static bool range_free(uint32_t base, uint32_t size)
{
    if (base < VMM_USER_START || base + size > VM_HIGH || base + size < base)
        return false;
    if (base < w32->arena_base + w32->arena_size && w32->arena_base < base + size)
        return false;
    if (overlaps_image(base, size))
        return false;
    struct w32_vm *v = vm();
    for (int i = 0; i < v->count; i++)
        if (base < v->regions[i].base + v->regions[i].size && v->regions[i].base < base + size)
            return false;
    return vmm_range_free(base, size);
}

/* reserved regions have no page tables yet: images must not be placed over them either */
bool w32_vm_overlaps(uint32_t base, uint32_t size)
{
    struct w32_vm *v = w32 ? w32->vm : NULL;
    for (int i = 0; v && i < v->count; i++)
        if (base < v->regions[i].base + v->regions[i].size && v->regions[i].base < base + size)
            return true;
    return false;
}

static uint32_t find_free(uint32_t size, bool top_down)
{
    size = ALIGN_UP(size, GRANULARITY);
    if (top_down) {
        for (uint32_t base = (VM_HIGH - size) & ~(GRANULARITY - 1); base >= VM_LOW; base -= GRANULARITY)
            if (range_free(base, size))
                return base;
        return 0;
    }
    for (uint32_t base = VM_LOW; base + size <= VM_HIGH; base += GRANULARITY)
        if (range_free(base, size))
            return base;
    return 0;
}

static struct vregion *add_region(uint32_t base, uint32_t size, uint32_t protect)
{
    struct w32_vm *v = vm();
    if (!v)
        return NULL;
    if (v->count == v->cap) {
        int cap = v->cap ? v->cap * 2 : 64;
        struct vregion *grown = krealloc(v->regions, sizeof(*grown) * (size_t)cap);
        if (!grown)
            return NULL;
        v->regions = grown;
        v->cap = cap;
    }
    uint8_t *bits = kzalloc((size / 4096u + 7) / 8 + 1);
    if (!bits)
        return NULL;
    int at = 0;
    while (at < v->count && v->regions[at].base < base)
        at++;
    memmove(&v->regions[at + 1], &v->regions[at], sizeof(*v->regions) * (size_t)(v->count - at));
    v->regions[at] = (struct vregion){base, size, protect, protect, bits, false, NULL, 0};
    v->count++;
    return &v->regions[at];
}

static void remove_region(int i)
{
    struct w32_vm *v = w32->vm;
    struct vregion *r = &v->regions[i];
    vmm_release(r->base, r->size);
    w32_fcache_put(r->file);
    kfree(r->committed);
    memmove(&v->regions[i], &v->regions[i + 1], sizeof(*v->regions) * (size_t)(v->count - i - 1));
    v->count--;
}

void w32_vm_cleanup(void)
{
    if (!w32->vm)
        return;
    while (w32->vm->count)
        remove_region(w32->vm->count - 1);
    kfree(w32->vm->regions);
    kfree(w32->vm->prot);
    kfree(w32->vm);
    w32->vm = NULL;
}

/* at: the address the program asked for (0: anywhere) */
static uint32_t place(uint32_t size, uint32_t at)
{
    if (!vm())
        return 0;
    if (!at)
        return find_free(size, false);
    return !(at % GRANULARITY) && range_free(at, ALIGN_UP(size, GRANULARITY)) ? at : 0;
}

uint32_t w32_vm_map_shared(uint8_t *const *pages, uint32_t count, uint32_t at)
{
    uint32_t size = count * 4096u, base = place(size, at);
    struct vregion *r = base ? add_region(base, size, PAGE_READWRITE) : NULL;
    if (!r)
        return 0;
    r->mapped = true;
    mark(r, base, base + size, true);
    for (uint32_t i = 0; i < count; i++)
        if (vmm_map(base + i * 4096u, pages[i], 4096u) != 0) {
            vmm_unmap(base, i * 4096u);
            remove_region(find_index(base));
            return 0;
        }
    return base;
}

uint32_t w32_vm_map_file(struct file_cache *c, uint32_t first_page, uint32_t count, uint32_t at)
{
    uint32_t size = count * 4096u, base = place(size, at);
    struct vregion *r = base ? add_region(base, size, 0x08u) : NULL;
    if (!r)
        return 0;
    r->mapped = true;
    r->file = c;
    r->file_page = first_page;
    mark(r, base, base + size, true);
    return base;
}

bool w32_vm_fault(uintptr_t address)
{
    if (w32 && w32_image_fault((uint32_t)address))
        return true;
    if (!w32 || !w32->vm)
        return false;
    struct vregion *r = region_at((uint32_t)address);
    if (!r || !r->file)
        return false;
    uint32_t v = (uint32_t)address & ~4095u;
    void *page = w32_fcache_page(r->file, r->file_page + (v - r->base) / 4096u);
    return page && vmm_map_pages(v, &page, 1, true) == 0;
}

#ifdef __x86_64__
/* physical frames a kernel driver maps into the calling program (released with w32_vm_unmap_shared) */
uint32_t w32_vm_map_phys(const uint64_t *frames, uint32_t count, uint32_t uncached)
{
    uint32_t size = count * 4096u, base = vm() && count ? place(size, 0) : 0;
    struct vregion *r = base ? add_region(base, size, PAGE_READWRITE) : NULL;
    if (!r)
        return 0;
    r->mapped = true;
    mark(r, base, base + size, true);
    for (uint32_t i = 0; i < count; i++)
        if (vmm_map_user_phys(base + i * 4096u, frames[i] << 12, uncached) != 0) {
            vmm_unmap(base, i * 4096u);
            remove_region(find_index(base));
            return 0;
        }
    return base;
}
#endif

bool w32_vm_unmap_shared(uint32_t base)
{
    int i = find_index(base);
    if (i < 0 || !w32->vm->regions[i].mapped)
        return false;
    vmm_unmap(w32->vm->regions[i].base, w32->vm->regions[i].size);
    remove_region(i);
    return true;
}

uint32_t w32_vm_reserve(uint32_t size)
{
    uint32_t base = vm() ? find_free(size, true) : 0;
    return base && add_region(base, ALIGN_UP(size, 4096u), PAGE_READWRITE) ? base : 0;
}

void w32_vm_set_committed(uint32_t start, uint32_t size, bool on)
{
    struct vregion *r = region_at(start);
    if (!r)
        return;
    uint32_t end = MIN(start + size, r->base + r->size);
    mark(r, start, end, on);
    if (!on)
        vmm_release(start, end - start);
}

static void *WINAPI VirtualAlloc(void *addr, SIZE_T size, DWORD type, DWORD protect)
{
    uint32_t a = (uint32_t)addr;
    if (!size || !vm()) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    if (type & MEM_RESET)
        return addr;
    if ((type & MEM_RESERVE) || !addr) {
        uint32_t base, length;
        if (a) {
            base = a & ~(GRANULARITY - 1);
            length = ALIGN_UP(a + (uint32_t)size, 4096u) - base;
            if (!range_free(base, length)) {
                w32_set_error(ERROR_INVALID_ADDRESS);
                return NULL;
            }
        } else {
            length = ALIGN_UP((uint32_t)size, 4096u);
            base = find_free(length, (type & MEM_TOP_DOWN) != 0);
            if (!base) {
                w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
                return NULL;
            }
        }
        struct vregion *r = add_region(base, length, protect);
        if (!r) {
            w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        if (type & MEM_COMMIT)
            mark(r, base, base + length, true);
        return (void *)(uintptr_t)(a ? a : base);
    }
    struct vregion *r = region_at(a);
    if (!r) {
        if (a >= w32->arena_base && a < w32->arena_base + w32->arena_size)
            return addr;
        for (struct w32_image *img = w32->images; img; img = img->next)
            if (a >= img->base && a < img->base + img->size)
                return addr;
        w32_set_error(ERROR_INVALID_ADDRESS);
        return NULL;
    }
    uint32_t start = a & ~4095u, end = ALIGN_UP(a + (uint32_t)size, 4096u);
    if (end > r->base + r->size) {
        w32_set_error(ERROR_INVALID_ADDRESS);
        return NULL;
    }
    mark(r, start, end, true);
    r->protect = protect;
    return (void *)(uintptr_t)start;
}

static BOOL WINAPI VirtualFree(void *addr, SIZE_T size, DWORD type)
{
    uint32_t a = (uint32_t)addr;
    int i = find_index(a);
    if (i < 0) {
        if (a >= w32->arena_base && a < w32->arena_base + w32->arena_size && (type & MEM_RELEASE))
            heap_free_aligned(&w32->heap, addr);
        return TRUE;
    }
    struct vregion *r = &w32->vm->regions[i];
    if (type & MEM_RELEASE) {
        if (a != r->base || size) {
            w32_set_error(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        remove_region(i);
        return TRUE;
    }
    if (type & MEM_DECOMMIT) {
        uint32_t start = a & ~4095u, end = size ? ALIGN_UP(a + (uint32_t)size, 4096u) : r->base + r->size;
        end = MIN(end, r->base + r->size);
        mark(r, start, end, false);
        vmm_release(start, end - start);
        return TRUE;
    }
    w32_set_error(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static struct w32_image *image_at(uint32_t a)
{
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (!img->builtin && a >= img->base && a < img->base + img->size)
            return img;
    return NULL;
}

static uint32_t section_protect(uint32_t chars)
{
    bool x = chars & 0x20000000u, w = chars & 0x80000000u;
    return x ? (w ? 0x80u : 0x20u) : (w ? 0x08u : 0x02u);
}

/* Protection of an image page from its section headers; *end is where that section stops. */
static uint32_t image_protect(const struct w32_image *img, uint32_t a, uint32_t *end)
{
    const uint8_t *base = (const uint8_t *)(uintptr_t)img->base;
    uint32_t nt = *(const uint32_t *)(base + 0x3c), rva = a - img->base;
    uint16_t count = *(const uint16_t *)(base + nt + 6), opt = *(const uint16_t *)(base + nt + 20);
    const uint8_t *sec = base + nt + 24 + opt;
    uint32_t first = img->size;
    for (uint16_t i = 0; i < count; i++, sec += 40) {
        uint32_t va = *(const uint32_t *)(sec + 12), vsize = ALIGN_UP(*(const uint32_t *)(sec + 8), 4096u);
        first = MIN(first, va);
        if (rva >= va && rva < va + vsize) {
            *end = img->base + va + vsize;
            return section_protect(*(const uint32_t *)(sec + 36));
        }
    }
    *end = rva < first ? img->base + first : img->base + img->size;
    return 0x02u;
}

static uint32_t page_protect(uint32_t a, const struct w32_image *img, uint32_t *end)
{
    uint32_t p = image_protect(img, a, end);
    struct w32_vm *v = w32->vm;
    for (int i = 0; v && i < v->prot_count; i++) {
        const struct prot_range *r = &v->prot[i];
        if (a >= r->start && a < r->end) {
            p = r->protect;
            *end = MIN(*end, r->end);
        } else if (r->start > a) {
            *end = MIN(*end, r->start);
        }
    }
    return p;
}

static void override_protect(uint32_t start, uint32_t end, uint32_t protect)
{
    struct w32_vm *v = vm();
    for (int i = 0; i < v->prot_count; i++)
        if (v->prot[i].start == start && v->prot[i].end == end) {
            v->prot[i].protect = protect;
            return;
        }
    if (v->prot_count == v->prot_cap) {
        int cap = v->prot_cap ? v->prot_cap * 2 : 16;
        struct prot_range *grown = krealloc(v->prot, sizeof(*grown) * (size_t)cap);
        if (!grown)
            return;
        v->prot = grown;
        v->prot_cap = cap;
    }
    v->prot[v->prot_count++] = (struct prot_range){start, end, protect};
}

static BOOL WINAPI VirtualProtect(void *addr, SIZE_T size, DWORD protect, DWORD *old)
{
    uint32_t a = (uint32_t)addr;
    struct vregion *r = region_at(a);
    struct w32_image *img = r ? NULL : image_at(a);
    uint32_t end;
    if (old)
        *old = r ? r->protect : img ? page_protect(a & ~4095u, img, &end) : PAGE_READWRITE;
    if (r)
        r->protect = protect;
    else if (img && size)
        override_protect(a & ~4095u, MIN(ALIGN_UP(a + (uint32_t)size, 4096u), img->base + img->size), protect);
    return TRUE;
}

struct mbi {
    uint32_t base, allocation_base, allocation_protect, size, state, protect, type;
};

static uint32_t next_used(uint32_t a)
{
    uint32_t next = VM_HIGH;
    if (w32->arena_base > a)
        next = MIN(next, w32->arena_base);
    for (struct w32_image *img = w32->images; img; img = img->next)
        if (!img->builtin && img->base > a)
            next = MIN(next, img->base);
    struct w32_vm *v = vm();
    for (int i = 0; v && i < v->count; i++)
        if (v->regions[i].base > a)
            next = MIN(next, v->regions[i].base);
    return next;
}

static SIZE_T WINAPI VirtualQuery(const void *addr, struct mbi *info, SIZE_T len)
{
    if (len < sizeof(*info))
        return 0;
    uint32_t a = (uint32_t)addr & ~4095u;
    memset(info, 0, sizeof(*info));
    info->base = a;
    /* thread stacks live in kernel memory; programs find a stack's bottom as its allocation base */
    struct w32_thread *t = w32->threads;
    if (t && a >= 0xc0000000u)
        do {
            uint32_t lo = (uint32_t)t->stack, hi = lo + t->stack_size;
            if (!t->done && a >= lo && a < hi) {
                *info = (struct mbi){a, lo, PAGE_READWRITE, hi - a, MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE};
                return sizeof(*info);
            }
        } while ((t = t->next) != w32->threads);
    struct vregion *r = region_at(a);
    if (r) {
        bool on = page_committed(r, a);
        uint32_t end = a;
        while (end < r->base + r->size && page_committed(r, end) == on)
            end += 4096u;
        *info = (struct mbi){a, r->base, r->alloc_protect, end - a, on ? MEM_COMMIT : MEM_RESERVE,
                             on ? r->protect : 0, r->mapped ? MEM_MAPPED : MEM_PRIVATE};
        return sizeof(*info);
    }
    struct w32_image *img = image_at(a);
    if (img) {
        uint32_t end, next, protect = page_protect(a, img, &end);
        while (end < img->base + img->size && page_protect(end, img, &next) == protect)
            end = next;
        *info = (struct mbi){a, img->base, 0x80u, end - a, MEM_COMMIT, protect, MEM_IMAGE};
        return sizeof(*info);
    }
    for (struct w32_image *b = w32->images; b; b = b->next)
        if (a >= b->base && a < b->base + b->size) {
            *info = (struct mbi){a, b->base, PAGE_EXECUTE_READWRITE, b->base + b->size - a, MEM_COMMIT,
                                 PAGE_EXECUTE_READWRITE, MEM_IMAGE};
            return sizeof(*info);
        }
    if (a >= w32->arena_base && a < w32->arena_base + w32->arena_size) {
        *info = (struct mbi){a, w32->arena_base, PAGE_READWRITE, w32->arena_base + w32->arena_size - a, MEM_COMMIT,
                             PAGE_READWRITE, MEM_PRIVATE};
        return sizeof(*info);
    }
    if (a >= VM_HIGH && a < 0xc0000000u) {
        *info = (struct mbi){a, a, PAGE_READWRITE, 4096, MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE};
        return sizeof(*info);
    }
    info->size = next_used(a) - a;
    info->state = MEM_FREE;
    info->protect = 1;
    return sizeof(*info);
}

/* the *Ex functions run in the address space of the process the handle names */
static struct w32_process *enter_target(HANDLE process)
{
    struct w32_process *p = w32_process_of(process), *self = w32;
    if (!p) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    w32_process_enter(p);
    return self;
}

uint32_t w32_vm_alloc_at(uint32_t base, uint32_t size)
{
    return (uint32_t)(uintptr_t)VirtualAlloc((void *)(uintptr_t)base, size, MEM_RESERVE | MEM_COMMIT,
                                             PAGE_EXECUTE_READWRITE);
}

static void *WINAPI VirtualAllocEx(HANDLE process, void *addr, SIZE_T size, DWORD type, DWORD protect)
{
    struct w32_process *self = enter_target(process);
    if (!self)
        return NULL;
    void *r = VirtualAlloc(addr, size, type, protect);
    DWORD err = w32_error();
    w32_process_enter(self);
    w32_set_error(err);
    return r;
}

static BOOL WINAPI VirtualFreeEx(HANDLE process, void *addr, SIZE_T size, DWORD type)
{
    struct w32_process *self = enter_target(process);
    if (!self)
        return FALSE;
    BOOL r = VirtualFree(addr, size, type);
    w32_process_enter(self);
    return r;
}

static BOOL WINAPI VirtualProtectEx(HANDLE process, void *addr, SIZE_T size, DWORD protect, DWORD *old)
{
    struct w32_process *self = enter_target(process);
    if (!self)
        return FALSE;
    DWORD previous = 0;
    BOOL r = VirtualProtect(addr, size, protect, &previous);
    w32_process_enter(self);
    if (old)
        *old = previous;
    return r;
}

static SIZE_T WINAPI VirtualQueryEx(HANDLE process, const void *addr, struct mbi *info, SIZE_T len)
{
    struct mbi m;
    struct w32_process *self = enter_target(process);
    if (!self)
        return 0;
    SIZE_T r = VirtualQuery(addr, &m, sizeof(m));
    w32_process_enter(self);
    if (r)
        memcpy(info, &m, MIN(len, sizeof(m)));
    return r ? MIN(len, sizeof(m)) : 0;
}

/* ReadProcessMemory and WriteProcessMemory, for this process or another: a page at a time through a kernel buffer; like
   Windows, a write to a read-only page lifts the protection for the copy */
bool w32_cross_copy(struct w32_process *p, void *to, const void *from, size_t n, bool write)
{
    uint8_t *bounce = kmalloc(4096);
    if (!bounce)
        return false;
    struct w32_process *self = w32;
    bool ok = true;
    while (n && ok) {
        uintptr_t remote = write ? (uintptr_t)to : (uintptr_t)from;
        size_t chunk = MIN(n, 4096 - (remote & 4095));
        if (write)
            memcpy(bounce, from, chunk);
        w32_process_enter(p);
        struct mbi m;
        if (!VirtualQuery((const void *)remote, &m, sizeof(m)) || m.state != MEM_COMMIT || (m.protect & 0x101)) {
            ok = false;
        } else if (write) {
            DWORD old = 0;
            bool lift = !(m.protect & 0xcc);
            if (lift)
                VirtualProtect((void *)remote, chunk, PAGE_EXECUTE_READWRITE, &old);
            memcpy((void *)remote, bounce, chunk);
            if (lift)
                VirtualProtect((void *)remote, chunk, old, &old);
        } else {
            memcpy(bounce, (const void *)remote, chunk);
        }
        w32_process_enter(self);
        if (ok && !write)
            memcpy(to, bounce, chunk);
        to = (uint8_t *)to + chunk;
        from = (const uint8_t *)from + chunk;
        n -= chunk;
    }
    kfree(bounce);
    return ok;
}

/* every page committed and not PAGE_NOACCESS or a guard page; write also needs a writable protection */
static BOOL bad_pointer(const void *p, SIZE_T size, bool write)
{
    if (!size)
        return FALSE;
    uint32_t a = (uint32_t)p, end = a + (uint32_t)size - 1;
    if (!p || end < a)
        return TRUE;
    for (uint32_t page = a & ~4095u;; page += 4096u) {
        struct mbi m;
        VirtualQuery((const void *)page, &m, sizeof(m));
        DWORD prot = m.protect & 0xffu;
        if (m.state != MEM_COMMIT || prot == 0x01u || (m.protect & 0x100u) ||
            (write && !(prot & (0x04u | 0x08u | 0x40u | 0x80u))))
            return TRUE;
        if (page >= (end & ~4095u))
            return FALSE;
    }
}

bool w32_readable(const void *p, size_t size)
{
    return !bad_pointer(p, size, false);
}

static BOOL WINAPI IsBadReadPtr(const void *p, SIZE_T size)
{
    return bad_pointer(p, size, false);
}

static BOOL WINAPI IsBadWritePtr(void *p, SIZE_T size)
{
    return bad_pointer(p, size, true);
}

static const struct w32_export virtual_exports[] = {
    W32_FN(VirtualAlloc),   W32_FN(VirtualFree),   W32_FN(VirtualProtect),   W32_FN(VirtualQuery),
    W32_FN(VirtualAllocEx), W32_FN(VirtualFreeEx), W32_FN(VirtualProtectEx), W32_FN(VirtualQueryEx),
    W32_FN(IsBadReadPtr),   W32_FN(IsBadWritePtr),
};

W32_EXPORTS(virtual_module, "kernel32.dll", virtual_exports);

#ifdef __x86_64__
/* For the NT driver host (kernel/ntk, 64-bit code), which reaches programs only through these: every value is a
   32-bit number, process pointers included (the kernel heap is below 4 GiB). */

/* a program by its process id: 1 with its main image's name and whether it is a 64-bit program */
uint32_t w32_ntk_process(uint32_t pid, char *name, uint32_t cap, uint32_t *wide)
{
    struct w32_process *p = w32_process_by_pid(pid);
    if (!p || p->dead || p->exiting)
        return 0;
    if (name && cap)
        str_copy(name, p->main ? p->main->name : p->tag, cap);
    if (wide)
        *wide = p->win64;
    return 1;
}

/* its PEB, the 64-bit one for a 64-bit program */
uint32_t w32_ntk_peb(uint32_t pid)
{
    struct w32_process *p = w32_process_by_pid(pid);
    return p ? (uint32_t)(uintptr_t)(p->win64 && p->peb64 ? p->peb64 : p->peb) : 0;
}

/* KeStackAttachProcess: run in the program's address space; what to hand back to w32_ntk_leave, 0 if none */
uint32_t w32_ntk_enter(uint32_t pid)
{
    struct w32_process *p = w32_process_by_pid(pid), *old = w32;
    if (!p || p->dead)
        return 0;
    w32_process_enter(p);
    return (uint32_t)(uintptr_t)old;
}

void w32_ntk_leave(uint32_t prev)
{
    if (prev)
        w32_process_enter((struct w32_process *)(uintptr_t)prev);
}

/* MmCopyVirtualMemory's half in another program: n bytes between its address remote and kernel memory local */
uint32_t w32_ntk_copy(uint32_t pid, uint32_t remote, uint32_t local, uint32_t n, uint32_t write)
{
    struct w32_process *p = w32_process_by_pid(pid);
    if (!p || p->dead)
        return 0;
    void *k = (void *)(uintptr_t)local, *u = (void *)(uintptr_t)remote;
    return w32_cross_copy(p, write ? u : k, write ? k : u, n, write) ? n : 0;
}

/* ZwAllocateVirtualMemory, ZwFreeVirtualMemory and ZwQueryVirtualMemory in the current program */
uint32_t w32_ntk_alloc(uint32_t base, uint32_t size, uint32_t type, uint32_t protect)
{
    return (uint32_t)(uintptr_t)VirtualAlloc((void *)(uintptr_t)base, size, type, protect);
}

uint32_t w32_ntk_free(uint32_t base, uint32_t size, uint32_t type)
{
    return VirtualFree((void *)(uintptr_t)base, size, type);
}

/* ZwProtectVirtualMemory in the current program: the old protection, 0 when the range is not committed */
uint32_t w32_ntk_protect(uint32_t base, uint32_t size, uint32_t protect, uint32_t *old)
{
    DWORD previous = 0;
    if (!VirtualProtect((void *)(uintptr_t)base, size, protect, &previous))
        return 0;
    *old = previous;
    return 1;
}

/* base, allocation base, allocation protection, size, state, protection, type */
uint32_t w32_ntk_query(uint32_t addr, uint32_t *out)
{
    struct mbi m;
    if (!VirtualQuery((const void *)(uintptr_t)addr, &m, sizeof(m)))
        return 0;
    out[0] = m.base, out[1] = m.allocation_base, out[2] = m.allocation_protect, out[3] = m.size;
    out[4] = m.state, out[5] = m.protect, out[6] = m.type;
    return 1;
}
#endif
