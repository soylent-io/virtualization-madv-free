## Can VZ balloon memory be returned to macOS?

Host: Intel Core i5-1038NG7, 16 GiB, macOS 26.7.3 (25G342). Evidence only; anything not verified is marked **unverified**.

### Answer

- **No, not with Virtualization.framework as shipped, and nothing outside it can change that.** The balloon takes memory from the guest, but the VM process's footprint doesn't drop.
- **The first cause is one call in Virtualization.framework.** On inflate it runs `madvise(MADV_FREE_REUSABLE)` on guest RAM, which XNU skips for this kind of memory.
- **Switching to `MADV_FREE` isn't enough.** In a standalone test it freed memory allocated like VZ guest RAM, but those pages were never touched by a guest. With the binary patched to use `MADV_FREE`, a real VM returned only ~40 MB of ~560 MiB ballooned, even under critical pressure (section 6). Guest RAM is not wired. Why pageout keeps the touched pages is unverified; the EPT mapping's referenced/modified bits are a candidate.
- **Only Apple can fix it**, inside Virtualization.framework or xnu. Bug report draft: `apple-feedback.md`.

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
- **Host memory pressure:** compression keeps the pages counted (source above). Whether macOS swaps them out under real pressure, lowering footprint, is **unverified**. I didn't create system-wide pressure on the user's machine.
- **Restarting the VM with less memory:** the only reliable way to shrink an idle container's host footprint.

### 5. What only Apple can change

Virtualization.framework needs a balloon discard that actually frees pages the guest has touched, and drops them from the process footprint.
- `MADV_FREE_REUSABLE` is skipped for ledger-tagged guest RAM.
- `MADV_FREE` was tested and is not sufficient (section 6).
- Whether not ledger-tagging guest RAM, or changing `vm_map_reusable_pages`, would be enough is **unverified**. The pages touched through EPT may hit the same pageout behavior.

Free page reporting (`VIRTIO_BALLOON_F_REPORTING`) would need the same working discard.
