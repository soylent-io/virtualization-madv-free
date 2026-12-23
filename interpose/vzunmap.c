// vzunmap: interposer for the Virtualization.framework VM service.
// Guest-written pages stay dirty while mapped in EPT, even after MADV_FREE. This library takes
// ballooned pages out of the guest physical map, frees them and maps them straight back. They
// stay clean and reclaimable until the guest writes them, so the guest never hits a hole.
//   madvise(MADV_FREE_REUSABLE | MADV_FREE) on guest RAM -> hv_vm_unmap + MADV_FREE + hv_vm_map
//   madvise(MADV_FREE_REUSE) on guest RAM               -> pages no longer count as ballooned
// MADV_FREE is lazy. A guest RAM chunk (one VZ memory entry, 128 MiB) whose pages are all
// ballooned is replaced at once with a fresh entry, which frees the old one immediately. This
// relies on the guest deflating before it reuses pages (VIRTIO_BALLOON_F_MUST_TELL_HOST).
// The host app can also ask for reported free pages to be freed, see vzunmap_mailbox.h. Chunks
// are never replaced for those: the guest reuses them without telling the host.
// Guest RAM is learned from hv_vm_map calls, chunks from mach_vm_map. Other calls pass through.
// Disabled when /Library/Application Support/virtualization-madv-free/vzunmap.disable exists.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <os/lock.h>
#include <os/log.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <notify.h>
#include "vzunmap_mailbox.h"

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
    uint64_t *gone; // bit per page: ballooned
} region_t;

static region_t R[MAXR];
static int nr;
static os_unfair_lock L = OS_UNFAIR_LOCK_INIT;
static os_log_t lg;
static int off;
static uint64_t pg_ballooned;
static void listen_for_requests(void);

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
            gpa - R[i].gpa == (uintptr_t)uva - R[i].uva) known = 1; // VZ re-mapping a part
    if (!known && nr < MAXR && size % PG == 0 && (uintptr_t)uva % PG == 0) {
        uint64_t *g = calloc((size / PG + 63) / 64, 8);
        if (g) R[nr++] = (region_t){(uintptr_t)uva, gpa, size, flags, g};
        static int listening;
        if (!listening++) listen_for_requests();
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

// The guest owns the rest of the region: never leave a hole behind.
static void map_back(region_t *r, uint64_t page, uint64_t n) {
    hv_return_t ret = hv_vm_map((void *)(r->uva + page * PG), r->gpa + page * PG, n * PG, r->flags);
    if (!ret) return;
    os_log_error(lg, "hv_vm_map gpa 0x%llx size 0x%llx -> 0x%x", r->gpa + page * PG, n * PG, ret);
    abort();
}

static int unmap(region_t *r, uint64_t page, uint64_t n) {
    hv_return_t ret = hv_vm_unmap(r->gpa + page * PG, n * PG);
    if (ret) os_log_error(lg, "hv_vm_unmap gpa 0x%llx size 0x%llx -> 0x%x", r->gpa + page * PG, n * PG, ret);
    return ret;
}

// With L held: replace every chunk in [a, a+len) whose pages are all ballooned with a fresh
// memory entry. The old entry loses its last mapping and is freed.
static void replace_ballooned_chunks(uintptr_t a, size_t len) {
    for (int c = 0; c < nc; c++) {
        uintptr_t cv = C[c].va, ce = cv + C[c].size;
        if (ce <= a || a + len <= cv) continue;
        for (int i = 0; i < nr; i++) {
            region_t *r = &R[i];
            if (cv < r->uva || ce > r->uva + r->size) continue;
            uint64_t first = (cv - r->uva) / PG, end = (ce - r->uva) / PG, p = first;
            while (p < end && gone(r, p)) p++;
            if (p < end) break; // part of the chunk is still guest memory
            if (unmap(r, first, end - first)) break; // EPT would keep the old entry's pages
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
            map_back(r, first, end - first);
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
            for (uint64_t k = 0; k < R[i].size / PG; k++) pg_ballooned -= gone(&R[i], k);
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

// Logged when an inflate starts and 60 s later.
static _Atomic uint64_t d_calls, d_err, d_pages;
static _Atomic int d_pending;

static void report(const char *when) {
    os_log(lg, "%{public}s: MADV_FREE calls %llu errors %llu pages %llu, ballooned now %llu, chunks replaced %llu",
           when, (uint64_t)d_calls, (uint64_t)d_err, (uint64_t)d_pages, pg_ballooned, n_replaced);
}

// Frees (inflate=1) or takes back (inflate=0) the pages of [a, a+len) that are guest RAM.
// Returns 1 if any part of the range was guest RAM.
static int balloon(uintptr_t a, size_t len, int inflate) {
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
            if (gone(r, p) == inflate) { p++; continue; }
            uint64_t q = p;
            while (q < end && gone(r, q) != inflate) q++;
            if (inflate) {
                if (unmap(r, p, q - p)) break;
                d_calls++; d_pages += q - p;
                if (madvise((void *)(r->uva + p * PG), (q - p) * PG, MADV_FREE)) d_err++;
                map_back(r, p, q - p);
                pg_ballooned += q - p;
            } else pg_ballooned -= q - p;
            for (uint64_t k = p; k < q; k++) setgone(r, k, inflate);
            p = q;
        }
    }
    if (hit && inflate) replace_ballooned_chunks(a, len);
    os_unfair_lock_unlock(&L);
    int zero = 0;
    if (hit && inflate && atomic_compare_exchange_strong(&d_pending, &zero, 1)) {
        report("inflate starts");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
            report("+60 s");
            d_pending = 0;
        });
    }
    return hit;
}

static _Atomic uint64_t f_calls, f_pages, f_rejected;

// Host address of [gpa, gpa+len) if one region holds all of it. L held.
static region_t *region_at(uint64_t gpa, uint64_t len) {
    for (int i = 0; i < nr; i++)
        if (gpa >= R[i].gpa && len <= R[i].size && gpa - R[i].gpa <= R[i].size - len) return &R[i];
    return NULL;
}

static int free_reported(uint64_t gpa, uint64_t len) {
    region_t *r = region_at(gpa, len);
    uint64_t p = (gpa - r->gpa) / PG, n = len / PG;
    if (unmap(r, p, n)) return 1;
    int ret = madvise((void *)(r->uva + p * PG), n * PG, MADV_FREE);
    map_back(r, p, n);
    f_pages += n;
    return ret;
}

static void handle_request(uint64_t st) {
    uint64_t page = (st & 0xffffffff) << 12;
    os_unfair_lock_lock(&L);
    region_t *r = region_at(page, sizeof(vzunmap_mailbox_t));
    vzunmap_mailbox_t *m = r ? (void *)(r->uva + (page - r->gpa)) : NULL, c;
    uint32_t want = VZ_REQUEST;
    // Every VM service gets the notification; only one has this request in its guest RAM.
    if (!m || m->magic != VZUNMAP_MAGIC || (uint32_t)m->nonce != st >> 32 ||
        !atomic_compare_exchange_strong(&m->state, &want, VZ_BUSY)) goto out;
    memcpy(&c, m, sizeof c);
    int bad = c.n > VZUNMAP_MAXN;
    uint64_t keep = page & ~(PG - 1);
    for (uint32_t i = 0; !bad && i < c.n; i++)
        bad = !c.r[i].len || (c.r[i].gpa | c.r[i].len) % PG || !region_at(c.r[i].gpa, c.r[i].len);
    for (uint32_t i = 0; !bad && i < c.n; i++) {
        uint64_t a = c.r[i].gpa, e = a + c.r[i].len;
        if (keep >= a && keep < e) { // not the mailbox page
            if (keep > a) bad |= free_reported(a, keep - a);
            a = keep + PG;
        }
        if (a < e) bad |= free_reported(a, e - a);
    }
    if (bad) f_rejected++;
    if (++f_calls % 64 == 1 || bad)
        os_log(lg, "reported: requests %llu failed %llu pages freed %llu", (uint64_t)f_calls, (uint64_t)f_rejected, (uint64_t)f_pages);
    atomic_store(&m->state, bad ? VZ_FAILED : VZ_DONE);
out:
    os_unfair_lock_unlock(&L);
}

static void listen_for_requests(void) {
    int token;
    uint32_t e = notify_register_dispatch(VZUNMAP_NOTIFY, &token, dispatch_queue_create("io.soylent.vzunmap", NULL), ^(int t) {
        uint64_t st = 0;
        if (!notify_get_state(t, &st)) handle_request(st);
    });
    if (e) os_log_error(lg, "notify_register_dispatch -> %u", e);
}

static int my_madvise(void *addr, size_t len, int advice) {
    if (!off) {
        if ((advice == MADV_FREE_REUSABLE || advice == MADV_FREE) && balloon((uintptr_t)addr, len, 1)) return 0;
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
