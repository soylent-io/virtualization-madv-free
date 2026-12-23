**Area:** Virtualization.framework
**Type:** Incorrect/Unexpected Behavior

## Title

VZVirtioTraditionalMemoryBalloonDevice: memory taken by the balloon is never returned to macOS

## Description

Lowering `VZVirtioTraditionalMemoryBalloonDevice.targetVirtualMachineMemorySize` makes a Linux guest give up memory: the guest's balloon driver inflates and MemFree drops. But the host never gets the memory back: the footprint of `com.apple.Virtualization.VirtualMachine` stays the same however long you wait, and even under critical memory pressure. So the balloon can't be used to shrink an idle VM on the host, which is its purpose.

Cause, from the disassembly of the shipping binary (the arm64e slice has the same allocation flags and `madvise` calls; measured on Intel only) and the published xnu source:

1. **Guest RAM is ledger-tagged.** It is allocated in 128 MiB chunks with `mach_make_memory_entry_64(..., MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL, ...)`, then `mach_vm_map(..., VM_FLAGS_OVERWRITE | VM_MAKE_TAG(240), ...)`.
2. **The mapping entries get `use_pmap = FALSE`.** `vm_map_enter()` does this for ledger-tagged objects ("purgeable (or tagged) objects have their own ledgers", vm_map.c).
3. **The balloon's madvise is a no-op on those entries.** For inflated pages the balloon calls `madvise(addr, len, MADV_FREE_REUSABLE)`. `vm_map_reusable_pages()` skips entries with `!use_pmap`: it only increments `vm.reusable_pages_shared` and returns success. Nothing is freed or uncharged.

4. **`MADV_FREE` alone doesn't help either: the EPT mapping keeps the pages.** Pages the guest has written stay referenced and modified while they're mapped into the guest, so pageout never frees them. With the shipping binary patched to call `MADV_FREE` on inflate (SIP disabled, ad-hoc signed), a real VM returned only ~40 MB of ~560 MiB ballooned under critical memory pressure. In a standalone test (B), calling `hv_vm_unmap()` before `MADV_FREE` made the same pages reclaimable. Guest RAM is not wired.

Doing exactly that inside the VM service fixes it: a library that calls `hv_vm_unmap()`, `MADV_FREE` and `hv_vm_map()` on inflated pages lets macOS reclaim the ballooned memory under pressure (see Actual).

## Steps to reproduce

**A. Real VM**
1. Boot a Linux VM with 1 GiB RAM and a `VZVirtioTraditionalMemoryBalloonDeviceConfiguration`.
2. In the guest, allocate and free about 600 MiB, for example `dd if=/dev/zero of=/dev/null bs=600M count=1`.
3. Set `targetVirtualMachineMemorySize` to 200 MiB. The guest's MemFree drops to about 27 MiB, so the balloon inflated.
4. Watch `footprint <pid of com.apple.Virtualization.VirtualMachine>` and `sysctl vm.reusable_pages_shared`.

**B. Standalone** (attached `epttest.c`; build with `clang -framework Hypervisor`, ad-hoc sign with `com.apple.security.hypervisor`): 2 GiB allocated like VZ and mapped with `hv_vm_map()`; a minimal guest writes 1.5 GiB; then `MADV_FREE`.
- `./epttest guest 180`: pages stay mapped in EPT.
- `./epttest guest-unmap 180`: `hv_vm_unmap()` before `MADV_FREE`.
- `./epttest guest-remap 180`: the same, then `hv_vm_map()` right after `MADV_FREE`.
- `./epttest host 180`: control; the host writes the pages.

## Expected

Footprint drops by roughly the inflated amount, at the latest when macOS needs the memory.

## Actual

Measured on a MacBook Pro (Intel Core i5-1038NG7, 16 GiB), macOS 26.7.3 (25G342).

- **A:** footprint 864–865 MB before and after inflating, unchanged after 60 s. During one inflate of about 168,000 pages, `vm.reusable_pages_shared` rose by 1,243.
- **B,** no added memory pressure except in the last row, `mincore()` counts after `MADV_FREE`:

| case | referenced / modified pages | footprint |
|---|---|---|
| host wrote the pages | 0 / 0 | freed |
| guest wrote them, still mapped in EPT | 393k / 393k | 1537 MiB, unchanged for 180 s |
| guest wrote them, `hv_vm_unmap` before `MADV_FREE` | 0 / 0 | 1537 → 1 MiB in 165 s |
| the same, mapped back right after `MADV_FREE` | 0 / 0 | 1537 → 644 MiB under pressure (7 GiB of random data for 10 s) |

- **Real VM with an earlier build of the library, which mapped the pages back only on deflate** (2 GiB guest wrote 1500 MiB, target 300 MiB), then a process filled free memory plus extra with incompressible data:

| pressure | VM footprint | swap used |
|---|---|---|
| none | 1812 MB | 0 |
| free + 1.5 GiB | 873 MB | 0 |
| free + 3 GiB | 314 MB (309 MB after boot) | 2.25 MB |

- **Real VM with the current library, which maps the pages straight back** (4 CPUs, 2 GiB, after a mixed load, target 300 MiB): 1869 → 1858 MB without pressure, 396 MB after filling 7 GiB of host memory. File checksums stayed correct through six inflate/deflate cycles under load.

## Requested fix

In the balloon device:
1. **Inflate:** remove the inflated guest-physical ranges from the guest's memory map (`hv_vm_unmap` or its internal equivalent), discard the host pages with a call that works on this memory, and map the ranges back before completing the request. The pages stay clean and reclaimable until the guest writes them. `MADV_FREE` works; `MADV_FREE_REUSABLE`, `MADV_DONTNEED` and `MADV_ZERO` don't. On Apple Silicon only whole 16 KiB host pages can be unmapped, so 4 KiB balloon pages need coalescing.
2. **Deflate:** nothing to remap, and a guest that touches an inflated page doesn't hit a hole. Only replacing whole chunks (below) depends on the guest deflating before it reuses pages. Linux does: `leak_balloon()` → `tell_host()` blocks until the host completes the request, as `VIRTIO_BALLOON_F_MUST_TELL_HOST` requires, and VZ offers that feature.

`MADV_FREE` is lazy, so the footprint drops only when macOS needs memory. The interposer frees fully ballooned 128 MiB chunks at once by mapping a fresh memory entry over them (real VM: 1799 → 520 MB within 2 s). Returning every page immediately would need an immediate discard for ledger-tagged memory, for example `vm_map_reusable_pages()` handling `use_pmap = FALSE` entries.

## Related request

Please also offer `VIRTIO_BALLOON_F_REPORTING` (free page reporting). The device currently offers only `VIRTIO_BALLOON_F_MUST_TELL_HOST` and `VIRTIO_BALLOON_F_DEFLATE_ON_OOM`. With reporting, guests could return free memory without a host-chosen target. It would need the same working discard.

## Attachments

- `epttest.c`
- `hv.entitlements`
