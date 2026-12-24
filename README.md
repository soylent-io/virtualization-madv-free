# virtualization-madv-free

An experimental patch for Virtualization.framework that lets macOS reclaim memory taken by the virtio memory balloon. A small library loaded into the VM service takes ballooned pages out of the guest's memory map, frees them with `MADV_FREE` and maps them back. **Result on Intel:** every 128 MiB chunk of guest RAM that is entirely ballooned is freed at once; the rest of the ballooned pages become reclaimable, and macOS takes them back when it needs memory.

> [!WARNING]
> This modifies the macOS system volume. It needs System Integrity Protection (SIP), the sealed system volume and AMFI (Apple's code-signing enforcement) disabled, which removes core macOS security protections. Use it only on a machine you're prepared to weaken, and keep backups.
>
> **Tested on Intel** (see Status). Apple Silicon is untested.

## The problem

`VZVirtioTraditionalMemoryBalloonDevice` takes memory from the guest: MemFree drops in the guest. But the footprint of `com.apple.Virtualization.VirtualMachine` doesn't go down.

- **Allocation.** Virtualization.framework allocates guest RAM in 128 MiB chunks with:
  - `mach_make_memory_entry_64(..., MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | rwx)`;
  - `mach_vm_map(..., VM_FLAGS_OVERWRITE | VM_MAKE_TAG(240))`.
- **Mapping.** For ledger-tagged objects, xnu's `vm_map_enter` sets `use_pmap = FALSE`.
- **The skip.** On inflate, the balloon calls `madvise(MADV_FREE_REUSABLE)`. `vm_map_reusable_pages` skips `!use_pmap` entries: it only increments `vm.reusable_pages_shared`, and nothing is freed.
- **The idea tested here.** `MADV_FREE` (`vm_map_msync(VM_SYNC_KILLPAGES)`) has no such check. In a standalone test it freed this kind of memory lazily, but only for pages that were never touched through the hypervisor mapping. In a real VM it returned almost nothing (see Status).

Standalone test on Intel, macOS 26.7.3 (25G342), with `tools/memtest.c`: 256 MiB allocated like Virtualization.framework, mapped with `hv_vm_map` (never touched by a guest), then 128 MiB advised.

| advice | footprint |
|---|---|
| `MADV_FREE_REUSABLE` (what VZ uses) | 257 MiB, unchanged |
| `MADV_FREE` | 257 → 129 MiB within 123 s |

### Why `MADV_FREE` alone doesn't work: the EPT mapping

`tools/epttest.c` maps 2 GiB like Virtualization.framework, runs a minimal guest that writes 1.5 GiB through EPT, then applies `MADV_FREE` and watches `mincore()` and the footprint (Intel, no memory pressure):

| case | referenced / modified pages | footprint |
|---|---|---|
| host wrote the pages | 0 / 0 | freed |
| guest wrote them, still mapped in EPT | 393k / 393k | 1537 MiB, unchanged for 180 s |
| guest wrote them, `hv_vm_unmap` before `MADV_FREE` | 0 / 0 | 1537 → 1 MiB in 165 s |

Guest RAM is not wired. Pages stay referenced and modified while they're mapped in EPT, so pageout keeps them. Why exactly is in closed Hypervisor code and unverified.

Calling `MADV_FREE` one 4 KiB page at a time doesn't help on Intel: all pages stay dirty (`STEP=4096 epttest guest`; [details](docs/analysis.md)).

A custom balloon device in the host app doesn't return memory on Intel either, because it can only call `madvise` ([details](docs/analysis.md), `tools/custom-balloon`). Together with the library it can: with free page reporting, an unpatched guest kernel and no balloon target, the VM's footprint fell from 2023 to 221 MB under memory pressure.

## The interposer (`interpose/`)

`libvzunmap.dylib` applies that fix inside the VM service:
- It learns guest RAM from `hv_vm_map` calls.
- On `madvise(MADV_FREE_REUSABLE)` or `madvise(MADV_FREE)` over guest RAM (balloon inflate), it calls `hv_vm_unmap` for those pages, `madvise(MADV_FREE)`, then maps them straight back with `hv_vm_map`. They stay clean and reclaimable until the guest writes them.
- On `madvise(MADV_FREE_REUSE)` (deflate), it only notes that the pages are in use again.
- When every page of a guest RAM chunk is ballooned, it replaces the chunk with a fresh one (see below), which frees the chunk's memory at once.
- A host app with its own balloon device can ask it to free pages the guest reported as free (`interpose/vzunmap_mailbox.h`).
- Other calls pass through. It logs to subsystem `io.soylent.vzunmap`.

### Freeing whole chunks immediately

VZ allocates guest RAM in 128 MiB chunks: each is a memory entry (`mach_make_memory_entry_64` with `MAP_MEM_LEDGER_TAGGED`) mapped at a fixed address with tag 240, and VZ releases the entry's port. The mapping then holds the only reference to the chunk's memory object. The library records these chunks from `mach_vm_map`. Once every page of a chunk is unmapped from the guest, it creates a fresh ledger-tagged entry and maps it over the chunk with `VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE`. That drops the last reference to the old object, so the kernel frees all its pages immediately. The new chunk has no pages until the guest touches them after deflate.

Checked with `epttest` (`VZALLOC=1` allocates like VZ):
- Overwriting whole chunks: footprint 1537 → 129 MiB at once (chunk 0 also holds the test code, so it stays).
- Overwriting half of each chunk (`PART=2`): footprint stays 1537 MiB. Part of an object can't be freed this way; `mach_vm_purgable_control` and `mach_memory_entry_purgable_control` return `KERN_INVALID_ARGUMENT`, and memory entries offer no page or range operations to user space.
- The replacement must be ledger-tagged: with anonymous memory, a guest rewrite of 1536 MiB added 3072 MiB to the footprint (counted twice); ledger-tagged added 1536 MiB.
- Guest writes through `hv_vm_map` of the new chunk work; VZ's own accesses to the old address see zero-filled memory, which is safe because no device data lives in a fully ballooned chunk.

Partly ballooned chunks still rely on lazy `MADV_FREE`.

`install.sh` no longer applies the `madvise` patch: the library handles the original `MADV_FREE_REUSABLE` call. `patch.py` stays for reference. `install.sh` adds a weak load command for `/Library/Application Support/virtualization-madv-free/libvzunmap.dylib` to the service (`add_dylib.py`) and installs the library there. After that, `sudo ./update.sh` replaces the library without a reboot; VMs started afterwards load it. To turn it off, create `vzunmap.disable` in that folder or delete the library.

Tested with `epttest balloon` (inflate in 1 MiB pieces, wait, deflate, guest writes again):

| run | footprint after inflate | after deflate |
|---|---|---|
| without the library | 1537 MiB, unchanged | guest writes all pages |
| with `DYLD_INSERT_LIBRARIES=libvzunmap.dylib` | 1538 → 2 MiB in 240 s | guest writes all pages |
| same, `VZALLOC=1` (chunk replacement) | 1538 → 130 MiB at once | guest writes all pages; footprint 1538 MiB |

**Real VM** (Intel, macOS 26.7.3, 2 GiB container; the guest wrote 1500 MiB, then `container update --memory 300M`):
- The library unmapped all 447,488 ballooned pages (1.7 GiB); every `MADV_FREE` succeeded.
- With chunk replacement, no memory pressure: footprint 1799 MB → 520 MB within 2 s, steady through 70 s. 11 of 17 chunks (1408 MiB) were replaced. After deflate the guest wrote 1.5 GiB again: 1835 MB.
- Without chunk replacement (previous build), no memory pressure: the footprint stays at about 1815 MB. `MADV_FREE` pages are freed only when the kernel needs memory.
- Memory pressure, previous build from a process that filled free memory plus extra with incompressible data for 30 s:

  | pressure | VM footprint after 5 s | swap used |
  |---|---|---|
  | none | 1812 MB | 0 |
  | free + 1.5 GiB | 873 MB | 0 |
  | free + 3 GiB | 314 MB (the VM used 309 MB after boot) | 2.25 MB |

  The kernel reclaimed the ballooned pages as clean pages first; nothing of the VM was swapped.
- After deflating, the guest wrote 1.5 GiB again without errors.

These runs used builds that kept ballooned pages unmapped until deflate. The current build maps them back at once (4 CPUs, 2 GiB container):
- **Integrity:** three workers checksummed and compared files through six inflate/deflate cycles (700 MB ↔ 2 GiB): 117 rounds, no mismatch.
- **Fresh VM, no pressure:** 1815 → 535 MB within 3 s at a 300 MB target; the same in three cycles in a row.
- **After that load, no pressure:** 1869 → 1858 MB; no chunk was fully ballooned, most likely because guest pages in use were spread over all of them. Under pressure (7 GiB of random data) it fell to 396 MB.

Without the library, under critical pressure the same VM returned only about 40 MB (see Status).

Don't judge this by `vmmap`: its DIRTY column still shows the pages after `MADV_FREE` cleaned them (checked in `epttest`, where the memory entry reports them clean). `mincore()` inside the service reports them not resident, and `mach_memory_entry_get_page_counts` is denied there (`KERN_DENIED`).

## The proper fix in Virtualization.framework

What the library does, done properly in the balloon device:
1. **Inflate:** remove the inflated guest-physical ranges from the guest's memory map (`hv_vm_unmap` or its internal equivalent), discard the host pages with a call that works on this memory, and map the ranges back before completing the request. The pages stay clean and reclaimable until the guest writes them. `MADV_FREE` works; `MADV_FREE_REUSABLE`, `MADV_DONTNEED` and `MADV_ZERO` don't. On Apple Silicon only whole 16 KiB host pages can be unmapped, so 4 KiB balloon pages need coalescing.
2. **Deflate:** nothing to remap, and a guest that touches an inflated page doesn't hit a hole. Only replacing whole chunks (below) depends on the guest deflating before it reuses pages. Linux does: `leak_balloon()` → `tell_host()` blocks until the host completes the request, as `VIRTIO_BALLOON_F_MUST_TELL_HOST` requires, and VZ offers that feature.

`MADV_FREE` is lazy: the pages count in the VM's footprint until macOS needs memory. The library frees fully ballooned 128 MiB chunks at once by replacing them; VZ could do the same, or use smaller chunks. Returning every ballooned page immediately needs an immediate discard for ledger-tagged memory, for example `MADV_FREE_REUSABLE` handling `use_pmap = FALSE` entries in xnu.

Full analysis: [docs/analysis.md](docs/analysis.md). Upstream discussion: [apple/containerization#1000](https://github.com/apple/containerization/pull/1000#issuecomment-7733265400).

## The patch

`patch.py` changes the advice of the balloon's single `madvise(…, 7)` call to `5` (`MADV_FREE`), in both the x86_64 and the arm64e slice of `com.apple.Virtualization.VirtualMachine`. It finds the call with `otool` rather than at fixed offsets, and refuses if it doesn't find exactly one per slice.

On macOS 26.7.3 (25G342):

| slice | address | before | after |
|---|---|---|---|
| x86_64 | `0x10016d6e5` | `ba 07 00 00 00` (`movl $0x7, %edx`) | `ba 05 00 00 00` |
| arm64e | `0x1001bd8c0` | `e2 00 80 52` (`mov w2, #0x7`) | `a2 00 80 52` |

Patching invalidates Apple's signature. `install.sh` re-signs the binary ad hoc, keeping its entitlements. macOS honors those private entitlements (for example `com.apple.private.hypervisor`) on ad-hoc-signed code only when AMFI is disabled, which is why `amfi_get_out_of_my_way=1` is required.

## Requirements

- Xcode Command Line Tools (`xcode-select --install`), for `clang` and `/usr/bin/python3`.
- An admin account.
- **Every macOS update replaces the system volume**, so run `install.sh` again after updating.

## Install on an Intel Mac

0. **FileVault:** turn it off first, or `csrutil authenticated-root disable` fails. Use System Settings → Privacy & Security → FileVault → Turn Off, or run:
   ```bash
   sudo fdesetup disable
   ```
   Wait until `fdesetup status` reports "FileVault is Off." Decryption runs in the background and can take a while.
1. **Recovery:** restart holding Cmd-R, then run in Utilities → Terminal:
   ```bash
   csrutil disable
   csrutil authenticated-root disable
   ```
2. **Boot-arg:** restart into macOS, then run:
   ```bash
   sudo nvram boot-args="amfi_get_out_of_my_way=1"
   ```
   If `nvram boot-args` already has values, keep them in the same string. Restart.
3. **Patch:** from this repository, run:
   ```bash
   sudo ./install.sh
   ```
4. Restart.

## Install on an Apple Silicon Mac

0. **FileVault:** turn it off first, or `csrutil authenticated-root disable` fails. Use System Settings → Privacy & Security → FileVault → Turn Off, or run:
   ```bash
   sudo fdesetup disable
   ```
   Wait until `fdesetup status` reports "FileVault is Off." Decryption runs in the background and can take a while.
1. **Recovery:** shut down, hold the power button until "Loading startup options" appears, then choose Options. In Utilities → Terminal, run:
   ```bash
   csrutil disable
   csrutil authenticated-root disable
   ```
   This switches the boot policy to Permissive Security. If asked, confirm in Utilities → Startup Security Utility.
2. **Boot-args:** restart into macOS, then run:
   ```bash
   sudo nvram boot-args="amfi_get_out_of_my_way=1 -arm64e_preview_abi"
   ```
   `-arm64e_preview_abi` lets a non-Apple-signed arm64e binary run, and the re-signed service is one. Restart.
3. **Patch:**
   ```bash
   sudo ./install.sh
   ```
4. Restart.

## What `install.sh` does

1. Checks that SIP, authenticated root and AMFI are off, and that the boot-args are set.
2. Mounts the system volume under the booted snapshot, read-write, at `/private/var/tmp/vz-madv-free-mnt`.
3. Saves the original binary once per macOS build to `/Library/Application Support/virtualization-madv-free/<build>/`.
4. Adds the load command for `libvzunmap.dylib` and re-signs it ad hoc, with its original entitlements plus `com.apple.security.cs.disable-library-validation`, and hardened runtime.
5. Builds and installs `libvzunmap.dylib`, installs the binary on the mounted volume and blesses a new boot snapshot with `bless --create-snapshot`.

## Verify

After restarting:

```bash
F=/System/Library/Frameworks/Virtualization.framework/Versions/A/XPCServices/com.apple.Virtualization.VirtualMachine.xpc/Contents/MacOS/com.apple.Virtualization.VirtualMachine
otool -L $F | grep vzunmap
```

It should list `libvzunmap.dylib (…, weak)`. Then:

1. Start a VM with a balloon device.
2. In the guest, allocate and free memory, for example `dd if=/dev/zero of=/dev/null bs=600M count=1`.
3. Lower `targetVirtualMachineMemorySize`, for example with `container update --memory 200M <id>` in container's `memory-balloon` branch.
4. Watch `footprint <pid of com.apple.Virtualization.VirtualMachine>` and `log stream --predicate 'subsystem == "io.soylent.vzunmap"'`. Fully ballooned chunks are freed at once; the rest waits for memory pressure because `MADV_FREE` is lazy.

## Restore the original binary

```bash
sudo ./restore.sh
```

This puts the original binary, saved by `install.sh` for the running macOS build, back on the system volume and blesses a new snapshot. Restart. Protections stay off, so `install.sh` can be run again later.

## Uninstall

```bash
sudo ./uninstall.sh
```

This runs `bless … --bootefi --last-sealed-snapshot` (`--folder /System/Library/CoreServices` on Intel, `--mount /` on Apple Silicon). Restart, then in Recovery run:

```bash
csrutil authenticated-root enable
csrutil enable
```

Remove the boot-args with `sudo nvram -d boot-args`. Turn FileVault back on if you want it (`sudo fdesetup enable`). On Apple Silicon, also set Full Security in Startup Security Utility.

## Status and open questions

**Verified:**
- `patch.py` changes exactly one instruction per slice. Tested offline on a copy of the 25G342 binary.
- **The `madvise` patch alone (`patch.py`, no library) runs on Intel but doesn't return memory** (Core i5-1038NG7, macOS 26.7.3, SIP disabled, binary ad-hoc signed):
  - Virtualization.framework launches the patched service and VMs boot.
  - Inflating the balloon now goes through `MADV_FREE`'s discard path: `vm.free_shared` rose 12 → 1043 on the first inflate and 1043 → 2814 on a second run. It counts calls per mapping, not pages.
  - Deflating works: the guest reused 600 MiB afterwards without problems.

**Measured effect of the `madvise` patch alone** (1 GiB guest; the guest wrote 600 MiB, then the balloon target was set to 300 MiB):

| condition | VM footprint |
|---|---|
| no memory pressure, 30 s after inflating | 862 MB, unchanged |
| critical pressure (`memory_pressure -p 10`, level 4 for ~50 s) | 866 → 826 MB |
| after deflating, guest reuses 600 MiB | 870 MB |

Only about 40 MB of the roughly 560 MiB ballooned was returned, even at critical pressure: the pages stay referenced and modified while mapped in EPT. The interposer fixes that (see above).

> [!CAUTION]
> Don't reproduce the pressure test on a nearly full disk: swap growth during `memory_pressure` filled the disk (ENOSPC).

**Not tested:**
- **Apple Silicon**, entirely, including whether `-arm64e_preview_abi` is needed and sufficient.
- **Long-running guests** under repeated inflate and deflate.
- **Guest kernels other than Linux.** Chunk replacement relies on the guest telling the host before it reuses ballooned pages, as Linux does; a guest that doesn't could lose data written to such a page.

## Files

- `install.sh`: makes the VM service load `libvzunmap.dylib`, installs the library, blesses a new snapshot.
- `update.sh`: rebuilds and installs `libvzunmap.dylib`; no reboot, restart the VM.
- `restore.sh`: puts the saved Apple original back and blesses a new snapshot; protections stay off.
- `uninstall.sh`: boots Apple's last sealed snapshot, so protections can be turned back on.
- `add_dylib.py`: adds a weak dylib load command to each slice; used by `install.sh`.
- `interpose/vzunmap.c`: the library. `interpose/build.sh OUT` builds it; used by `install.sh` and `update.sh`.
- `patch.py`: the `madvise` advice patcher (7 → 5); not used by `install.sh` anymore.
- `tools/memtest.c`, `tools/epttest.c`, `tools/hv.entitlements`: the standalone tests. Build them with:
  ```bash
  clang -framework Hypervisor tools/memtest.c -o memtest
  clang -framework Hypervisor tools/epttest.c -o epttest
  codesign -s - --entitlements tools/hv.entitlements memtest epttest
  interpose/build.sh libvzunmap.dylib
  DYLD_INSERT_LIBRARIES=$PWD/libvzunmap.dylib ./epttest balloon 240
  ```
- `tools/custom-balloon/`: a virtio balloon on macOS 26's private custom device API. Run it with `run.sh KERNEL none|reusable|free|builtin [PRESSURE_MIB]`; needs `container` and AMFI off. `run-reporting.sh KERNEL lib|control [PRESSURE_MIB|frag [ORDER [GUEST_MIB]]]` tests free page reporting; `lib` needs the library installed.
- `docs/analysis.md`: disassembly, xnu source references and measurements.
- `docs/apple-feedback.md`: the bug report text for Apple.
