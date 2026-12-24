## Can VZ balloon memory be returned to macOS?

Host: Intel Core i5-1038NG7, 16 GiB, macOS 26.7.3 (25G342). Evidence only; anything not verified is marked **unverified**.

### Answer

- **Not with Virtualization.framework as shipped.** The balloon takes memory from the guest, but macOS never gets it back, even under memory pressure.
- **Cause 1: a no-op `madvise`.** On inflate VZ runs `madvise(MADV_FREE_REUSABLE)` on guest RAM, which XNU skips for this kind of memory (section 2).
- **Cause 2: the EPT mapping.** With `MADV_FREE` instead, pages the guest has written stay referenced and modified while mapped into the guest, so pageout keeps them (section 6). Guest RAM is not wired. Why the EPT mapping holds them is in closed Hypervisor code and **unverified**.
- **Fix, verified on Intel:** unmap ballooned pages from the guest (`hv_vm_unmap`), `MADV_FREE`, and map them straight back. Done by an injected library, macOS reclaimed all ballooned memory under pressure (section 7). Replacing fully ballooned 128 MiB chunks frees those immediately, without pressure (section 7). Properly it belongs in Virtualization.framework (section 8). Bug report draft: `apple-feedback.md`.

### 1. How VZ allocates guest RAM

From the disassembly of `Virtualization.framework/.../com.apple.Virtualization.VirtualMachine`, which is identical in both slices:

| | x86_64 | arm64e |
|---|---|---|
| chunk ≤ 128 MiB (`0x8000000`) | `0x1002afde2` | `0x10037ffdc` |
| `mach_make_memory_entry_64(task, &size, 0, 0x22007, &port, 0)` | `0x1002afe07`–`e12` | `0x100380020`–`2c` |
| `mach_vm_map(..., flags 0xf0004000, port, 0, FALSE, rw, rwx, VM_INHERIT_NONE)` | `0x1002afe3d`–`e74` | `0x100380068`–`78` |
| `mach_port_deallocate(port)` after each map | `0x1002afea0`… | — |
| balloon `madvise` advice | 8 (`0x10016d1ea`, `0x10016d9ce`), 7 (`0x10016d6ea`) | 8 (`0x1001bcefc`, `0x1001bd464`), 7 (`0x1001bd8c4`) |

- **Flags:** `0x22007` = `MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | VM_PROT_ALL`. `0xf0004000` = `VM_FLAGS_OVERWRITE | VM_MAKE_TAG(240)`. A live VM shows eight 128 MiB "Memory Tag 240" regions (`vmmap`).
- **Inflate handler** (x86_64, vtable entry of the balloon device, function `0x10016ccc0`): queue 0 translates each guest PFN to a host address and merges ranges, then calls `madvise(range, len, 7 = MADV_FREE_REUSABLE)` in `getpagesize()` units. Deflate calls `madvise(…, 8 = MADV_FREE_REUSE)`.

- **Apple Silicon:** the arm64e slice has the same call sites as x86_64: 1 `mach_make_memory_entry_64`, 2 `mach_vm_map`, 3 `madvise` and 1 `hv_vm_map`. The `madvise(7)` is in function `0x1001bcf74`, alongside a `madvise(8)`; another `madvise(8)` is in `0x1001bce88`. That matches the x86 balloon handler's structure. Its identity as the balloon handler comes from this match, not from independent confirmation. In xnu, the `vm_map_enter` / `vm_map_reusable_pages` code involved has only `__arm64e__` TPRO conditionals (`vm_map.c:3409`, `17175`), so the kernel side is architecture-independent. **Not measured on Apple Silicon.**

### 2. Why `MADV_FREE_REUSABLE` does nothing (XNU source)

- **Tagging.** `MAP_MEM_LEDGER_TAGGED` sets `vmnekf_ledger_tag = VM_LEDGER_TAG_DEFAULT` (`vm_memory_entry.c:1159`). The object gets `COPY_NONE`, `true_share` and an owner ledger tag (`vm_memory_entry.c:357`, `358`, `409`).
- **Mapping.** `mach_vm_map` of the entry goes `vm_map_enter_mem_object` → `vm_map_enter` (`vm_map.c:4716`, `4894`). A tagged internal object gets `use_pmap = FALSE`: "purgeable (or tagged) objects have their own ledgers" (`vm_map.c:3522`).
- **The skip.** `vm_map_reusable_pages` discards only if `!(entry->iokit_acct || (!entry->is_sub_map && !entry->use_pmap))`. Otherwise it only does `vm_page_stats_reusable.reusable_pages_shared++` (`vm_map.c:17231`, `17249`).
- **Why `MADV_FREE` differs.** It goes to `vm_map_msync(VM_SYNC_KILLPAGES)`, whose condition has no `use_pmap` check (`vm_map.c:21358`). `deactivate_pages_in_object` then marks pages clean and clears their compressor state, but leaves them resident. They're freed when the pageout daemon reclaims clean pages, which makes it lazy.
- **Compression doesn't help.** Tagged memory that gets compressed still counts in footprint (`tagged_footprint_compressed`, `vm_object.c:8763`).

### 3. Measurements

Standalone program `tools/memtest.c`. It allocates 256 MiB exactly like VZ, optionally maps it into a Hypervisor.framework VM (`hv_vm_create` + `hv_vm_map`, ad-hoc signed with `com.apple.security.hypervisor`), dirties it with `0x5a`, applies the advice to 128 MiB, and reads `TASK_VM_INFO.phys_footprint`.

| advice on 128 MiB | anonymous private (control) | VZ-style | VZ-style + `hv_vm_map` |
|---|---|---|---|
| `MADV_FREE_REUSABLE` | 256 → **128 MiB at once** | 256 (content kept) | 257 (content kept) |
| `MADV_FREE` | 256 → **128 within 13 s** (other run: not within 33 s) | 256 → **128 at +48 s**, reads `0x00` | 257 → **129 at +123 s**, reads `0x00` |
| `MADV_DONTNEED` | no change | no change | — |
| `MADV_ZERO` | no change (zeroed) | no change (zeroed) | — |
| `MADV_PAGEOUT` | error | error | — |

- **Counters:** `vm.reusable_pages_shared` rose by 1 per `MADV_FREE_REUSABLE` call on VZ-style memory. During a real VM inflate of about 168k pages, it rose by 1,243.
- **Share mode:** the VZ-style region is `SM=PRV` before `hv_vm_map` and `SM=SHM` after it. The hypervisor mapping is the extra reference that makes VZ guest RAM show `SHM`. It doesn't stop `MADV_FREE`.
- **`MADV_FREE` is lazy:** reclaim happened after 48 s and after 123 s in two runs, and not within 33 s in a control run. Timing depends on host memory pressure.

### 4. Options from outside the VZ process

- **Public API:** only `VZVirtioTraditionalMemoryBalloonDevice.targetVirtualMachineMemorySize` (SDK headers). There's no discard mode, no free page reporting, and no other control.
- **Guest side:** the balloon offers only `MUST_TELL_HOST` (bit 0) and `DEFLATE_ON_OOM` (bit 2), not `REPORTING` (bit 5), read from the guest's virtio device `features` file in the earlier session. Whatever the guest does, the host-side `madvise` is what decides.
- **Another process calling `madvise` for VZ:** that needs the VM process's task port. `task_for_pid` fails for an unentitled process, even on its own shell's pid; tested against `cfprefsd` and the test's parent shell.
- **Host memory pressure:** without a fix, it doesn't help: under critical pressure a real VM returned only ~40 MB of ~560 MiB ballooned (section 6).
- **Restarting the VM with less memory:** the only way to shrink an idle container's host footprint without modifying the system.
- **Code injected into the VM process:** works (section 7), but needs SIP, authenticated root and AMFI disabled.

### 5. What only Apple can change

See section 8 for the fix in Virtualization.framework. Free page reporting (`VIRTIO_BALLOON_F_REPORTING`) would need the same working discard.

### 6. The EPT mapping keeps guest-written pages

**`MADV_FREE` alone, real VM** (the shipping binary patched to call `MADV_FREE` on inflate; 1 GiB guest wrote 600 MiB, target 300 MiB): inflate took the discard path (`vm.free_shared` rose), but the footprint stayed at 862 MB without pressure and fell only 866 → 826 MB under critical pressure (`memory_pressure -p 10`).

**Not wired:** a 2 GiB guest writing 1800 MiB grew the footprint by 1.8 GB while system wired pages didn't grow.

**`tools/epttest.c`:** 2 GiB allocated like VZ, mapped with `hv_vm_map`; a minimal 32-bit guest writes 1.5 GiB through EPT; then `MADV_FREE`. No memory pressure, `mincore()` counts:

| case | referenced / modified pages | footprint |
|---|---|---|
| host wrote the pages | 0 / 0 | freed |
| guest wrote them, still mapped in EPT | 393k / 393k | 1537 MiB, unchanged for 180 s |
| guest wrote them, `hv_vm_unmap` before `MADV_FREE` | 0 / 0 | 1537 → 1 MiB in 165 s |

From the xnu source, `MADV_FREE` clears the modified bit through every mapping (`pmap_x86_common.c` `phys_attribute_clear`), and pageout re-reads referenced/modified from all mappings before freeing (`vm_pageout.c`). What keeps them set for EPT-mapped pages is in the closed Hypervisor kext: **unverified**.

**Page-by-page `MADV_FREE` doesn't help on Intel.** On Apple silicon, single-page `MADV_FREE_REUSABLE` calls are [reported](https://github.com/apple/containerization/pull/1000#issuecomment-7926362868) to clear the guest mapping's modified state where multi-page calls don't. Here, for 1.5 GiB written by the guest (`epttest`, dirty count from `mach_memory_entry_get_page_counts`):

| method | dirty pages before → after | time |
|---|---|---|
| `MADV_FREE`, one call | 393,217 → 393,217 | 92 ms |
| `MADV_FREE`, 4 KiB at a time (`STEP=4096`) | 393,217 → 393,217 | 660 ms |
| `hv_vm_unmap`, then `MADV_FREE` | 393,217 → 1 | 77 ms (`MADV_FREE` only) |

**A custom balloon device doesn't help on Intel either.** macOS 27 has a public `VZCustomVirtioDevice`; macOS 26 has the same API as private `_VZ…` classes (`_VZCustomVirtioDevice` is in the macOS 12.3 SDK, not in 11.3), which need `com.apple.private.virtualization` (so AMFI off). `tools/custom-balloon` implements virtio-balloon with it in the host app. macOS 26.7.3, 2 GiB guest, the guest wrote 1500 MiB, then the balloon took 1400 MiB:

| balloon | VM footprint before → after inflating |
|---|---|
| custom, `MADV_FREE_REUSABLE` per 4 KiB page | 1620 → 1620 MB |
| custom, `MADV_FREE` per 4 KiB page | 1612 → 1612 MB |
| VZ's own, with `libvzunmap.dylib` | 1614 → 590 MB |

- Inflate and deflate worked (358,400 pages, no errors). After `madvise`, `mincore()` in the host app still reported every resident ballooned page modified. The host app has no way to remove pages from the guest's EPT mapping.
- Filling 3.5 GiB of host memory with random data lowered none of the footprints, including the one with the library, so that pressure was too low to show reclaim.
- `updateDeviceSpecificConfiguration:completionHandler:` crashes the VM service on 26.7.3 (`dispatch_sync called on queue already owned by current thread`), so the balloon target can't be changed at run time. The test rebinds the guest's driver instead.
- Apple silicon is untested.

**Mapping the pages straight back keeps them freeable.** The pages don't have to stay unmapped: `hv_vm_unmap`, `MADV_FREE`, then `hv_vm_map` at once, per 1 MiB piece (`epttest guest-remap`). Then a process filled 7 GiB of host memory with random data for 10 s:

| | dirty pages after `MADV_FREE` | footprint before → after pressure |
|---|---|---|
| `guest-remap` | 1 | 1537 → 644 MiB, nothing of it swapped |
| `guest` (no unmap) | 393,217 | 1537 → 1537 MiB |

The guest then wrote all pages again with no further host call and no errors. So a balloon could skip the remap on deflate, and a guest touching an inflated page needs no fault handling; free page reporting needs exactly that. `libvzunmap.dylib` now does this (section 7). Not tested on Apple silicon.

**Free page reporting works with an unpatched guest kernel, a custom balloon and the library.** `tools/custom-balloon/reporting.m` offers `VIRTIO_BALLOON_F_REPORTING`; the guest reports free memory by itself, with no balloon target.
- **Addresses.** Linux reports pages as device-writable buffers, and `_VZVirtioQueueElement` gives only their size and a way to write into them. The app writes a random marker into the reported buffer, then searches guest RAM for the virtqueue: a page whose first descriptors add up to the element's size and start at a page holding the marker. From then on it reads the addresses from the ring (packed layout, `VIRTIO_F_RING_PACKED`). The search takes about 0.5 s, once per driver start. It depends on Linux's ring layout.
- **Freeing.** The VM service's sandbox denies sockets, files and shared memory, but allows Darwin notifications. The app writes the address list into the first reported page and posts a notification with its page number; the library checks it, does `hv_vm_unmap`, `MADV_FREE`, `hv_vm_map`, and sets a done flag. Only then does the app return the element to the guest (`interpose/vzunmap_mailbox.h`). Chunks aren't replaced for reported pages, since the guest reuses them without telling the host.
- Reading the queue address from the device's PCI registers in guest user space crashes the VM service (SIGILL).

2 GiB guest, 4 CPUs, Linux 6.18; the guest wrote 1500 MiB and freed it, then a process filled 7 GiB of host memory with random data for 10 s:

| | VM footprint before → after pressure | reports freed |
|---|---|---|
| with the library, run 1 | 1834 → 306 MB | 55 of 55 |
| with the library, run 2 | 2023 → 221 MB | 54 of 54 |
| without the library | 2025 → 2025 MB | 0 of 54 |

Three workers copied, compared and checksummed files during reporting: no mismatch in 58 rounds with the library. Without pressure the footprint doesn't drop.

**Guests above 3 GiB.** On Intel, VZ puts guest RAM up to 3 GiB at guest-physical 0 and the rest at 4 GiB, and `guestMemoryAtPhysicalAddress:length:` returns nil for a range that touches the gap or crosses it, so an app has to map and search the two parts separately. In a 6 GiB VM the virtqueue itself was above 4 GiB (0x101335000) and the search took 1.8 s. With the library, after the guest wrote and freed 4500 MiB, 7 GiB of pressure took the footprint from 2848 to 427 MB. All 114 reports were located and freed (6182 of 10956 MiB at or above 4 GiB), with no mismatch in 27 checksum rounds. In the control run, where reported pages were only located, the footprint stayed at 4927 MB under the same pressure (129 reports, 16 rounds without a mismatch; the Mac was under heavier load than in the first run).

`page_reporting.page_reporting_order` sets the smallest block reported. With 500 MiB freed in 64 KiB holes (which the buddy allocator held mostly as blocks of 32 KiB and less):

| order | reported | reports | average wait per report |
|---|---|---|---|
| 9 (default, 2 MiB) | 8 MiB | 1 | 1.5 ms |
| 4 (64 KiB) | 8 MiB | 2 | 1.5 ms |
| 0 (4 KiB) | 471 MiB, over 31 s | 1010 | 0.7 ms |

The checksum test also passed at order 0 (28 rounds).

### 7. Fix by interposition (`interpose/vzunmap.c`)

`libvzunmap.dylib`, loaded into the VM service through a weak load command: on `madvise(MADV_FREE_REUSABLE)` over guest RAM it calls `hv_vm_unmap` for those pages, `madvise(MADV_FREE)`, then `hv_vm_map`; on `madvise(MADV_FREE_REUSE)` it only marks them as in use. Earlier builds mapped them back only on deflate; the measurements below are from those.

**Current build**, real VM with 4 CPUs and 2 GiB: 117 checksum rounds in three workers through six inflate/deflate cycles without a mismatch. In a fresh VM a 300 MB target took the footprint from 1815 to 535 MB within 3 s, three times in a row. In the VM that had run the load, 447,488 pages were ballooned but no chunk was replaced (1869 → 1858 MB): most likely every chunk still held some page in use. Under pressure it fell to 396 MB.

Real VM (2 GiB container, guest wrote 1500 MiB, `container update --memory 300M`): 447,488 pages unmapped, every `MADV_FREE` succeeded. Then a process filled free memory plus extra with incompressible data for 30 s:

| pressure | VM footprint after 5 s | swap used |
|---|---|---|
| none | 1812 MB | 0 |
| free + 1.5 GiB | 873 MB | 0 |
| free + 3 GiB | 314 MB (309 MB after boot) | 2.25 MB |

Deflate worked; the guest wrote 1.5 GiB again. Without pressure nothing is reclaimed: `vm.vm_page_free_target` is 4000 pages here.

**Chunk replacement.** A guest RAM chunk (one 128 MiB ledger-tagged memory entry; VZ releases the port, so the mapping holds the only reference) whose pages are all ballooned is replaced with a fresh ledger-tagged entry by `mach_vm_map(FIXED|OVERWRITE|TAG(240))`. Dropping the last reference frees the old object's pages immediately. Same real VM, no pressure: 1799 → 520 MB within 2 s; 11 of 17 chunks replaced; after deflate the guest wrote 1.5 GiB again (1835 MB).

What doesn't work (`epttest`, `VZALLOC=1`):
- Overwriting part of a chunk: footprint unchanged (1537 MiB with half of each chunk overwritten); the object and its pages stay.
- `mach_vm_purgable_control` and `mach_memory_entry_purgable_control`: `KERN_INVALID_ARGUMENT`. `memory_entry.defs` has no page or range operations for user space.
- An anonymous replacement: counted twice in the footprint after the guest writes it (+3072 MiB for 1536 MiB); ledger-tagged counts once.

Measurement pitfalls:
- `vmmap`'s DIRTY column still shows the pages after `MADV_FREE` cleaned them (in `epttest`, `mach_memory_entry_get_page_counts` reports dirty 1 while `vmmap` shows 1.5 GiB dirty).
- Inside the VM service, `mincore()` reports the ballooned pages not resident, and `mach_memory_entry_get_page_counts` returns `KERN_DENIED`.
- Pressure must use incompressible data: touching one byte per page is absorbed by the compressor.

### 8. The fix in Virtualization.framework

1. **Inflate:** remove the inflated guest-physical ranges from the guest's memory map (`hv_vm_unmap` or its internal equivalent), discard the host pages with a call that works on this memory, and map the ranges back before completing the request. The pages stay clean and reclaimable until the guest writes them. `MADV_FREE` works; `MADV_FREE_REUSABLE`, `MADV_DONTNEED` and `MADV_ZERO` don't. On Apple Silicon only whole 16 KiB host pages can be unmapped, so 4 KiB balloon pages need coalescing.
2. **Deflate:** nothing to remap, and a guest that touches an inflated page doesn't hit a hole. Only replacing whole chunks (below) depends on the guest deflating before it reuses pages. Linux does: `leak_balloon()` → `tell_host()` blocks until the host completes the request, as `VIRTIO_BALLOON_F_MUST_TELL_HOST` requires, and VZ offers that feature.

`MADV_FREE` is lazy: the pages count in the footprint until macOS needs memory. Fully ballooned chunks can be freed at once by replacing them, as the library does. Returning every ballooned page immediately needs an immediate discard for ledger-tagged memory, for example `MADV_FREE_REUSABLE` handling `use_pmap = FALSE` entries in xnu.
