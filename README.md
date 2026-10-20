# diskclone

[![CI](https://github.com/Spruill-1/DiskClone/actions/workflows/ci.yml/badge.svg)](https://github.com/Spruill-1/DiskClone/actions/workflows/ci.yml)

A minimal native C++ CLI utility for cloning physical disks on Windows while preserving
bootability. Built exclusively on inbox Microsoft APIs — Win32 disk/volume IOCTLs, the
Volume Shadow Copy Service (VSS) requester API, C++/WinRT for COM interop, and inbox
`bcdboot.exe` for boot-configuration repair. The only library dependency is
[WIL](https://github.com/microsoft/wil) (Microsoft's header-only Windows Implementation
Library, vendored as a submodule) — compile-time only, so the shipped binary still
touches nothing but inbox Windows APIs.

The central use case: clone your **running** system boot drive onto a bigger drive
(HDD → SSD, small SSD → big SSD) and boot from the result.

- **Architectures:** x64 (AMD64) and ARM64 — both [validated on real
  hardware](#validated-hardware)
- **Buses:** SATA, NVMe, USB, RAID — anything exposed as `\\.\PhysicalDriveN`
- **Partition styles:** GPT/UEFI and MBR/BIOS, both kept bootable
- **Live cloning:** the running OS disk is snapshotted with VSS (copy-type backup,
  writer-consistent) and copied from the shadow device
- **Fast:** NTFS volumes copy only allocated clusters (volume bitmap), not free space

## Usage

Run from an elevated prompt (the manifest enforces this).

```
diskclone list
diskclone clone --source N --target N [--expand | --compact] [--new-ids] [--force]
                                      [--dry-run] [--strip-oem] [--drivers DIR]
diskclone harvest-drivers DIR
diskclone help
diskclone completion powershell
```

`diskclone help` (also `--help`/`-h`/`-?`/`/?`) prints a first-time-user guide: a
quick-start walkthrough, the identity modes, safety behavior, and exit codes.

### Tab completion (PowerShell)

`diskclone completion powershell` emits a `Register-ArgumentCompleter` script that
completes verbs, `clone` options (already-used options are filtered out), and live
disk numbers for `--source`/`--target` (with model and size in the tooltip, via WMI
so pressing Tab never triggers a UAC prompt). Generate it once from an elevated
prompt and load it from your profile:

```powershell
diskclone completion powershell > "$HOME\diskclone-completion.ps1"
Add-Content $PROFILE '. "$HOME\diskclone-completion.ps1"'
```

| Option | Effect |
|---|---|
| `--source N` | Source physical disk number (see `diskclone list`) |
| `--target N` | Target physical disk number — **all data on it is destroyed** |
| `--expand` | Grow the Windows partition to fill a larger target; trailing partitions (e.g. WinRE) are relocated to the end of the disk (see [Recovery environment](#recovery-environment-winre)) |
| `--compact` | Pack the partitions after the Windows partition down against it, closing unallocated gaps so the layout fits a **smaller** target (see [Cloning to a smaller disk](#cloning-to-a-smaller-disk)). Mutually exclusive with `--expand` |
| `--new-ids` | Stamp fresh disk/partition IDs and rebuild the BCD with `bcdboot` so source and clone can stay connected side by side |
| `--force` | Skip the interactive confirmation (scripting) |
| `--dry-run` | Print the clone plan and exit without touching anything |
| `--strip-oem` | Rename the source vendor's push-button-reset payload aside on the clone, so "Reset this PC" there yields clean Windows (requires `--new-ids`) |
| `--drivers DIR` | Stage a harvested driver set into the clone so the destination machine's hardware is matched at first boot (requires `--new-ids`) |

### The two identity modes

**Default (true clone):** the target keeps the source's GPT disk GUID / MBR signature and
partition GUIDs, so the existing BCD boots unchanged. Because Windows cannot keep two
disks with the same identity online, the target is left **offline**. Shut down, swap the
drives, and boot — firmware forces its boot disk online automatically. If you used
`--expand`, run `diskpart` → `select volume C` → `extend filesystem` once after the first
boot from the clone (the partition was already grown; this grows the filesystem into it).

**`--new-ids`:** the clone gets a fresh identity, is brought online immediately,
`bcdboot` rebuilds its boot files, the clone's WinRE registration is re-pointed
with `reagentc /setreimage`, the clone's `MountedDevices` registry map is
reset (so the boot volume reclaims C: at first boot despite the new partition
IDs), and the filesystem extension happens automatically. Both disks remain
usable side by side.

### Recovery environment (WinRE)

Windows locates the recovery environment through `ReAgent.xml`, which pins it by
**disk identity plus an absolute byte offset**:

```xml
<WinreLocation path="\Recovery\WindowsRE" id="0"
               offset="1998238777344" guid="{b0623cce-0965-44ed-a3fb-dd89735e99a2}"/>
```

where `guid` is the *disk* GUID. The clone receives a byte-for-byte copy of that
file, so the registration goes stale whenever the clone changes either half of
that pair — `--new-ids` restamps the identity, and `--expand` relocates the
recovery partition. Left unrepaired, **"Reset this PC" and Advanced Startup fail
to find the recovery environment**, while everything else about the clone boots
and runs normally, which makes it easy to miss.

diskclone detects this and says so in the plan (including under `--dry-run`):

- **`--new-ids`** re-points it automatically with inbox
  `reagentc /setreimage /path <recovery>:\Recovery\WindowsRE /target <clone>:\Windows`.
  That rewrites `ReAgent.xml`, but `bcdboot` has just written a fresh boot
  store without the source's WinRE boot entry, and whether Windows restores
  that entry on first boot has not yet been verified on a booted clone. So
  after the first boot, check `reagentc /info`; if WinRE is not `Enabled`, run
  the same two commands as default mode below.
- **Default mode** cannot: re-pointing means mounting the clone, which means
  bringing a disk online while it still carries the source's identity — and
  Windows resolves a duplicate identity by rewriting one of the two disks,
  destroying the true clone. So it prints the two commands to run once after the
  first boot from the clone instead:

  ```
  reagentc /disable
  reagentc /enable
  ```

### Cloning to a smaller disk

What must fit on the target is the source's **layout**, not the bytes in use on it.
Partition lengths are copied verbatim — the copy engine writes every extent at a
volume-relative offset, so the filesystem that lands on the clone is always exactly
the size of the source's. Free space *inside* the Windows volume buys nothing on its
own, and a 2 TB disk that is 20% full still needs a 2 TB target.

Two things therefore have to happen, and diskclone only does the second:

1. **You shrink the Windows volume.** Disk Management → right-click the volume →
   *Shrink Volume*, or `diskpart` → `select volume C` → `shrink desired=N`.
   diskclone will not do this: it never writes to the source disk, and a failed
   in-place shrink of the only OS volume has no safe recovery story.
2. **`--compact` closes the gap that leaves.** A shrink frees space in the *middle*
   of the disk — WinRE and any other trailing partitions stay parked at the old end,
   so the layout still ends where it always did. No inbox tool can move a partition.
   `--compact` packs everything after the Windows partition down against it:

   ```
   diskclone clone --source 0 --target 1 --compact --new-ids
   ```

The Windows partition is the anchor: it does not move, and neither does anything
ahead of it (the ESP, and on ARM64 the platform/firmware partitions, are referenced
by absolute location). **No partition changes length** — `--compact` rewrites the
partition table and nothing else, so no filesystem is inspected, trusted or modified.
Relocating the recovery partition does invalidate the clone's WinRE registration,
handled exactly as under `--expand` (see [Recovery environment](#recovery-environment-winre)).

If the target still does not fit, the refusal does the arithmetic: it prints the
planned partition table, how much unallocated space `--compact` would reclaim, and
the exact size the Windows partition must come down to.

It also answers the question that usually comes next — *"Windows only offered me
half of what you're asking for"*. Free space is a poor predictor of how far NTFS
will shrink; what matters is the **highest allocated cluster**, since shrinking past
it means relocating whatever sits there. diskclone reads that from the volume bitmap
(read-only, no lock, no shrink attempted) and reports it as a ceiling — deliberately
*not* as a verdict, because NTFS relocates ordinary files as a matter of course and
only immovable ones actually pin a shrink:

```
  Allocation ceiling: the highest allocated cluster sits at 1.08 TiB, above the
  928.22 GiB you need. Shrinking past it means relocating what is up
  there, and whether that works depends entirely on WHAT is up there - NTFS
  moves ordinary files as a matter of course, and immovable ones not at all.
  Settle which case this is (elevated):
    fsutil volume querycluster C: 0x10f4a2b1
      an ordinary file  -> the shrink can move it; expect to repeat the
                           shrink a few times, and 'defrag C: /X' helps
      pagefile/hiberfil -> a real floor; clear it as below, then reboot
      $Mft / $LogFile / anything under \$Extend -> NTFS metadata, immovable;
                           chkdsk and a defrag pass are the only levers
```

`fsutil volume querycluster` names the file occupying that cluster, which turns a
shrink that silently stops short into a specific thing to go disable. It is printed
with the volume's drive letter where it has one, falling back to the volume device
path *without* a trailing backslash — the trailing-backslash GUID form that the
volume APIs return is the one spelling `fsutil` rejects.

Because the answer is nearly always one of the same three files, the refusal also
measures them directly and prints the commands that remove them:

```
  Immovable files on that volume - NTFS will not relocate these, so a
  shrink stops at the highest one no matter how much free space there is:
    hiberfil.sys     19.1 GiB
    pagefile.sys     33.2 GiB
    swapfile.sys     16.0 MiB
    ----------------
    total            52.3 GiB

  Removing them before the shrink is the single highest-leverage step:
    powercfg /h off
        removes hiberfil.sys (also turns off Fast Startup)
    sysdm.cpl -> Advanced -> Performance: Settings -> Advanced ->
    Virtual Memory: Change -> uncheck automatic -> No paging file -> Set
        removes pagefile.sys and swapfile.sys
  REBOOT after both, then shrink. Restore both once the clone is made.
  Shadow-copy storage (System Protection) is the third usual culprit:
    vssadmin list shadowstorage
```

Sizes come from `GetFileAttributesEx`, which reads metadata without opening the
file — `pagefile.sys` and `hiberfil.sys` cannot be opened at all while in use, so
nothing handle-based would see them. Files that are absent are simply omitted.

### Cloning into a different machine

A clone is faithful, which is exactly the problem when the destination is a
*different* machine. **This is not supported.** It may well boot — it has, across
two different vendors' Snapdragon laptops — while leaving three layers
mismatched, none of which a block-level cloner can fix:

- **Windows activation does not travel.** A digital license is bound to the
  source machine's hardware, and OEM licenses live in the destination's UEFI
  firmware (the MSDM ACPI table), where a *clean install* picks them up
  automatically. A clone does not: it arrives carrying the source machine's
  installed product key and activation state, and will not spontaneously adopt
  the destination's firmware key.
- **OEM push-button-reset payload.** `C:\Recovery\Customizations\*.ppkg` and
  `C:\Recovery\OEM\` are the source vendor's factory provisioning. They live
  **inside the Windows partition**, and "Reset this PC" re-applies them —
  *including with Cloud Download*, which replaces the Windows bits from
  Microsoft but deliberately re-applies local OEM customization, because
  push-button reset restores a machine to factory state and factory includes
  the OEM layer. Observed in practice: a cloud-download reset on vendor B's
  laptop reinstated vendor A's utilities. Excluding the OEM recovery
  *partition* would not prevent this; the payload is not in a partition that
  can be excluded.
- **Platform/firmware partitions.** On ARM64 (Qualcomm) machines most of the
  partition table is device-specific boot firmware — a dozen or more small
  partitions ahead of the ESP. diskclone copies them faithfully, which
  cross-model means one vendor's platform firmware on another's hardware.

The supported path for moving a *set-up Windows* to a new machine remains a
clean install on the destination plus a data/settings migration, and
`sysprep /generalize` is the rigorous way to move an install across hardware —
at the cost of OOBE, a new profile, and an activation reset, which throws away
most of what you were trying to keep.

If you clone anyway, `--strip-oem` and `--drivers` address the second and third
problems above. Both edit the clone's *contents*, so both require `--new-ids`:
that is the only mode that can mount the clone (see
[Recovery environment](#recovery-environment-winre) for why).

The two steps run on **different machines**, so install diskclone on both —
each gets the build for its own architecture, and nothing has to be carried
around. The only thing that travels between them is the exported driver folder
itself, on a USB drive or a network share.

**1. On the DESTINATION machine**, while it still boots its own image and
before its disk is replaced, harvest its drivers:

```
diskclone harvest-drivers D:\NewMachineDrivers
```

This runs inbox `pnputil /export-driver *`, pulling every third-party package
out of that machine's driver store — everything its OEM and Windows Update
installed for that hardware. It also writes a `diskclone-harvest.txt` marker
recording the machine name and SMBIOS model, because harvesting on the wrong
machine is otherwise invisible: an export taken on the cloning workstation looks
identical to one taken on the destination, and the mistake only surfaces later
as missing hardware. `--drivers` **requires** that marker, so it cannot be
pointed at an arbitrary directory that merely happens to contain a `.inf`, and
the clone plan prints the recorded machine so a mismatch is visible before you
confirm.

**2. On the SOURCE machine**, clone to the new disk, staging those drivers and
dropping the source's OEM payload:

```
diskclone clone --source 0 --target 1 --new-ids --expand ^
                --strip-oem --drivers D:\NewMachineDrivers
```

`--drivers` stages the set with inbox `DISM /Add-Driver /Recurse` against the
offline clone, so first boot on the new hardware matches real drivers instead
of falling back to inbox generics and waiting on Windows Update. `--strip-oem`
renames `Recovery\Customizations`, `Recovery\OEM` and `Recovery\AutoApply`
aside (to `*.diskclone-bak` — reversible, never deleted); `Recovery\WindowsRE`
is deliberately untouched.

The empty-directory case is refused at plan time, before anything is written.
Note that `--strip-oem` governs what a *future* reset re-applies; it does not
uninstall OEM software already present in the cloned image. And none of this
addresses activation.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | Success |
| 1 | Usage error |
| 2 | Not elevated |
| 3 | Safety refusal (target not modified) |
| 4 | Source could not be frozen — a volume could be neither VSS-snapshotted nor exclusively locked for a consistent copy. Both are attempted *before* the target is touched, so the target is not modified |
| 5 | Copy/I-O error — the error message states explicitly whether the target was already wiped |
| 6 | Finalization failure — data copy succeeded; the message contains the manual commands to finish (temp drive letters are kept mounted so those commands work as printed) |
| 130 | Cancelled by user — the message states the target's actual state |

Every failure after the confirmation prompt appends the target's true state to the
error message ("was NOT modified" vs "previous contents are DESTROYED"), including
whether the target was left with the persistent OFFLINE attribute.

## Safety

The tool refuses to run (exit 3, before any write) when:

- source and target are the same disk, or the target hosts the running OS, the
  in-use system partition (boot files/ESP — even on a different disk than
  C:\Windows), or a pagefile
- either disk is a dynamic disk or Storage Spaces member
- either disk's partition table cannot be read (never treated as "empty")
- logical sector sizes differ (512e ↔ 4Kn cloning is unsupported)
- any source partition is BitLocker-protected — on **or suspended**
  (decrypt fully first: `manage-bde -off C:`)
- the source has MBR extended/logical partitions
- the target is smaller than the planned layout requires — the refusal prints the
  partition table, how much `--compact` could reclaim, and how far the Windows
  volume must be shrunk (see [Cloning to a smaller disk](#cloning-to-a-smaller-disk))

Before any destructive work, the plan and the confirmation prompt both list what
the target currently holds — partition sizes, drive letters and volume labels —
and confirming requires typing one of those **volume labels** back (falling back
to the disk number only when the target has no labels), unless `--force`.
Challenging on the label rather than the disk number is deliberate: the disk
number is the same token just typed on the command line, so a mistyped one
confirms itself, whereas the label has to be read off the listing. It is an
attention check rather than proof of identity — the label is on screen — but it
is the step at which someone notices the disk is their backup drive.

Both disks' identities (serial, model, size, sector size, partition style, disk
ID) are re-verified after the confirmation prompt, immediately before the first
destructive operation — a disk swapped during the prompt is detected and refused.

Consistency guarantees: **all** NTFS source volumes are VSS-snapshotted (not
just the system disk — a mounted data disk is equally torn by a live copy).
If a volume cannot be snapshotted, it is exclusively locked for the copy or
the clone fails; a mounted, writable volume is never silently copied.

That rule covers **every** source volume, not only the NTFS ones. Partitions
copied raw — the ESP on any UEFI disk, plus ReFS and unrecognized filesystems —
cannot be shadow-copied at all (VSS needs NTFS/ReFS; an ESP is FAT32), so their
volumes are exclusively locked for the duration of the copy instead. Those locks
are taken *before* the target is touched, so a volume that refuses to lock
aborts the clone with the target intact rather than mid-copy.

When the source is **not** the running OS — a foreign disk on a dock, say — a
VSS failure is no longer fatal: nothing is writing to an idle disk, so an
exclusive lock delivers the same consistency a snapshot would, and the copy falls
back to it. For a live source there is no such fallback, and VSS failing is still
fatal, because the running OS volume can never be locked.

## Known v1 limitations

- diskclone never shrinks a filesystem. Cloning to a smaller disk works only once
  *you* have shrunk the Windows volume; `--compact` then closes the gap that leaves.
  See [Cloning to a smaller disk](#cloning-to-a-smaller-disk).
- BitLocker sources must be decrypted first; the clone is written unencrypted
  (re-enable BitLocker on the clone after first boot if desired).
- ReFS volumes are copied raw (full partition span) rather than used-clusters-only.
- `pagefile.sys`/`swapfile.sys`/`hiberfil.sys` contents are excluded by VSS and arrive
  as zeroed clusters — harmless; Windows recreates them.
- Cloning between disks with different logical sector sizes is refused.
- Cloning into a *different* machine is unsupported. `--strip-oem` and
  `--drivers` mitigate the OEM-payload and driver halves of the problem;
  activation and (on ARM64) the platform firmware partitions are not addressed.
  See [Cloning into a different machine](#cloning-into-a-different-machine).
- In default identity mode a relocated recovery partition needs one manual
  `reagentc /disable && reagentc /enable` after first boot; only `--new-ids`
  can re-point it automatically, and whether that alone leaves WinRE enabled
  after first boot is not yet verified (check `reagentc /info`).

## Validated hardware

Both architectures are built in CI, but CI runners are x64 and cannot execute
the ARM64 binary, so only the x64 build is smoke-tested and runs the VHDX test
there. The ARM64 build has passed the same VHDX test natively on a Snapdragon
X2 Elite Extreme. Even so, "the tests pass" and "the clone boots" are different
claims. The following have been exercised live — cloning a running system disk
and booting from the result:

| Architecture | Platform | Storage | Exercised |
|---|---|---|---|
| ARM64 | Asus Zenbook A16 — Snapdragon X2 Elite | Samsung NVMe | Live clone of the running system disk onto a larger drive, booted from the clone |
| ARM64 | HP Omnibook X — Snapdragon X2 Elite | Samsung NVMe | Live clone of the running system disk onto a larger drive, booted from the clone |
| x64 | Dell Precision 7560 — Intel Core i9, 11th generation | Dual Samsung 990 NVMe | `harvest-drivers` and `--drivers` against a real Windows image |

**Reports of additional validated hardware are very much appreciated.** Open an
issue with the architecture, the chipset or laptop model, the source and target
disk types and buses (NVMe / SATA / USB enclosure), the partition style
(GPT or MBR), and which options you used. Storage-controller and USB-bridge
behaviour is precisely the class of problem that no single developer can cover
alone — misreported sector sizes, devices that refuse the offline attribute, and
volumes that will not lock all show up as hardware-specific surprises.

Scope worth stating plainly: between them these runs cover the core path — plan,
VSS snapshot, copy, partition-table authoring, booting the result — and the
driver-harvest flow. Two things have still never run against real hardware:
`--strip-oem`, and the exclusive locking of non-NTFS source volumes (the ESP)
added most recently. See [AI assistance](#ai-assistance).

## Installing

Distribution is via winget as a portable package:

```
winget install Spruill-1.DiskClone
```

(Not yet published — until then, build from source or grab a GitHub release.)

This installs a shim into `%LOCALAPPDATA%\Microsoft\WinGet\Links`, which is on
`PATH`. Because the app manifest requests `requireAdministrator`, **every**
invocation raises a UAC prompt — including read-only ones like `diskclone list`.
That is expected: the tool cannot open `\\.\PhysicalDriveN` at all without
elevation. It is also why `diskclone completion powershell` resolves disk
numbers through WMI rather than by calling diskclone, so pressing Tab never
prompts.

Manifest templates and the submission process live in
[`packaging/winget/`](packaging/winget/README.md).

## Signing

Released binaries are Authenticode-signed with **Azure Artifact Signing**
(renamed from Trusted Signing in January 2026) as part of the release workflow,
using OIDC federated credentials — no signing secret is stored in the
repository. Configuration lives in the repository's Actions settings rather than
in the workflow file:

| Kind | Name | Purpose |
|---|---|---|
| Secret | `AZURE_CLIENT_ID` | App registration backing the federated credential |
| Secret | `AZURE_TENANT_ID` | Entra tenant |
| Secret | `AZURE_SUBSCRIPTION_ID` | Subscription holding the signing account |
| Variable | `AZURE_SIGNING_ENDPOINT` | Regional endpoint, e.g. `https://eus.codesigning.azure.net/` |
| Variable | `AZURE_SIGNING_ACCOUNT` | Artifact Signing account name |
| Variable | `AZURE_CERT_PROFILE` | Certificate profile name |

The app registration needs the **Artifact Signing Certificate Profile Signer**
role on the certificate profile, plus a federated credential scoped to this
repository; the workflow declares `id-token: write` for OIDC.

Two properties the workflow enforces rather than assumes:

- **Timestamping.** Artifact Signing issues short-lived certificates (~72
  hours), so every signature is countersigned via
  `http://timestamp.acs.microsoft.com`. Without that a release stops validating
  within days of publication while looking perfectly fine on the day it was cut.
  `timestamp-rfc3161` is therefore set explicitly rather than left to the
  action's default.
- **Order.** Build → sign → zip → hash. The signature lives inside the `.exe`,
  so hashing before signing would publish — and have winget pin — the hash of an
  unsigned binary.

A verification step then fails the release outright if `Get-AuthenticodeSignature`
reports anything other than `Valid`, or if the RFC3161 countersignature is
missing.

Note that SmartScreen reputation is independent of signature validity: a new
publisher identity accrues reputation over time, so early downloads may still
warn even when the signature is good.

## Building

Visual Studio 2022 (v143) with the Windows SDK. No packages — the single header-only
dependency (WIL) comes in as a git submodule:

```
git clone --recurse-submodules https://github.com/Spruill-1/DiskClone.git
msbuild DiskClone.sln /p:Configuration=Release /p:Platform=x64
msbuild DiskClone.sln /p:Configuration=Release /p:Platform=ARM64
```

Static CRT (`/MT`), C++20, `/W4 /WX`, single self-contained `diskclone.exe` per platform.

Both architectures are shipped because **there is no universal binary** — run the
build native to the machine. diskclone resolves the inbox tools it invokes
(`bcdboot`, `reagentc`, `dism`, `pnputil`) through `GetSystemDirectory`, and an
emulated process runs under WOW64, where that path redirects to `SysWOW64`. On
ARM64 Windows that directory contains no `bcdboot.exe` and no `pnputil.exe` at
all, and its `dism.exe`/`reagentc.exe` are x86:

```
System32  : bcdboot.exe=ARM64  reagentc.exe=ARM64  dism.exe=ARM64  pnputil.exe=ARM64
SysWOW64  : bcdboot.exe=MISSING  reagentc.exe=x86  dism.exe=x86  pnputil.exe=MISSING
```

So the x64 build under ARM64 emulation would fail every shell-out: `--new-ids`
finalization, the WinRE re-point, `harvest-drivers`, and `--drivers`. This is
also why a multi-machine workflow installs diskclone on each machine rather
than carrying one binary between them.

## Design notes

- The target's final partition table (including `--expand` sizes and `--compact`
  offsets) is authored in a single
  `IOCTL_DISK_SET_DRIVE_LAYOUT_EX` call; GPT backup structures land at the true end of
  the target disk automatically.
- NTFS copies read the volume bitmap via `FSCTL_GET_VOLUME_BITMAP` and additionally
  replicate the first 1 MiB and the NTFS backup boot sector (the sector past
  `NumberSectors`, which is absent from the bitmap and unreadable through a mounted
  volume handle — it is reconstructed from sector 0, of which it is by definition a copy).
- MBR targets get the source's 440-byte bootstrap spliced into sector 0 while keeping
  the freshly written partition table, signature, and `0x55AA`.
- `ReAgent.xml` locates WinRE by GPT disk GUID plus absolute byte offset, so any
  clone that moves the recovery partition or restamps the disk identity
  invalidates it. Repair goes through inbox `reagentc /setreimage`, which is
  designed for offline images — the same reasoning that puts `bcdboot` rather
  than hand-written BCD hives in `--new-ids`.
- The target disk is set offline (persist) for the copy, which both permits raw writes
  and prevents automount interference; devices that reject the offline attribute fall
  back to per-volume lock/dismount with held handles.

## AI assistance

Parts of this project were built with AI assistance (Anthropic's Claude),
concentrated in two areas:

**Automated testing.** The end-to-end VHDX test (`tests/vhd-test.ps1`) and the
CI smoke tests were extended with AI help — most usefully with coverage for
`--expand` partition relocation and its payload integrity, which previously had
none at all: the original test's only partition never moved, so the relocation
code path went entirely unexercised.

**Security and functional hardening.** The codebase was put through a
multi-agent adversarial review across five lenses — same-machine cloning,
machine-to-machine cloning, cloning via a third machine, accidental user error,
and malicious abuse. Every candidate finding was then handed to a separate agent
whose instructions were to *refute* it and to default to "refuted" unless it
could positively demonstrate the defect was real and reachable. Roughly a third
of the initial findings died at that stage, including several plausible-sounding
ones. The survivors produced fixes across error reporting, pre-flight validation,
source-volume locking, drive-letter handling, and the destructive confirmation
prompt.

### What that does and does not mean

This matters for a tool that erases disks, so it is worth being precise about the
limits:

- **The review was static.** Agents read code; they did not run it. It can find
  logic errors, wrong messages, and unreachable guarantees. It cannot find what
  only appears when real hardware, real firmware, and a real Windows install are
  involved.
- **Some paths still have no runtime coverage.** `--strip-oem` and the exclusive
  locking of non-NTFS source volumes have never executed against a real Windows
  image, because exercising them requires a physical second disk and a real
  installation. CI's VHDX test covers the copy path, partition-table authoring,
  `--expand` relocation, `--compact` packing and identity preservation — and
  nothing beyond that; in particular its only raw-copied partition is an MSR,
  which has no volume, so the source-locking path is never reached there either.
  `--compact` has additionally **never been run against a real Windows install**:
  its VHDX round asserts the packing arithmetic and payload integrity, but
  nothing has yet booted from a compacted clone. A green CI badge should
  be read with that scope in mind. See
  [Validated hardware](#validated-hardware) for what has been run live.
- **"No security findings" is a bounded claim.** The security lens surfaced
  nothing that crossed a privilege boundary, but this tool requires
  administrator rights to run at all, so its threat model is an administrator
  operating on their own disks. Admin-to-admin is not a boundary crossing. That
  is not the same as saying the code is unbreakable.

Every AI-proposed change was reviewed before landing, and the human author
remains responsible for the result. Bug reports are welcome and expected.

## License

MIT — see [LICENSE](LICENSE).
