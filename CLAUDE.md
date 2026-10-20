# CLAUDE.md — diskclone

Native C++ CLI that clones physical disks on Windows while preserving bootability,
including cloning the **running** system disk. Built only on inbox Microsoft APIs
(Win32 disk/volume IOCTLs, VSS requester API, C++/WinRT for COM, shell-outs to inbox
`bcdboot`/`reagentc`/`dism`/`pnputil`). Sole dependency is WIL — header-only, vendored
as a git submodule, compile-time only.

`README.md` is the user-facing spec (usage, safety rules, exit codes, rationale) and is
deliberately detailed. Read it before changing behavior; behavior changes usually need a
README change in the same commit.

## Build and test

MSBuild is **not** on PATH here — resolve it through vswhere:

```powershell
$msbuild = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" `
    -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe'
& $msbuild DiskClone.sln /m /p:Configuration=Release /p:Platform=x64      # or ARM64
```

- Output: `x64\Release\diskclone.exe`, `ARM64\Release\diskclone.exe`.
- The submodule must be present: `git submodule update --init --recursive` (WIL headers
  in `external\wil\include`).
- C++20, `/W4 /WX` (CI passes `/warnaserror` too), static CRT `/MT`, Unicode, conformance
  mode on. A warning is a build break — do not silence one without understanding it.
- End-to-end test: `.\tests\vhd-test.ps1 -ExePath .\x64\Release\diskclone.exe`. Runs
  GPT, MBR, COMPACT and SHRINKADVICE rounds against scratch VHDX disks via inbox
  diskpart; **requires an elevated prompt** and touches no physical disk. Exit 0 = all assertions passed.
- CI (`.github/workflows/ci.yml`) builds x64+ARM64 × Debug+Release; only x64 binaries can
  *execute* on the runner, so ARM64 is build-coverage only.

Running `diskclone` itself always raises UAC — the manifest requires administrator and
raw `\\.\PhysicalDriveN` access is impossible without it.

## Source map (`src/`)

Every header opens with a block comment stating the module's role and the reasoning
behind its design. **Those comments are the design docs — read them first, and keep them
truthful when you change the code.**

| File | Responsibility |
|---|---|
| `main.cpp` | CLI parsing, `list`/`help`/`completion`/`harvest-drivers` verbs, and `CmdClone` — the only place that sequences destructive work |
| `layout.cpp/.h` | The planning brain: read-only safety gauntlet produces an immutable `ClonePlan`. Everything destructive consumes the plan verbatim |
| `disks.cpp/.h` | `\\.\PhysicalDriveN` model + disk-level IOCTLs, identity revalidation |
| `volumes.cpp/.h` | Volume enumeration, volume↔disk mapping, filesystem sniffing, lock/dismount, read-only shrink-floor probe |
| `vss.cpp/.h` | RAII VSS snapshot set (`IVssBackupComponents`, auto-release on unwind) |
| `copy.cpp/.h` | Copy engine: NTFS used-clusters-only (volume bitmap) or raw partition span |
| `bootfix.cpp/.h` | MBR bootstrap splice, `--new-ids` finalization epilogue, swap instructions |
| `migrate.cpp/.h` | Cross-machine helpers: driver harvest/inject, OEM payload strip |
| `privileges.cpp/.h` | Elevation check + SeBackup/SeRestore/SeManageVolume |
| `util.h` | Typed `Error`/`ExitCode`, aligned buffers, formatting, inbox-tool invocation, `Progress` |

## Invariants — breaking these is how this tool destroys someone's data

- **Order in `CmdClone`:** plan (read-only) → confirm → revalidate both disk identities →
  open source → take *all* VSS snapshots → take held source locks → wipe target → copy →
  finalize. Anything that can fail and is knowable up front must be proven **before** the
  first destructive IOCTL, so every pre-wipe failure can truthfully say "target not modified".
- **Truthful failure state.** `targetModified` flips immediately before `DeleteDriveLayout`;
  `copyComplete` flips after the flush. Every post-confirmation error appends the target's
  *actual* state. A post-copy failure must say the data copy is complete and must not tell
  the user to re-clone or reinitialize.
- **The plan is the single source of truth.** The Windows partition is identified exactly
  once, in `layout.cpp`, so `--expand` sizing and `--new-ids` finalization can never disagree.
- **Inbox tools resolve through `System32Path` (`GetSystemDirectory`), never PATH.** These
  run elevated, so PATH lookup would be a privilege-escalation hole — and under WOW64 that
  path redirects to SysWOW64, which on ARM64 Windows has no `bcdboot.exe`/`pnputil.exe` at all.
- **No silently torn copy, ever.** Every source volume is either VSS-snapshotted or
  exclusively locked. A live source that cannot be snapshotted is fatal (the running OS
  volume can never be locked); an idle source may fall back to locking.
- **Capture `GetLastError()` into a local before building any message string** — message
  construction heap-allocates and can clobber it (`util.h` documents the call-site contract).
- `--strip-oem` and `--drivers` edit the clone's contents, so both require `--new-ids`
  (only that mode can mount the clone). Rejected during argument parsing, before any disk opens.

## Style (settled in commit 90f49b8 — follow it, don't re-decide it)

- Allman braces, 4-space indent, contents of `namespace DiskClone` indented. Short bodies
  may stay on one line: `if (disk.number == number) { return &disk; }`.
- `PascalCase` functions and types, `camelCase` locals and parameters, `m_` members,
  `k` prefix for constants (`kEspType`, `kMiB`). Spell names out — no abbreviations.
- Wide strings (`std::wstring`, `L""`) throughout; the project is Unicode-only.
- **Prefer well-defined upstream helpers over custom RAII:** WIL for Win32 handles and
  allocations, C++/WinRT (`winrt/base.h`) as the COM interaction layer, `std::unique_ptr`
  for pimpl. Hand-rolled RAII only where nothing upstream fits.
- Errors are thrown as typed `DiskClone::Error` carrying an `ExitCode`; `wmain` maps them
  at the boundary. Don't thread error codes back up through the call stack.
- Include order: project headers, then Windows headers, then std headers.
- Comments explain **why**, not what. This codebase's comments carry the reasoning for
  non-obvious Windows behavior — that is the house style, so match its density.

## Settled decisions — do not re-propose without new information

- **Cloning into a different machine stays officially unsupported.** The mitigation is
  harvesting the destination machine's **drivers** (`harvest-drivers` / `--drivers`) plus
  `--strip-oem`. Composing a hybrid disk from the destination's platform/ESP/recovery
  partitions was considered and rejected: the OEM reset payload lives *inside* the Windows
  partition, so excluding partitions cannot fix it. Activation and ARM64 platform firmware
  are knowingly unaddressed — say so plainly rather than implying the mitigations make it safe.
- **Multi-machine workflows install diskclone on each machine**, matching that machine's
  architecture. Only *data* (the exported driver folder) travels between machines. There is
  no universal binary, and no USB-carried-binary story.
- v1 scope: BitLocker sources must be decrypted first (refused even when merely suspended),
  differing logical sector sizes refused, MBR extended/logical partitions refused.
- **Smaller targets: `--compact` only, never a filesystem shrink.** The copy engine writes
  every extent at a volume-relative offset, so the filesystem on the clone is always exactly
  source-sized — shortening a partition below its filesystem is not something a block copier
  can do. `--compact` therefore only *relocates*: it packs the partitions after the Windows
  partition down against it to close gaps, changing no partition's length and reading no
  filesystem. Shrinking the Windows volume stays the user's job (Disk Management/diskpart),
  because doing it on the source would break the "never writes to the source disk" promise
  that the truthful-failure model in `CmdClone` depends on. Whether to offer an explicit
  opt-in that performs that shrink is **an open question — ask before implementing either way.**
  (Supersedes the former "no shrink-to-smaller target" scope decision, lifted 2026-09-15.)

## Claims discipline

The README's testing claims are deliberately bounded, and that precision is a feature.
Do not upgrade them without a real run:

- `--strip-oem` and the exclusive locking of non-NTFS source volumes have **never** executed
  against a real Windows image. The VHDX test's only raw-copied partition is an MSR, which
  has no volume, so the source-locking path is unreached there too.
- Live-validated hardware is listed in the README's *Validated hardware* table; adding a row
  means someone actually cloned that configuration and booted the result.
- The AI-assisted adversarial review was **static** — agents read code, they did not run it.

## Release

`src/version.h` is the single source of truth for the version (consumed by `version.rc` and
`--version`). Pushing a `v*` tag runs `.github/workflows/release.yml`: build both
architectures → Authenticode-sign via Azure Artifact Signing (OIDC through the `release`
GitHub environment, no stored secret) →
zip → hash. **That order matters** — the signature lives inside the `.exe`, so hashing first
would publish the hash of an unsigned binary. Signatures are RFC3161-countersigned
explicitly (the signing certs live ~72 hours), and the release fails if verification reports
anything but `Valid`. winget manifest templates live in `packaging/winget/`, rendered by
`render.ps1`.
