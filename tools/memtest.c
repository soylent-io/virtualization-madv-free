// Allocates memory like Virtualization.framework guest RAM, dirties it, applies an madvise
// to half of it, and reports phys_footprint and reusable counters.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/memory_object_types.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <Hypervisor/hv.h>

#define SZ (256ull << 20)

static uint64_t fp(void) {
    task_vm_info_data_t i; mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &c)) return 0;
    return i.phys_footprint >> 20;
}
static long long sc(const char *n) { long long v = 0; size_t l = sizeof v; sysctlbyname(n, &v, &l, NULL, 0); return v; }
static void report(const char *what) {
    printf("%-28s footprint %4llu MiB  reusable_pages_shared %lld  free_shared %lld  reusable_count %lld\n",
           what, fp(), sc("vm.reusable_pages_shared"), sc("vm.free_shared"), sc("vm.page_reusable_count"));
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s vz|anon reusable|free|dontneed|pageout|zero|none\n", argv[0]); return 2; }
    char *base = NULL;
    if (!strcmp(argv[1], "vz")) {
        memory_object_size_t size = SZ; mach_port_t port = MACH_PORT_NULL;
        kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, 0,
            MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL, &port, MACH_PORT_NULL);
        if (kr) { printf("mach_make_memory_entry_64: %d %s\n", kr, mach_error_string(kr)); return 1; }
        mach_vm_address_t a = 0;
        kr = mach_vm_map(mach_task_self(), &a, SZ, 0, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(240), port, 0, FALSE,
                         VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE);
        if (kr) { printf("mach_vm_map: %d %s\n", kr, mach_error_string(kr)); return 1; }
        mach_port_deallocate(mach_task_self(), port);
        base = (char *)a;
        if (getenv("VMMAP")) {
            char cmd[128]; snprintf(cmd, sizeof cmd, "vmmap -wide %d 2>/dev/null | grep 'Memory Tag 240' | head -1", getpid()); fflush(stdout); system(cmd);
        }
        if (getenv("HV")) {
            hv_return_t h = hv_vm_create(HV_VM_DEFAULT);
            if (h == HV_SUCCESS) h = hv_vm_map(base, 0, SZ, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
            printf("hv_vm_create+hv_vm_map -> 0x%x\n", h); fflush(stdout);
            char cmd[128]; snprintf(cmd, sizeof cmd, "vmmap -wide %d 2>/dev/null | grep 'Memory Tag 240'", getpid()); system(cmd);
        }
    } else {
        base = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    }
    report("allocated");
    memset(base, 0x5a, SZ);
    report("dirtied 256 MiB");
    int adv = -1; const char *a = argv[2];
    if (!strcmp(a, "reusable")) adv = MADV_FREE_REUSABLE;
    else if (!strcmp(a, "free")) adv = MADV_FREE;
    else if (!strcmp(a, "dontneed")) adv = MADV_DONTNEED;
    else if (!strcmp(a, "pageout")) adv = MADV_PAGEOUT;
    else if (!strcmp(a, "zero")) adv = MADV_ZERO;
    if (adv >= 0) {
        int r = madvise(base, SZ / 2, adv);
        printf("madvise(%s) on 128 MiB -> %d%s\n", a, r, r ? " (error)" : "");
    }
    report("right after");
    int secs = argc > 3 ? atoi(argv[3]) : 13;
    for (int t = 0; t < secs; ) { int d = t < 3 ? 3 : 15; sleep(d); t += d; char l[32]; snprintf(l, sizeof l, "+%d s", t); report(l); }
    printf("first byte of advised half: 0x%02x\n", (unsigned char)base[0]);
    report("after touching 1 page");
    return 0;
}
