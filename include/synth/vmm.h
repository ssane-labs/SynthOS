#ifndef SYNTH_VMM_H
#define SYNTH_VMM_H

#include <synth/types.h>

#define VMM_PAGE 4096u
#define VMM_USER_START 0x00400000u
#define VMM_USER_END 0xb0000000u

bool vmm_available(void);
int vmm_map(uintptr_t vaddr, void *kernel_memory, size_t size);
void vmm_unmap(uintptr_t vaddr, size_t size);
bool vmm_range_free(uintptr_t vaddr, size_t size);
void *vmm_map_phys(uint32_t phys, size_t size);
void *vmm_map_phys64(uint64_t phys, size_t size);
void *vmm_map_framebuffer(uint64_t phys, size_t size);
bool vmm_pae(void);
size_t vmm_high_pages(void);
size_t vmm_high_total_pages(void);
bool vmm_frames_alloc(uint32_t *pfns, size_t n);
void vmm_frames_free(const uint32_t *pfns, size_t n);
/* a big buffer outside the kernel heap (a language model): contiguous memory above it, NULL where there is none */
void *vmm_big_alloc(size_t size);
void vmm_big_free(void *ptr, size_t size);
int vmm_map_frames(uintptr_t vaddr, const uint32_t *pfns, size_t n);
int vmm_map_user_phys(uintptr_t vaddr, uint64_t phys, uint32_t uncached); /* x86_64 only */
uint32_t vmm_long_mode_root(void);
uint32_t vmm_pae_root(void);
uint32_t vmm_phys(const void *ptr);
uint64_t vmm_phys_any(uint64_t vaddr); /* a program's pages above 4 GiB too; 0 where none is present */

struct vmm_space;
struct vmm_space *vmm_space_create(void);
struct vmm_space *vmm_space_current(void);
void vmm_space_switch(struct vmm_space *s);
void vmm_space_destroy(struct vmm_space *s);
void vmm_space_set_commit(uintptr_t start, size_t size);
void vmm_release(uintptr_t start, size_t size);
bool vmm_commit_fault(uintptr_t address);
bool vmm_mapped(uintptr_t address);
int vmm_map_pages(uintptr_t vaddr, void *const *pages, size_t count, bool cow);
void vmm_make_cow(uintptr_t vaddr, size_t size);
/* which of count pages from vaddr (this address space) were written since the last call: dirty[i] set to 1 or 0, the
   processor's dirty bits cleared; returns how many were */
size_t vmm_take_dirty(uintptr_t vaddr, size_t count, uint8_t *dirty);
bool vmm_cow_fault(uintptr_t address);
void vmm_set_commit_hook(bool (*fn)(uintptr_t address));
void vmm_set_map_hook(bool (*fn)(uintptr_t address));
int vmm_commit_range(uintptr_t start, size_t size);
bool vmm_high_fault(uint64_t address);
void vmm_set_high_hook(bool (*fn)(uint64_t address));
int vmm_high_alias(uint64_t vaddr, uintptr_t low);
void vmm_high_unmap(uint64_t vaddr, uint64_t size);
int vmm_kernel_alias(uint64_t vaddr, uintptr_t low); /* x86_64: one page in the top half, in every space */

void *kmalloc_pages(size_t size);
void *kmalloc_pages_uninit(size_t size);
void kfree_pages(void *ptr);

#endif
