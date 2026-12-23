// Guest-touched vs host-touched pages under MADV_FREE, on VZ-style (ledger-tagged) memory.
// A 32-bit flat protected-mode guest (no paging) writes 1.5 GiB through EPT; the host then
// applies MADV_FREE and reports mincore() state and phys_footprint over time.
//   host         host writes the pages
//   guest        guest writes them
//   guest-unmap  guest writes them, hv_vm_unmap before MADV_FREE
//   guest-remap  guest writes them, then per 1 MiB piece (or STEP): hv_vm_unmap, MADV_FREE and
//                hv_vm_map straight back; the guest writes again without any further host call
//   balloon      guest writes them, then the host calls madvise like the VZ balloon does:
//                MADV_FREE_REUSABLE in 1 MiB pieces, waits, MADV_FREE_REUSE, and the guest
//                writes again. Run with DYLD_INSERT_LIBRARIES=libvzunmap.dylib to test it.
//                NOREUSE=1 skips MADV_FREE_REUSE: the guest reuses pages without telling the host.
//   overwrite    guest writes them, then per 1 MiB piece: hv_vm_unmap and mach_vm_map of fresh
//                anonymous memory over it (VM_FLAGS_OVERWRITE); later hv_vm_map back, guest writes again.
//                PART=2 overwrites every other piece only; TAGGED=1 uses ledger-tagged memory entries.
// STEP=n (host, guest, guest-unmap) calls MADV_FREE in n-byte pieces instead of once; 4096 = page by page.
// With one memory entry (no VZALLOC) the entry's resident and dirty page counts are printed too.
// VZALLOC=1 allocates like VZ: 128 MiB memory entries mapped over a reservation, ports released.
// usage: epttest host|guest|guest-unmap|guest-remap|balloon|overwrite [seconds]
#include <Hypervisor/hv.h>
#include <Hypervisor/hv_vmx.h>
#include <Hypervisor/hv_arch_vmx.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/memory_entry.h>
#include <mach/memory_object_types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MEM (2048ull << 20)
#define CODE 0x1000ull
#define DATA (1ull << 20)
#define DLEN (1536ull << 20)
#define CHUNK (128ull << 20)
#define PIECE (1ull << 20)

static uint64_t fp(void) {
    task_vm_info_data_t i; mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &c);
    return i.phys_footprint >> 20;
}

static mach_port_t entry_port; // whole guest RAM; not set with VZALLOC

static void state(const char *what, char *p) {
    size_t n = DLEN / 4096;
    char *v = malloc(n);
    if (mincore(p, DLEN, v)) { perror("mincore"); exit(1); }
    size_t in = 0, ref = 0, mod = 0, refo = 0, modo = 0;
    for (size_t i = 0; i < n; i++) {
        in += !!(v[i] & MINCORE_INCORE); ref += !!(v[i] & MINCORE_REFERENCED);
        mod += !!(v[i] & MINCORE_MODIFIED); refo += !!(v[i] & MINCORE_REFERENCED_OTHER);
        modo += !!(v[i] & MINCORE_MODIFIED_OTHER);
    }
    printf("%-22s footprint %4llu MiB  pages: incore %6zu ref %6zu mod %6zu ref_other %6zu mod_other %6zu\n",
           what, fp(), in, ref, mod, refo, modo);
    if (entry_port) {
        uint64_t res = 0, dirty = 0, swapped = 0;
        kern_return_t kr = mach_memory_entry_get_page_counts(entry_port, &res, &dirty, &swapped);
        if (kr) printf("%-22s get_page_counts -> 0x%x\n", "", kr);
        else printf("%-22s entry: resident %6llu dirty %6llu swapped %6llu\n", "", res, dirty, swapped);
    }
    free(v);
}

static long wired(void) {
    vm_statistics64_data_t v; mach_msg_type_number_t c = HOST_VM_INFO64_COUNT;
    host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&v, &c);
    return (long)v.wire_count;
}
static long wired_avg(void) { long s = 0; for (int i = 0; i < 5; i++) { s += wired(); usleep(200000); } return s / 5; }

static uint64_t cap2ctrl(uint64_t cap, uint64_t ctrl) { return (ctrl | (cap & 0xffffffff)) & (cap >> 32); }

#define CHK(x) do { hv_return_t r_ = (x); if (r_) { printf("%s -> 0x%x\n", #x, r_); exit(1); } } while (0)

static void guest_write(char *mem) {
    // mov edi, DATA; mov ecx, DLEN/4; mov eax, 0x5a5a5a5a; rep stosd; hlt
    uint8_t code[] = {0xBF, 0, 0, 0x10, 0, 0xB9, 0, 0, 0, 0x18, 0xB8, 0x5A, 0x5A, 0x5A, 0x5A, 0xF3, 0xAB, 0xF4};
    memcpy(mem + CODE, code, sizeof code);

    hv_vcpuid_t vcpu;
    CHK(hv_vcpu_create(&vcpu, HV_VCPU_DEFAULT));
    uint64_t pin, proc, proc2, entry;
    CHK(hv_vmx_read_capability(HV_VMX_CAP_PINBASED, &pin));
    CHK(hv_vmx_read_capability(HV_VMX_CAP_PROCBASED, &proc));
    CHK(hv_vmx_read_capability(HV_VMX_CAP_PROCBASED2, &proc2));
    CHK(hv_vmx_read_capability(HV_VMX_CAP_ENTRY, &entry));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_PIN_BASED, cap2ctrl(pin, 0)));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_CPU_BASED,
        cap2ctrl(proc, CPU_BASED_HLT | CPU_BASED_CR8_LOAD | CPU_BASED_CR8_STORE | CPU_BASED_SECONDARY_CTLS)));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_CPU_BASED2, cap2ctrl(proc2, CPU_BASED2_UNRESTRICTED)));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_VMENTRY_CONTROLS, cap2ctrl(entry, 0)));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_EXC_BITMAP, 0xffffffff));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_CR0_MASK, 0x60000000));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_CR0_SHADOW, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_CR4_MASK, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_CTRL_CR4_SHADOW, 0));

    // 32-bit flat segments, protected mode without paging.
    struct { uint32_t sel, base, limit, ar; } cs = {0x8, 0, 0xffffffff, 0xc09b}, ds = {0x10, 0, 0xffffffff, 0xc093};
#define SEG(n, s) \
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_##n, s.sel)); \
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_##n##_BASE, s.base)); \
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_##n##_LIMIT, s.limit)); \
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_##n##_AR, s.ar));
    SEG(CS, cs) SEG(DS, ds) SEG(ES, ds) SEG(SS, ds) SEG(FS, ds) SEG(GS, ds)
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_LDTR, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_LDTR_BASE, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_LDTR_LIMIT, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_LDTR_AR, 0x10000));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_TR, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_TR_BASE, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_TR_LIMIT, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_TR_AR, 0x8b));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_GDTR_BASE, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_GDTR_LIMIT, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_IDTR_BASE, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_IDTR_LIMIT, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_CR0, 0x21));   // PE | NE
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_CR3, 0));
    CHK(hv_vmx_vcpu_write_vmcs(vcpu, VMCS_GUEST_CR4, 0x2000)); // VMXE
    CHK(hv_vcpu_write_register(vcpu, HV_X86_RIP, CODE));
    CHK(hv_vcpu_write_register(vcpu, HV_X86_RFLAGS, 0x2));
    CHK(hv_vcpu_write_register(vcpu, HV_X86_RSP, 0));

    for (long i = 0; i < 10000000; i++) {
        CHK(hv_vcpu_run(vcpu));
        uint64_t reason;
        CHK(hv_vmx_vcpu_read_vmcs(vcpu, VMCS_RO_EXIT_REASON, &reason));
        if (reason == VMX_REASON_HLT) {
            uint64_t ecx; CHK(hv_vcpu_read_register(vcpu, HV_X86_RCX, &ecx));
            printf("guest halted, ecx=%llu (0 = all written)\n", ecx);
            CHK(hv_vcpu_destroy(vcpu));
            return;
        }
        if (reason != VMX_REASON_IRQ && reason != VMX_REASON_EPT_VIOLATION) {
            uint64_t rip; hv_vcpu_read_register(vcpu, HV_X86_RIP, &rip);
            printf("unexpected exit reason %llu at rip 0x%llx\n", reason, rip);
            exit(1);
        }
    }
    printf("guest did not halt\n");
    exit(1);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s host|guest|guest-unmap|guest-remap|balloon|overwrite [seconds]\n", argv[0]); return 2; }
    int secs = argc > 2 ? atoi(argv[2]) : 120;
    mach_vm_address_t a = 0;
    if (getenv("VZALLOC")) {
        if (mach_vm_allocate(mach_task_self(), &a, MEM, VM_FLAGS_ANYWHERE)) return 1;
        for (uint64_t off = 0; off < MEM; off += CHUNK) {
            memory_object_size_t size = CHUNK; mach_port_t port;
            if (mach_make_memory_entry_64(mach_task_self(), &size, 0,
                    MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL, &port, MACH_PORT_NULL)) return 1;
            mach_vm_address_t c = a + off;
            if (mach_vm_map(mach_task_self(), &c, CHUNK, 0, VM_FLAGS_OVERWRITE | VM_MAKE_TAG(240), port, 0, FALSE,
                            VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE)) return 1;
            mach_port_deallocate(mach_task_self(), port);
        }
    } else {
        memory_object_size_t size = MEM; mach_port_t port;
        if (mach_make_memory_entry_64(mach_task_self(), &size, 0,
                MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL, &port, MACH_PORT_NULL)) return 1;
        if (mach_vm_map(mach_task_self(), &a, MEM, 0, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(240), port, 0, FALSE,
                        VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE)) return 1;
        entry_port = port;
    }
    char *mem = (char *)a, *data = mem + DATA;
    CHK(hv_vm_create(HV_VM_DEFAULT));
    CHK(hv_vm_map(mem, 0, MEM, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));

    state("mapped", data);
    long w0 = wired_avg();
    int guest = !strncmp(argv[1], "guest", 5) || !strcmp(argv[1], "balloon") || !strcmp(argv[1], "overwrite");
    if (guest) guest_write(mem); else memset(data, 0x5a, DLEN);
    long w1 = wired_avg();
    printf("system wired pages: %ld -> %ld (delta %+ld pages = %+ld MiB; data is %llu pages)\n",
           w0, w1, w1 - w0, (w1 - w0) * 4096 / 1048576, DLEN / 4096);
    state("written", data);
    if (!strcmp(argv[1], "guest-unmap")) {
        CHK(hv_vm_unmap(0, MEM));
        long w2 = wired_avg();
        printf("after hv_vm_unmap: system wired %ld (delta from written %+ld MiB)\n", w2, (w2 - w1) * 4096 / 1048576);
        state("after hv_vm_unmap", data);
    }
    if (!strcmp(argv[1], "balloon")) {
        for (uint64_t o = 0; o < DLEN; o += 1 << 20)
            if (madvise(data + o, 1 << 20, MADV_FREE_REUSABLE)) { perror("madvise REUSABLE"); return 1; }
        state("after REUSABLE", data);
        for (int t = 0; t < secs; t += 15) { sleep(15); char l[32]; snprintf(l, sizeof l, "+%d s", t + 15); state(l, data); }
        for (uint64_t o = 0; o < DLEN && !getenv("NOREUSE"); o += 1 << 20)
            if (madvise(data + o, 1 << 20, MADV_FREE_REUSE)) { perror("madvise REUSE"); return 1; }
        state("after REUSE", data);
        guest_write(mem);
        size_t bad = 0;
        for (uint64_t o = 0; o < DLEN; o += 4096) bad += *(uint32_t *)(data + o) != 0x5a5a5a5a;
        printf("pages not written by the guest after REUSE: %zu\n", bad);
        state("guest wrote again", data);
        return bad != 0;
    }
    if (!strcmp(argv[1], "overwrite")) {
        int part = getenv("PART") ? atoi(getenv("PART")) : 1;
        uint64_t n = 0;
        for (uint64_t o = 0; o < DLEN; o += PIECE * part, n++) {
            CHK(hv_vm_unmap(DATA + o, PIECE));
            mach_vm_address_t x = (mach_vm_address_t)(data + o);
            mach_port_t np = MACH_PORT_NULL;
            if (getenv("TAGGED")) { // replacement allocated like VZ guest RAM
                memory_object_size_t ps = PIECE;
                if (mach_make_memory_entry_64(mach_task_self(), &ps, 0,
                        MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL, &np, MACH_PORT_NULL)) return 1;
            }
            kern_return_t kr = mach_vm_map(mach_task_self(), &x, PIECE, 0,
                VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE | VM_MAKE_TAG(240), np, 0, FALSE,
                VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_NONE);
            if (np) mach_port_deallocate(mach_task_self(), np);
            if (kr) { printf("mach_vm_map overwrite -> 0x%x\n", kr); return 1; }
        }
        printf("overwrote %llu MiB of %llu MiB written\n", n * PIECE >> 20, DLEN >> 20);
        state("after overwrite", data);
        for (int t = 0; t < secs; t += 5) { sleep(5); char l[32]; snprintf(l, sizeof l, "+%d s", t + 5); state(l, data); }
        for (uint64_t o = 0; o < DLEN; o += PIECE * part)
            CHK(hv_vm_map(data + o, DATA + o, PIECE, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
        guest_write(mem);
        size_t bad = 0;
        for (uint64_t o = 0; o < DLEN; o += 4096) bad += *(uint32_t *)(data + o) != 0x5a5a5a5a;
        printf("pages not written by the guest after re-map: %zu\n", bad);
        state("guest wrote again", data);
        return bad != 0;
    }
    printf("first data byte read by host: 0x%02x\n", (unsigned char)data[0]);
    state("after host read", data);
    uint64_t step = getenv("STEP") ? strtoull(getenv("STEP"), NULL, 0) : DLEN;
    int remap = !strcmp(argv[1], "guest-remap");
    if (remap && !getenv("STEP")) step = PIECE;
    if (!step || step % 4096 || DLEN % step) { fprintf(stderr, "bad STEP\n"); return 2; }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (uint64_t o = 0; o < DLEN; o += step) {
        if (remap) CHK(hv_vm_unmap(DATA + o, step));
        if (madvise(data + o, step, MADV_FREE)) { perror("madvise"); return 1; }
        if (remap) CHK(hv_vm_map(data + o, DATA + o, step, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
    }
    printf("MADV_FREE in %llu-byte pieces: %llu ms\n", step, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000000);
    state("after MADV_FREE", data);
    for (int t = 0; t < secs; t += 15) { sleep(15); char l[32]; snprintf(l, sizeof l, "+%d s", t + 15); state(l, data); }
    if (!guest) return 0;
    if (!strcmp(argv[1], "guest-unmap")) CHK(hv_vm_map(mem, 0, MEM, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
    guest_write(mem);
    state("guest wrote again", data);
    size_t bad = 0;
    for (uint64_t o = 0; o < DLEN; o += 4096) bad += *(uint32_t *)(data + o) != 0x5a5a5a5a;
    printf("pages not written by the guest: %zu\n", bad);
    return bad != 0;
}
