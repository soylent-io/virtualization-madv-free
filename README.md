# virtualization-madv-free

A patch for Virtualization.framework so that inflating the virtio memory balloon actually returns memory to macOS.

> [!WARNING]
> This modifies the macOS system volume. It needs System Integrity Protection (SIP), the sealed system volume and AMFI (Apple's code-signing enforcement) disabled, which removes core macOS security protections. Use it only on a machine you're prepared to weaken, and keep backups.
>
> **The install has not been tested yet**, on Intel or Apple Silicon (see Status).

## The problem

`VZVirtioTraditionalMemoryBalloonDevice` takes memory from the guest: MemFree drops in the guest. But the footprint of `com.apple.Virtualization.VirtualMachine` doesn't go down.

- **Allocation.** Virtualization.framework allocates guest RAM in 128 MiB chunks with:
  - `mach_make_memory_entry_64(..., MAP_MEM_NAMED_CREATE | MAP_MEM_LEDGER_TAGGED | rwx)`;
  - `mach_vm_map(..., VM_FLAGS_OVERWRITE | VM_MAKE_TAG(240))`.
- **Mapping.** For ledger-tagged objects, xnu's `vm_map_enter` sets `use_pmap = FALSE`.
- **The skip.** On inflate, the balloon calls `madvise(MADV_FREE_REUSABLE)`. `vm_map_reusable_pages` skips `!use_pmap` entries: it only increments `vm.reusable_pages_shared`, and nothing is freed.
- **What works.** `MADV_FREE` (`vm_map_msync(VM_SYNC_KILLPAGES)`) has no such check. It frees these pages lazily, when the pageout daemon reclaims them.

Measured on Intel, macOS 26.7.3 (25G342), with `tools/memtest.c`: 256 MiB allocated like Virtualization.framework, mapped with `hv_vm_map`, then 128 MiB advised.

| advice | footprint |
|---|---|
| `MADV_FREE_REUSABLE` (what VZ uses) | 257 MiB, unchanged |
| `MADV_FREE` | 257 → 129 MiB within 123 s |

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

- Xcode Command Line Tools (`xcode-select --install`), for `otool` and `/usr/bin/python3`.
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
4. Patches the binary and re-signs it ad hoc, with its original entitlements and hardened runtime.
5. Installs it on the mounted volume and blesses a new boot snapshot with `bless --create-snapshot`.

## Verify

After restarting:

```bash
F=/System/Library/Frameworks/Virtualization.framework/Versions/A/XPCServices/com.apple.Virtualization.VirtualMachine.xpc/Contents/MacOS/com.apple.Virtualization.VirtualMachine
otool -arch $(uname -m | sed 's/arm64/arm64e/') -tV $F | grep -B2 "_madvise$"
```

The advice before the call should show `#0x5` or `$0x5`. Then:

1. Start a VM with a balloon device.
2. In the guest, allocate and free memory, for example `dd if=/dev/zero of=/dev/null bs=600M count=1`.
3. Lower `targetVirtualMachineMemorySize`, for example with `container update --memory 200M <id>` in container's `memory-balloon` branch.
4. Watch `footprint <pid of com.apple.Virtualization.VirtualMachine>`. Because `MADV_FREE` is lazy, the drop can take a minute or two.

## Uninstall

```bash
sudo ./uninstall.sh
```

This runs `bless --mount / --last-sealed-snapshot`. Restart, then in Recovery run:

```bash
csrutil authenticated-root enable
csrutil enable
```

Remove the boot-args with `sudo nvram -d boot-args`. Turn FileVault back on if you want it (`sudo fdesetup enable`). On Apple Silicon, also set Full Security in Startup Security Utility.

## Status and open questions

**Verified:**
- `patch.py` changes exactly one instruction per slice.
- The re-signed binary passes `codesign -v` and keeps its entitlements.
- Tested offline on a copy of the 25G342 binary.

**Not tested:**
- **The install itself.** It hasn't run on any machine yet.
- **Whether Virtualization.framework or launchd accept an ad-hoc-signed XPC service** with AMFI off.
- **Apple Silicon**, entirely, including whether `-arm64e_preview_abi` is needed and sufficient.
- **Guest stability after `MADV_FREE`.** The standalone test freed pages that were mapped into a Hypervisor.framework VM, and the host then read zeros. Whether the guest sees consistent memory after deflate needs a long-running guest test.

## Files

- `patch.py`: the patcher.
- `install.sh`, `uninstall.sh`: install and uninstall scripts.
- `tools/memtest.c`, `tools/hv.entitlements`: the standalone test. Build it with:
  ```bash
  clang -framework Hypervisor tools/memtest.c -o memtest
  codesign -s - --entitlements tools/hv.entitlements memtest
  ```
- `docs/analysis.md`: disassembly, xnu source references and measurements.
- `docs/apple-feedback.md`: the bug report text for Apple.
