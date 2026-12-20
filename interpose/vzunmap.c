// vzunmap: interposer for the Virtualization.framework VM service.
// Guest pages stay resident while mapped in EPT, even after MADV_FREE. This library
// removes ballooned pages from the guest physical map before freeing them and maps
// them back when the balloon deflates.
//   madvise(MADV_FREE_REUSABLE | MADV_FREE) on guest RAM -> hv_vm_unmap + madvise(MADV_FREE)
//   madvise(MADV_FREE_REUSE) on guest RAM               -> hv_vm_map (unmapped pages only)
// MADV_FREE is lazy. A guest RAM chunk (one VZ memory entry, 128 MiB) whose pages are all
// ballooned is replaced at once with a fresh entry, which frees the old one immediately.
// Guest RAM is learned from hv_vm_map calls, chunks from mach_vm_map. Other calls pass through.
// Disabled when /Library/Application Support/virtualization-madv-free/vzunmap.disable exists.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <errno.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static uint64_t PG; // host page size: unmap granularity
#define MAXR 256

typedef uint64_t hv_flags_t;
typedef int hv_return_t; // same shape on x86_64 and arm64
hv_return_t hv_vm_map(void *uva, uint64_t gpa, size_t size, hv_flags_t flags);
hv_return_t hv_vm_unmap(uint64_t gpa, size_t size);
hv_return_t hv_vm_protect(uint64_t gpa, size_t size, hv_flags_t flags);

typedef struct {
    uintptr_t uva;
    uint64_t gpa, size;
    hv_flags_t flags;
    uint64_t *gone; // bit per page: unmapped by us
} region_t;

static region_t R[MAXR];
static int nr;
static os_unfair_lock L = OS_UNFAIR_LOCK_INIT;
static os_log_t lg;
static int off;
static uint64_t n_unmap, n_map, pg_unmapped;

#define MAXC 1024
#define GUEST_TAG 240
static struct { uintptr_t va; uint64_t size; } C[MAXC]; // guest RAM chunks
static int nc;
static uint64_t n_replaced;

__attribute__((constructor)) static void init(void) {
    PG = (uint64_t)getpagesize();
    lg = os_log_create("io.soylent.vzunmap", "balloon");
    off = access("/Library/Application Support/virtualization-madv-free/vzunmap.disable", F_OK) == 0;
    os_log(lg, "vzunmap loaded%{public}s", off ? " (disabled)" : "");
}

static int gone(region_t *r, uint64_t i) { return (r->gone[i / 64] >> (i % 64)) & 1; }
static void setgone(region_t *r, uint64_t i, int v) {
    if (v) r->gone[i / 64] |= 1ull << (i % 64); else r->gone[i / 64] &= ~(1ull << (i % 64));
}

static hv_return_t my_hv_vm_map(void *uva, uint64_t gpa, size_t size, hv_flags_t flags) {
    hv_return_t ret = hv_vm_map(uva, gpa, size, flags);
    if (ret || off) return ret;
    os_unfair_lock_lock(&L);
    int known = 0;
    for (int i = 0; i < nr; i++)
        if ((uintptr_t)uva >= R[i].uva && (uintptr_t)uva + size <= R[i].uva + R[i].size &&
            gpa - R[i].gpa == (uintptr_t)uva - R[i].uva) known = 1; // our own remap, or VZ re-mapping a part
    if (!known && nr < MAXR && size % PG == 0 && (uintptr_t)uva % PG == 0) {
        uint64_t *g = calloc((size / PG + 63) / 64, 8);
        if (g) R[nr++] = (region_t){(uintptr_t)uva, gpa, size, flags, g};
        os_log(lg, "region uva 0x%lx gpa 0x%llx size 0x%zx flags 0x%llx", (uintptr_t)uva, gpa, size, flags);
    }
    os_unfair_lock_unlock(&L);
    return ret;
}

static kern_return_t my_mach_vm_map(vm_map_t map, mach_vm_address_t *addr, mach_vm_size_t size, mach_vm_offset_t mask,
                                    int flags, mem_entry_name_port_t obj, memory_object_offset_t off_, boolean_t copy,
                                    vm_prot_t cur, vm_prot_t max, vm_inherit_t inh) {
    kern_return_t kr = mach_vm_map(map, addr, size, mask, flags, obj, off_, copy, cur, max, inh);
    if (kr || off || map != mach_task_self() || obj == MACH_PORT_NULL || copy) return kr;
    int tag;
    VM_GET_FLAGS_ALIAS(flags, tag);
    if (tag != GUEST_TAG || size % PG) return kr;
    os_unfair_lock_lock(&L);
    if (nc < MAXC) { C[nc].va = (uintptr_t)*addr; C[nc].size = size; nc++; }
    os_unfair_lock_unlock(&L);
    return kr;
}

// With L held: replace every chunk in [a, a+len) whose pages are all unmapped with a fresh
// memory entry. The old entry loses its last mapping and is freed.
static void replace_ballooned_chunks(uintptr_t a, size_t len) {
    for (int c = 0; c < nc; c++) {
        uintptr_t cv = C[c].va, ce = cv + C[c].size;
        if (ce <= a || a + len <= cv) continue;
        for (int i = 0; i < nr; i++) {
            region_t *r = &R[i];
            if (cv < r->uva || ce > r->uva + r->size) continue;
            uint64_t p = (cv - r->uva) / PG, end = (ce - r->uva) / PG;
            while (p < end && gone(r, p)) p++;
            if (p < end) break; // part of the chunk is still guest memory
            memory_object_size_t sz = C[c].size;
            mach_port_t port;
            kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &sz, 0,
                MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL, &port, MACH_PORT_NULL);
            if (!kr) {
                mach_vm_address_t x = cv;
                kr = mach_vm_map(mach_task_self(), &x, C[c].size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE |
                    VM_MAKE_TAG(GUEST_TAG), port, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE);
                mach_port_deallocate(mach_task_self(), port);
            }
            if (kr) os_log_error(lg, "replacing chunk 0x%lx -> 0x%x", cv, kr);
            else if (++n_replaced % 16 == 1) os_log(lg, "chunks replaced %llu", n_replaced);
            break;
        }
    }
}

static hv_return_t my_hv_vm_unmap(uint64_t gpa, size_t size) {
    hv_return_t ret = hv_vm_unmap(gpa, size);
    if (off) return ret;
    os_unfair_lock_lock(&L);
    for (int i = 0; i < nr; i++)
        if (R[i].gpa >= gpa && R[i].gpa + R[i].size <= gpa + size) { // whole region removed by VZ
            os_log(lg, "region gpa 0x%llx removed", R[i].gpa);
            free(R[i].gone);
            R[i--] = R[--nr];
        }
    os_unfair_lock_unlock(&L);
    return ret;
}

static hv_return_t my_hv_vm_protect(uint64_t gpa, size_t size, hv_flags_t flags) {
    hv_return_t ret = hv_vm_protect(gpa, size, flags);
    if (off || ret) return ret;
    os_unfair_lock_lock(&L);
    for (int i = 0; i < nr; i++)
        if (gpa <= R[i].gpa && R[i].gpa + R[i].size <= gpa + size) R[i].flags = flags;
        else if (gpa < R[i].gpa + R[i].size && R[i].gpa < gpa + size)
            os_log(lg, "partial hv_vm_protect gpa 0x%llx size 0x%zx flags 0x%llx", gpa, size, flags);
    os_unfair_lock_unlock(&L);
    return ret;
}

// Unmaps (free=1) or maps back (free=0) the pages of [a, a+len) that are guest RAM.
// Returns 1 if any part of the range was guest RAM.
static int balloon(uintptr_t a, size_t len, int free) {
    int hit = 0;
    os_unfair_lock_lock(&L);
    for (int i = 0; i < nr; i++) {
        region_t *r = &R[i];
        uintptr_t s = a > r->uva ? a : r->uva, e = a + len < r->uva + r->size ? a + len : r->uva + r->size;
        s = (s + PG - 1) & ~(PG - 1); e &= ~(PG - 1);
        if (s >= e) continue;
        hit = 1;
        // Runs of pages whose state must change.
        for (uint64_t p = (s - r->uva) / PG, end = (e - r->uva) / PG; p < end;) {
            if (gone(r, p) == free) { p++; continue; }
            uint64_t q = p;
            while (q < end && gone(r, q) != free) q++;
            hv_return_t ret = free ? hv_vm_unmap(r->gpa + p * PG, (q - p) * PG)
                                   : hv_vm_map((void *)(r->uva + p * PG), r->gpa + p * PG, (q - p) * PG, r->flags);
            if (ret) {
                os_log_error(lg, "%{public}s gpa 0x%llx size 0x%llx -> 0x%x", free ? "hv_vm_unmap" : "hv_vm_map",
                             r->gpa + p * PG, (q - p) * PG, ret);
                if (!free) abort(); // the guest owns these pages again; never let it hit a hole
                break;
            }
            for (uint64_t k = p; k < q; k++) setgone(r, k, free);
            if (free) { n_unmap++; pg_unmapped += q - p; } else { n_map++; pg_unmapped -= q - p; }
            p = q;
        }
    }
    uint64_t u = n_unmap, m = n_map, g = pg_unmapped;
    os_unfair_lock_unlock(&L);
    if (hit && ((u + m) % 4096 == 1)) os_log(lg, "unmaps %llu maps %llu pages unmapped %llu", u, m, g);
    return hit;
}

// Logged when an inflate starts and 60 s later.
static _Atomic uint64_t d_calls, d_err, d_pages;
static _Atomic int d_pending;

static void report(const char *when) {
    os_log(lg, "%{public}s: MADV_FREE calls %llu errors %llu pages %llu, unmapped now %llu, chunks replaced %llu",
           when, (uint64_t)d_calls, (uint64_t)d_err, (uint64_t)d_pages, pg_unmapped, n_replaced);
}

static int free_range(void *addr, size_t len) {
    int ret = madvise(addr, len, MADV_FREE), e = errno;
    os_unfair_lock_lock(&L);
    replace_ballooned_chunks((uintptr_t)addr, len);
    os_unfair_lock_unlock(&L);
    d_calls++; d_pages += len / PG;
    if (ret) d_err++;
    int zero = 0;
    if (atomic_compare_exchange_strong(&d_pending, &zero, 1)) {
        report("inflate starts");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
            report("+60 s");
            d_pending = 0;
        });
    }
    errno = e;
    return ret;
}

static int my_madvise(void *addr, size_t len, int advice) {
    if (!off) {
        if ((advice == MADV_FREE_REUSABLE || advice == MADV_FREE) && balloon((uintptr_t)addr, len, 1))
            return free_range(addr, len);
        if (advice == MADV_FREE_REUSE) balloon((uintptr_t)addr, len, 0);
    }
    return madvise(addr, len, advice);
}

#define INTERPOSE(n) \
    __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *a, *b; } \
    interpose_##n = {(const void *)my_##n, (const void *)n};
INTERPOSE(hv_vm_map)
INTERPOSE(hv_vm_unmap)
INTERPOSE(hv_vm_protect)
INTERPOSE(madvise)
INTERPOSE(mach_vm_map)
