**Area:** Virtualization.framework
**Type:** Incorrect/Unexpected Behavior

## Title

VZVirtioTraditionalMemoryBalloonDevice: inflating the balloon never lowers the VM process's memory footprint

## Description

Lowering `VZVirtioTraditionalMemoryBalloonDevice.targetVirtualMachineMemorySize` makes a Linux guest give up memory: the guest's balloon driver inflates and MemFree drops. But the host never gets the memory back. The footprint of `com.apple.Virtualization.VirtualMachine` stays the same however long you wait. So the balloon can't be used to shrink an idle VM on the host, which is its purpose.

Cause, from the disassembly of the shipping binary (the arm64e slice has the same allocation flags and `madvise` calls; measured on Intel only) and the published xnu source:

1. **Guest RAM is ledger-tagged.** It is allocated in 128 MiB chunks with `mach_make_memory_entry_64(..., MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL, ...)`, then `mach_vm_map(..., VM_FLAGS_OVERWRITE | VM_MAKE_TAG(240), ...)`.
2. **The mapping entries get `use_pmap = FALSE`.** `vm_map_enter()` does this for ledger-tagged objects ("purgeable (or tagged) objects have their own ledgers", vm_map.c).
3. **The balloon's madvise is a no-op on those entries.** For inflated pages the balloon calls `madvise(addr, len, MADV_FREE_REUSABLE)`. `vm_map_reusable_pages()` skips entries with `!use_pmap`: it only increments `vm.reusable_pages_shared` and returns success. Nothing is freed or uncharged.

`MADV_FREE` (the `vm_map_msync(VM_SYNC_KILLPAGES)` path) has no such check. On memory allocated the same way, including after `hv_vm_map()`, it does release the pages: footprint drops once the pageout daemon reclaims them.

## Steps to reproduce

**A. Real VM**
1. Boot a Linux VM with 1 GiB RAM and a `VZVirtioTraditionalMemoryBalloonDeviceConfiguration`.
2. In the guest, allocate and free about 600 MiB, for example `dd if=/dev/zero of=/dev/null bs=600M count=1`.
3. Set `targetVirtualMachineMemorySize` to 200 MiB. The guest's MemFree drops to about 27 MiB, so the balloon inflated.
4. Watch `footprint <pid of com.apple.Virtualization.VirtualMachine>` and `sysctl vm.reusable_pages_shared`.

**B. Standalone** (attached `memtest.c`; build with `clang -framework Hypervisor`, ad-hoc sign with `com.apple.security.hypervisor`)
- `HV=1 ./memtest vz reusable 30` allocates 256 MiB like VZ and maps it into an `hv_vm`, dirties it, and runs `MADV_FREE_REUSABLE` on 128 MiB.
- `HV=1 ./memtest vz free 120` does the same with `MADV_FREE`.

## Expected

Footprint drops by roughly the inflated amount, as it does for `MADV_FREE_REUSABLE` on ordinary anonymous memory.

## Actual

Measured on a MacBook Pro (Intel Core i5-1038NG7, 16 GiB), macOS 26.7.3 (25G342).

- **A:** footprint 864–865 MB before and after inflating, unchanged after 60 s. During one inflate of about 168,000 pages, `vm.reusable_pages_shared` rose by 1,243.
- **B, footprint of the 256 MiB test region after advising 128 MiB of it:**

| advice | anonymous private memory | VZ-style + `hv_vm_map` |
|---|---|---|
| `MADV_FREE_REUSABLE` | 256 → 128 MiB at once | 257 MiB, unchanged after 33 s |
| `MADV_FREE` | 256 → 128 MiB (lazy) | 257 → 129 MiB at +123 s (lazy) |

## Suggested fix (any one)

- In the balloon inflate handler, release pages with `MADV_FREE`, or another discard that works on ledger-tagged objects, instead of `MADV_FREE_REUSABLE`.
- Make `vm_map_reusable_pages()` handle ledger-tagged `COPY_NONE` objects with no shadow, as it does `use_pmap` entries.
- Allocate guest RAM without `MAP_MEM_LEDGER_TAGGED`.

## Related request

Please also offer `VIRTIO_BALLOON_F_REPORTING` (free page reporting). The device currently offers only `VIRTIO_BALLOON_F_MUST_TELL_HOST` and `VIRTIO_BALLOON_F_DEFLATE_ON_OOM`. With reporting, guests could return free memory without a host-chosen target. It would need the same working discard.

## Attachments

- `memtest.c`
- `hv.entitlements`
