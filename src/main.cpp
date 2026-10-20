// diskclone entry point: CLI parsing, the `list` verb, and the `clone`
// orchestration — the one place that sequences the destructive work:
//
//   plan (read-only) → confirm → revalidate identities → snapshot → wipe →
//   copy → finalize
//
// Ordering invariants worth knowing before touching this file:
//   - The source disk is opened and ALL VSS snapshots are taken BEFORE the
//     first destructive IOCTL, so every pre-wipe failure truthfully reports
//     "target not modified".
//   - Both disks' identities are re-verified after the confirmation prompt
//     (disk numbers get reused when devices come and go).
//   - Every post-confirmation failure appends the target's true state to the
//     error message; targetModified flips right before DeleteDriveLayout.

#include "bootfix.h"
#include "copy.h"
#include "disks.h"
#include "layout.h"
#include "migrate.h"
#include "privileges.h"
#include "version.h"
#include "volumes.h"
#include "vss.h"

#include <winioctl.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>

namespace DiskClone
{
    volatile long g_cancelled = 0;
}

using namespace DiskClone;

namespace
{
    BOOL WINAPI CtrlHandler(DWORD eventType)
    {
        if (eventType == CTRL_C_EVENT || eventType == CTRL_BREAK_EVENT || eventType == CTRL_CLOSE_EVENT)
        {
            InterlockedExchange(&g_cancelled, 1);
            fwprintf(stderr, L"\nCancelling... (finishing current block)\n");
            return TRUE;
        }

        return FALSE;
    }

    void PrintSynopsisAndOptions()
    {
        wprintf(
            L"diskclone %s - clone physical disks on Windows, preserving bootability\n\n"
            L"Usage:\n"
            L"  diskclone list\n"
            L"  diskclone clone --source N --target N [--expand | --compact] [--new-ids]\n"
            L"                                        [--force] [--dry-run]\n"
            L"                                        [--strip-oem] [--drivers DIR]\n"
            L"  diskclone harvest-drivers DIR\n"
            L"  diskclone help\n"
            L"  diskclone completion powershell\n"
            L"  diskclone --version\n\n",
            DC_VERSION_STRING);
        wprintf(
            L"Options:\n"
            L"  --source N   source physical disk number (see 'diskclone list')\n"
            L"  --target N   target physical disk number - ALL DATA ON IT IS DESTROYED\n"
            L"  --expand     grow the Windows partition to fill a larger target;\n"
            L"               trailing partitions (e.g. WinRE) are relocated to the disk end\n"
            L"  --compact    pack the partitions after the Windows partition down against it,\n"
            L"               closing unallocated gaps so the layout fits a SMALLER target\n"
            L"  --new-ids    stamp fresh disk/partition IDs and repair boot files with bcdboot\n"
            L"               so source and clone can stay connected side by side\n"
            L"  --force      skip the interactive confirmation\n"
            L"  --dry-run    print the clone plan and exit without touching anything\n"
            L"  --strip-oem  rename the source vendor's reset payload aside on the clone, so\n"
            L"               'Reset this PC' there yields clean Windows (requires --new-ids)\n"
            L"  --drivers DIR  stage a harvested driver set into the clone, so the destination\n"
            L"               machine's hardware is matched at first boot (requires --new-ids)\n");
    }

    // Short form, printed on argument errors.
    void Usage()
    {
        PrintSynopsisAndOptions();
        wprintf(L"\nRun 'diskclone help' for a walkthrough and details.\n");
    }

    // Full guide, printed by 'diskclone help' (and --help/-h/-?//?).
    int CmdHelp()
    {
        PrintSynopsisAndOptions();
        wprintf(
            L"\n"
            L"What it does:\n"
            L"  Copies one physical disk onto another - including the disk Windows is\n"
            L"  currently running from - and keeps the result bootable. The typical job:\n"
            L"  move Windows to a bigger drive (HDD -> SSD, small SSD -> big SSD).\n"
            L"  A running system is copied from VSS snapshots, so the clone is consistent\n"
            L"  even while you keep using the machine.\n\n"
            L"Quick start (upgrade your boot drive to a bigger one):\n"
            L"  1. Connect the new drive and open an elevated (Administrator) prompt.\n"
            L"  2. Run:  diskclone list\n"
            L"     Note the disk numbers of your current drive and the new one.\n"
            L"     The disk hosting the running OS is marked [SYSTEM].\n"
            L"  3. Preview first:  diskclone clone --source 0 --target 1 --expand --dry-run\n"
            L"     This prints the exact clone plan and touches nothing. Review it.\n"
            L"  4. Re-run without --dry-run. diskclone lists what is on the target and\n"
            L"     asks you to type one of its volume labels back (or its disk number, if\n"
            L"     it has no labels) - ALL DATA ON THE TARGET IS DESTROYED.\n"
            L"  5. When it finishes: shut down, swap the drives, boot from the clone.\n\n");
        wprintf(
            L"Choosing an identity mode:\n"
            L"  default      A true clone: the target keeps the source's disk identity and\n"
            L"               boots unchanged after you physically swap the drives. Until\n"
            L"               then the clone is left OFFLINE (Windows cannot keep two disks\n"
            L"               with the same identity online at once).\n"
            L"  --new-ids    The clone gets a fresh identity, comes online immediately, and\n"
            L"               its boot files are rebuilt with bcdboot. Use this when source\n"
            L"               and clone should stay connected side by side.\n\n"
            L"Cloning to a SMALLER disk:\n"
            L"  Partition lengths are copied verbatim, so what must fit on the target is\n"
            L"  the source's LAYOUT, not the bytes in use on it. Free space inside the\n"
            L"  Windows volume does not help on its own.\n"
            L"    1. Shrink the Windows volume yourself (Disk Management -> Shrink Volume,\n"
            L"       or diskpart). diskclone never writes to the source disk, so this step\n"
            L"       cannot be automated away.\n"
            L"    2. That leaves the trailing partitions (WinRE and friends) stranded at\n"
            L"       the old end of the disk, and no inbox tool can move a partition.\n"
            L"       --compact does: it packs everything after the Windows partition down\n"
            L"       against it, closing the gap you just made.\n"
            L"         diskclone clone --source 0 --target 1 --compact --new-ids\n"
            L"  No partition changes size, so no filesystem is touched - --compact only\n"
            L"  rewrites the partition table. If the target still does not fit, the refusal\n"
            L"  tells you exactly how much further to shrink.\n\n"
            L"Moving to a DIFFERENT machine:\n"
            L"  Not supported, and three things do not travel with a clone: Windows\n"
            L"  activation, the source vendor's OEM layer, and the destination machine's\n"
            L"  drivers. --strip-oem and --drivers address the last two. Install diskclone\n"
            L"  on both machines; only the exported driver folder moves between them.\n"
            L"    1. On the DESTINATION machine, while it still boots its own image:\n"
            L"         diskclone harvest-drivers D:\\NewMachineDrivers\n"
            L"    2. On the SOURCE machine, clone to the new disk with those drivers:\n"
            L"         diskclone clone --source 0 --target 1 --new-ids --expand \\\n"
            L"                         --strip-oem --drivers D:\\NewMachineDrivers\n"
            L"  Both options edit the clone's contents, so both need --new-ids (the only\n"
            L"  mode that can mount it). harvest-drivers stamps the export with the machine\n"
            L"  it came from, --drivers refuses anything that is not such an export, and the\n"
            L"  plan prints that machine so a wrong-machine harvest is visible before you\n"
            L"  confirm. Activation you must still sort out yourself.\n\n"
            L"Recovery environment:\n"
            L"  Windows locates WinRE by disk ID plus a byte offset, so a clone that moves\n"
            L"  the recovery partition (--expand, --compact) or restamps the disk identity\n"
            L"  (--new-ids)\n"
            L"  leaves that registration stale - 'Reset this PC' and Advanced Startup stop\n"
            L"  finding it. --new-ids repairs this for you; in the default mode diskclone\n"
            L"  prints the two reagentc commands to run once after the first boot.\n\n"
            L"Safety:\n"
            L"  - Nothing is written before you confirm; --dry-run previews any clone.\n"
            L"  - Refuses to overwrite the running OS disk, the in-use boot/system\n"
            L"    partition, or a disk holding a pagefile.\n"
            L"  - BitLocker-protected sources are refused; decrypt fully first\n"
            L"    (manage-bde -off C:).\n"
            L"  - If anything fails, the error message states exactly whether the target\n"
            L"    was modified.\n\n");
        wprintf(
            L"Tab completion (PowerShell):\n"
            L"  Generate the completer script once (elevated), then load it from your\n"
            L"  PowerShell profile:\n"
            L"    diskclone completion powershell > \"$HOME\\diskclone-completion.ps1\"\n"
            L"    Add-Content $PROFILE '. \"$HOME\\diskclone-completion.ps1\"'\n"
            L"  Completes verbs, clone options, and attached disk numbers (with model\n"
            L"  and size shown in the tooltip).\n\n");
        wprintf(
            L"Exit codes:\n"
            L"    0  success\n"
            L"    1  usage error\n"
            L"    2  not elevated\n"
            L"    3  safety refusal (target untouched)\n"
            L"    4  source could not be snapshotted or locked (target untouched)\n"
            L"    5  copy/I-O error (message says whether the target was wiped)\n"
            L"    6  finalization error (data copy succeeded)\n"
            L"  130  cancelled by user\n\n"
            L"Full documentation: https://github.com/Spruill-1/DiskClone\n");
        return 0;
    }

    // Emits a PowerShell argument completer for this tool. Users save the
    // output once and dot-source it from $PROFILE (the exe's manifest requires
    // elevation, so running diskclone itself at profile load would UAC-prompt
    // every shell start). For the same reason the completer resolves disk
    // numbers via WMI rather than by calling 'diskclone list'.
    int CmdCompletion(const std::wstring& shell)
    {
        if (shell != L"powershell")
        {
            fwprintf(stderr, L"unsupported shell '%s' (supported: powershell)\n", shell.c_str());
            return static_cast<int>(ExitCode::Usage);
        }

        wprintf(
            L"# diskclone tab-completion for PowerShell.\n"
            L"# Generate once from an elevated prompt and load from your profile:\n"
            L"#   diskclone completion powershell > \"$HOME\\diskclone-completion.ps1\"\n"
            L"#   Add-Content $PROFILE '. \"$HOME\\diskclone-completion.ps1\"'\n"
            L"Register-ArgumentCompleter -Native -CommandName diskclone, diskclone.exe -ScriptBlock {\n"
            L"    param($wordToComplete, $commandAst, $cursorPosition)\n"
            L"    $words = @($commandAst.CommandElements | Select-Object -Skip 1 | ForEach-Object { $_.Extent.Text })\n"
            L"    if ($wordToComplete -and $words.Count -gt 0 -and $words[-1] -eq $wordToComplete) {\n"
            L"        $words = @($words | Select-Object -SkipLast 1)\n"
            L"    }\n"
            L"    $pairs = @()\n"
            L"    if ($words.Count -eq 0) {\n"
            L"        $pairs = @(\n"
            L"            @{ t = 'list';       d = 'Show physical disks and their numbers' },\n"
            L"            @{ t = 'clone';      d = 'Clone one physical disk onto another' },\n"
            L"            @{ t = 'harvest-drivers'; d = 'Export this machine''s drivers for a later --drivers clone' },\n"
            L"            @{ t = 'help';       d = 'Full guide: quick start, identity modes, safety, exit codes' },\n"
            L"            @{ t = 'completion'; d = 'Emit this tab-completion script' },\n"
            L"            @{ t = '--version';  d = 'Print the version' }\n"
            L"        )\n"
            L"    }\n"
            L"    elseif ($words[0] -eq 'clone') {\n"
            L"        $prev = $words[-1]\n"
            L"        if ($prev -eq '--source' -or $prev -eq '--target') {\n"
            L"            foreach ($disk in (Get-CimInstance Win32_DiskDrive | Sort-Object Index)) {\n"
            L"                $gb = [math]::Round($disk.Size / 1GB)\n"
            L"                $pairs += @{ t = \"$($disk.Index)\"; d = \"$($disk.Model), $gb GB\" }\n"
            L"            }\n"
            L"        }\n"
            L"        elseif ($prev -eq '--drivers') {\n"
            L"            foreach ($dir in (Get-ChildItem -Directory -Path \"$wordToComplete*\" -ErrorAction SilentlyContinue)) {\n"
            L"                $pairs += @{ t = $dir.FullName; d = 'Harvested driver directory' }\n"
            L"            }\n"
            L"        }\n"
            L"        else {\n"
            L"            $opts = @(\n"
            L"                @{ t = '--source';  d = 'Source physical disk number' },\n"
            L"                @{ t = '--target';  d = 'Target disk number - ALL DATA ON IT IS DESTROYED' },\n"
            L"                @{ t = '--expand';  d = 'Grow the Windows partition to fill a larger target' },\n"
            L"                @{ t = '--compact'; d = 'Pack partitions down to fit a smaller target' },\n"
            L"                @{ t = '--new-ids'; d = 'Fresh disk IDs so source and clone can stay attached together' },\n"
            L"                @{ t = '--force';   d = 'Skip the interactive confirmation' },\n"
            L"                @{ t = '--dry-run'; d = 'Print the clone plan without touching anything' },\n"
            L"                @{ t = '--strip-oem'; d = 'Drop the source vendor''s reset payload (needs --new-ids)' },\n"
            L"                @{ t = '--drivers'; d = 'Stage harvested drivers into the clone (needs --new-ids)' }\n"
            L"            )\n"
            L"            $pairs = @($opts | Where-Object { $words -notcontains $_.t })\n"
            L"        }\n"
            L"    }\n"
            L"    elseif ($words[0] -eq 'completion') {\n"
            L"        $pairs = @(@{ t = 'powershell'; d = 'PowerShell completer script' })\n"
            L"    }\n"
            L"    foreach ($pair in $pairs) {\n"
            L"        if ($pair.t -like \"$wordToComplete*\") {\n"
            L"            [System.Management.Automation.CompletionResult]::new($pair.t, $pair.t, 'ParameterValue', $pair.d)\n"
            L"        }\n"
            L"    }\n"
            L"}\n");
        return 0;
    }

    // -----------------------------------------------------------------------
    // list
    // -----------------------------------------------------------------------

    int CmdList()
    {
        auto disks = EnumerateDisks();
        auto volumes = EnumerateVolumes();
        wprintf(L"%-5s %-26s %-8s %-10s %-6s %-9s %-7s %s\n",
            L"Disk", L"Model", L"Bus", L"Size", L"Style", L"Sector", L"State", L"Volumes");
        for (const auto& disk : disks)
        {
            std::wstring letters;
            for (const auto& volume : VolumesOnDisk(volumes, disk.number))
            {
                if (volume.letters.empty()) { continue; }
                if (!letters.empty()) { letters += L" "; }
                letters += volume.letters;
            }

            wchar_t sectorText[16];
            swprintf_s(sectorText, L"%u/%u", disk.logicalSectorSize, disk.physicalSectorSize);
            wprintf(L"%-5d %-26.26s %-8s %-10s %-6s %-9s %-7s %s%s\n",
                disk.number, disk.model.c_str(), disk.busType.c_str(),
                FormatBytes(disk.size).c_str(),
                disk.style == PARTITION_STYLE_GPT ? L"GPT" : disk.style == PARTITION_STYLE_MBR ? L"MBR" : L"RAW",
                sectorText, disk.offline ? L"offline" : L"online", letters.c_str(),
                disk.isSystemDisk ? L"  [SYSTEM]" : L"");
        }

        return 0;
    }

    // -----------------------------------------------------------------------
    // harvest-drivers
    // -----------------------------------------------------------------------

    // Absolute path: pnputil and DISM are separate processes, and a relative
    // path recorded in a plan or an error message is ambiguous.
    //
    // A trailing separator is also dropped here. QuoteArgument already makes it
    // harmless on a command line, but a directory argument does not need one
    // and it reads badly in the plan output and in recovery instructions.
    // "X:\" is left intact — trimming a drive root would turn it into the
    // drive-relative path "X:".
    std::wstring FullPath(const wchar_t* path)
    {
        wchar_t resolved[MAX_PATH * 4];
        DWORD length = GetFullPathNameW(path, ARRAYSIZE(resolved), resolved, nullptr);
        std::wstring fullPath = (length == 0 || length >= ARRAYSIZE(resolved))
            ? std::wstring(path)
            : std::wstring(resolved);
        while (fullPath.size() > 3 && (fullPath.back() == L'\\' || fullPath.back() == L'/'))
        {
            fullPath.pop_back();
        }

        return fullPath;
    }

    int CmdHarvestDrivers(const wchar_t* directory)
    {
        EnsureElevatedAndEnablePrivileges();
        HarvestDrivers(FullPath(directory));
        return 0;
    }

    // -----------------------------------------------------------------------
    // clone
    // -----------------------------------------------------------------------

    // Strict decimal parse: the ENTIRE token must be digits (no trailing
    // garbage, no hex, no sign) — "3x" or "0x2" must never quietly select a disk.
    // The leading-digit check is what enforces "no sign": wcstoul on its own
    // would accept "+3", "-3" (wrapped to a huge value), and leading whitespace.
    // Trailing whitespace is tolerated because the confirmation line from
    // fgetws keeps its newline.
    bool ParseDiskNumber(const wchar_t* text, int& parsedNumber)
    {
        if (!text || *text < L'0' || *text > L'9') { return false; }
        wchar_t* parseEnd = nullptr;
        unsigned long value = wcstoul(text, &parseEnd, 10);
        if (parseEnd == text || value > 255) { return false; }
        while (*parseEnd == L' ' || *parseEnd == L'\t' || *parseEnd == L'\r' || *parseEnd == L'\n') { ++parseEnd; }
        if (*parseEnd) { return false; }
        parsedNumber = static_cast<int>(value);
        return true;
    }

    void Confirm(const ClonePlan& plan)
    {
        if (plan.opts.force) { return; }
        wprintf(L"This will DESTROY ALL DATA on disk %d (%s, %s).\n",
            plan.opts.target, plan.targetDisk.model.c_str(),
            FormatBytes(plan.targetDisk.size).c_str());

        // Re-state the contents right at the prompt. Typing the target number
        // back cannot detect a wrong disk - it only echoes what was already
        // typed - so recognizing the data is what actually protects the user.
        if (plan.targetContents.empty())
        {
            wprintf(L"Disk %d is empty (no partitions).\n", plan.opts.target);
        }
        else
        {
            wprintf(L"Disk %d currently holds:\n", plan.opts.target);
            for (const auto& description : plan.targetContents)
            {
                wprintf(L"    - %s\n", description.c_str());
            }

            wprintf(L"If you do not recognize this disk, press Ctrl+C now.\n");
        }

        // NTFS labels run to 32 characters; leave room for paste accidents.
        wchar_t line[256] = {};

        // Challenge on a volume LABEL whenever the target has one. Typing the
        // disk number back proves nothing: it is the same token the user just
        // passed on the command line, so a wrong disk confirms itself. A label
        // has to be read off the listing above, and that read is the step where
        // someone notices they are about to erase the wrong drive.
        //
        // This is an attention check, not proof of identity — the label is on
        // screen and can be copied. That is the same trade every "type the name
        // to delete this" prompt makes, and it is still worth having.
        if (!plan.targetLabels.empty())
        {
            wprintf(L"To continue, type the volume label of disk %d exactly as listed above: ",
                plan.opts.target);
            fflush(stdout);
            if (!fgetws(line, ARRAYSIZE(line), stdin))
            {
                throw Error(ExitCode::UserAbort, L"no confirmation input");
            }

            std::wstring typed = line;
            const wchar_t* padding = L" \t\r\n";
            size_t firstReal = typed.find_first_not_of(padding);
            typed = firstReal == std::wstring::npos
                ? L""
                : typed.substr(firstReal, typed.find_last_not_of(padding) - firstReal + 1);

            for (const auto& label : plan.targetLabels)
            {
                // Ordinal case-insensitive: labels are compared the way the
                // filesystem treats them, without locale surprises.
                if (!typed.empty() &&
                    CompareStringOrdinal(typed.c_str(), -1, label.c_str(), -1, TRUE) == CSTR_EQUAL)
                {
                    return;
                }
            }

            throw Error(ExitCode::UserAbort,
                L"confirmation did not match any volume label on disk " +
                std::to_wstring(plan.opts.target) + L"; nothing was written");
        }

        wprintf(L"Disk %d has no volume label to confirm against.\n", plan.opts.target);
        wprintf(L"Type the target disk number to continue: ");
        fflush(stdout);
        if (!fgetws(line, ARRAYSIZE(line), stdin))
        {
            throw Error(ExitCode::UserAbort, L"no confirmation input");
        }

        const wchar_t* inputCursor = line;
        while (*inputCursor == L' ' || *inputCursor == L'\t') { ++inputCursor; }
        int typedNumber = -1;
        if (!ParseDiskNumber(inputCursor, typedNumber) || typedNumber != plan.opts.target)
        {
            throw Error(ExitCode::UserAbort, L"confirmation did not match the target disk number");
        }
    }

    int CmdClone(const CloneOptions& opts)
    {
        EnsureElevatedAndEnablePrivileges();

        auto disks = EnumerateDisks();
        auto volumes = EnumerateVolumes();
        ClonePlan plan = BuildClonePlan(opts, disks, volumes);
        PrintPlan(plan);
        if (opts.dryRun) { return 0; }
        Confirm(plan);

        // The confirmation prompt can sit for minutes and disk numbers get
        // reused; re-verify both disks' identity before anything irreversible.
        RevalidateDiskIdentity(plan.sourceDisk, L"source");
        RevalidateDiskIdentity(plan.targetDisk, L"target");

        // Open the source (read-only) BEFORE touching the target: a missing or
        // failing source must abort while "nothing was written" is still true.
        wil::unique_hfile sourceDisk = OpenPhysicalDisk(plan.sourceDisk.number, GENERIC_READ);

        // --- VSS snapshots, BEFORE target prep --------------------------------
        // Every VSS precondition is checkable without touching the target;
        // taking the snapshot first means a VSS failure aborts with the target
        // intact. All source NTFS volumes are snapshotted — a mounted data
        // disk is just as torn by a live copy as the system disk would be.
        SnapshotSet snapshots;
        {
            std::vector<std::wstring> ntfsVolumes;
            for (const auto& planned : plan.parts)
            {
                if (planned.strategy == CopyStrategy::NtfsBitmap && !planned.srcVolumeGuidPath.empty())
                {
                    ntfsVolumes.push_back(planned.srcVolumeGuidPath);
                }
            }

            bool snapshotSetFailed = false;
            if (!ntfsVolumes.empty())
            {
                try
                {
                    snapshots.Create(ntfsVolumes);
                }
                catch (const Error& vssError)
                {
                    // A LIVE source must be snapshotted: its volumes cannot be
                    // locked out from under the running OS, so there is no
                    // fallback and VSS failing is fatal.
                    if (plan.sourceIsLive) { throw; }

                    // An idle source is a different matter. Nothing is writing
                    // to a foreign disk sitting on a dock, so an exclusive lock
                    // gives exactly the consistency a snapshot would have, and
                    // aborting a job that never needed VSS is pure loss.
                    fwprintf(stderr,
                        L"warning: VSS could not snapshot this source (%s).\n"
                        L"The source is not the running OS, so the copy falls back to exclusive "
                        L"volume locks; every volume must lock or the clone is refused.\n",
                        vssError.Message().c_str());
                    snapshotSetFailed = true;
                }
            }

            // Volumes with no shadow to read from: everything VSS declined
            // individually, or everything at once if the set failed above.
            std::vector<std::wstring> volumesNeedingLock = snapshotSetFailed
                ? ntfsVolumes
                : snapshots.Skipped();

            // vss.h documents that volumes VSS declines fall back to the
            // lock-or-fail live-copy path. Prove that fallback is viable HERE,
            // while nothing has been written: it is only viable if the volume
            // can actually be locked, and for the running OS volume it never
            // can. Without this the failure surfaces mid-copy, after the target
            // has already been wiped, for a condition knowable up front.
            for (const auto& lockVolume : volumesNeedingLock)
            {
                std::wstring pathNoSlash = lockVolume;
                if (!pathNoSlash.empty() && pathNoSlash.back() == L'\\') { pathNoSlash.pop_back(); }
                try
                {
                    // Released immediately; the copy re-locks. A volume could
                    // become busy in between, but a verified lock now is
                    // strictly better than discovering the problem post-wipe.
                    wil::unique_hfile probe = OpenSourceVolumeForCopy(pathNoSlash);
                }
                catch (const Error& lockError)
                {
                    throw Error(ExitCode::SourceConsistencyFailure,
                        L"no VSS snapshot is available for " + lockVolume +
                        L", and it cannot be locked for a consistent copy either - the clone would "
                        L"be torn.\n" + lockError.Message() +
                        L"\nNothing has been written to the target.");
                }
            }
        }

        // Raw-copied partitions with a mounted volume — the ESP on every UEFI
        // clone, plus ReFS and unrecognized filesystems — are read straight off
        // the physical disk. VSS cannot snapshot them (shadow copies need
        // NTFS/ReFS, and the ESP is FAT32), and nothing else in the copy path
        // locks them, so without this they were copied while mounted and
        // writable: exactly the torn-image case the NTFS path refuses.
        //
        // These locks are HELD across the copy rather than probed and released,
        // because unlike the NTFS fallback the copy engine never takes its own.
        // Taking them before the target is touched also means a lock failure
        // aborts with the target intact.
        std::vector<wil::unique_hfile> heldSourceLocks;
        for (const auto& planned : plan.parts)
        {
            if (planned.strategy != CopyStrategy::Raw || planned.srcVolumeGuidPath.empty()) { continue; }

            std::wstring pathNoSlash = planned.srcVolumeGuidPath;
            if (!pathNoSlash.empty() && pathNoSlash.back() == L'\\') { pathNoSlash.pop_back(); }
            try
            {
                heldSourceLocks.push_back(OpenSourceVolumeForCopy(pathNoSlash));
            }
            catch (const Error& lockError)
            {
                throw Error(ExitCode::SourceConsistencyFailure,
                    L"cannot lock the source volume at offset " + FormatBytes(planned.src.offset) +
                    L" (" + planned.srcVolumeGuidPath + L") for a consistent raw copy.\n" +
                    lockError.Message() +
                    L"\nNothing has been written to the target.");
            }
        }

        bool targetModified = false;   // set right before the first destructive IOCTL
        bool copyComplete = false;     // set once the data is written and flushed
        bool offlined = false;
        wil::unique_hfile target;
        std::vector<wil::unique_hfile> lockedVolumes;   // fallback path keeps these alive

        try
        {
            // --- Target prep --------------------------------------------------
            target = OpenPhysicalDisk(plan.targetDisk.number, GENERIC_READ | GENERIC_WRITE);
            try
            {
                SetDiskOffline(target.get(), true);
                offlined = true;
                fwprintf(stderr, L"Target disk %d set offline.\n", plan.targetDisk.number);
            }
            catch (const Error&)
            {
                fwprintf(stderr, L"Target rejects offline (removable?); locking volumes instead.\n");
                for (const auto& volume : VolumesOnDisk(EnumerateVolumes(), plan.targetDisk.number))
                {
                    lockedVolumes.push_back(LockAndDismountVolume(volume.guidPath));
                }
            }

            targetModified = true;
            DeleteDriveLayout(target.get());
            CreateDiskStyle(target.get(), plan.sourceDisk.style, plan.targetGptDiskId,
                plan.targetMbrSignature);
            SetDriveLayout(target.get(), BuildTargetLayoutBuffer(plan));
            UpdateDiskProperties(target.get());
            fwprintf(stderr, L"Partition table written to target.\n");

            if (plan.sourceDisk.style == PARTITION_STYLE_MBR)
            {
                SpliceMbrBootstrap(sourceDisk.get(), target.get(), plan.sourceDisk.logicalSectorSize);
            }

            if (!offlined)
            {
                // The target is still ONLINE: every partition volume that
                // surfaces must be locked before the copy writes filesystem
                // data into it, or mountmgr can mount a half-copied filesystem
                // mid-run (lazy writes would corrupt the clone). Poll until
                // all volumes are locked; an unlockable volume is a hard
                // error, not a warning.
                std::vector<std::wstring> lockedGuidPaths;
                for (int attempt = 0; attempt < 10; ++attempt)
                {
                    Sleep(1000);
                    bool allLocked = true;
                    for (const auto& volume : VolumesOnDisk(EnumerateVolumes(), plan.targetDisk.number))
                    {
                        if (std::find(lockedGuidPaths.begin(), lockedGuidPaths.end(), volume.guidPath) != lockedGuidPaths.end())
                        {
                            continue;
                        }

                        try
                        {
                            lockedVolumes.push_back(LockAndDismountVolume(volume.guidPath));
                            lockedGuidPaths.push_back(volume.guidPath);
                        }
                        catch (const Error&)
                        {
                            allLocked = false;   // retry next round
                        }
                    }

                    if (allLocked && attempt >= 2) { break; }   // two quiet rounds = stable
                }

                for (const auto& volume : VolumesOnDisk(EnumerateVolumes(), plan.targetDisk.number))
                {
                    if (std::find(lockedGuidPaths.begin(), lockedGuidPaths.end(), volume.guidPath) == lockedGuidPaths.end())
                    {
                        throw Error(ExitCode::CopyFailure,
                            L"cannot lock volume " + volume.guidPath +
                            L" on the online target; something is using it - aborting before the copy");
                    }
                }
            }

            // --- Copy loop ----------------------------------------------------
            Progress progress;
            progress.Begin(plan.totalCopyBytes);
            CopyEngine engine(target.get(), plan.sourceDisk.logicalSectorSize, progress);

            for (const auto& planned : plan.parts)
            {
                CheckCancelled();
                if (planned.strategy == CopyStrategy::NtfsBitmap && !planned.srcVolumeGuidPath.empty())
                {
                    std::wstring sourcePath = snapshots.ShadowDevice(planned.srcVolumeGuidPath);
                    if (sourcePath.empty())
                    {
                        // VSS skipped this volume: the live volume will be locked
                        // for the copy or the copy fails (never a torn image).
                        sourcePath = planned.srcVolumeGuidPath;
                        sourcePath.pop_back();   // strip trailing backslash
                    }

                    engine.CopyNtfsBitmap(sourcePath, planned);
                    continue;
                }

                engine.CopyRawFromDisk(sourceDisk.get(), planned);
            }

            if (!FlushFileBuffers(target.get()))
            {
                const DWORD lastError = GetLastError();
                ThrowWin32Error(ExitCode::CopyFailure, L"FlushFileBuffers on target failed", lastError);
            }

            progress.End();
            copyComplete = true;    // everything after this point is epilogue
            heldSourceLocks.clear();   // source volumes return to normal use
            snapshots.Complete();      // best-effort; never throws

            // --- Finalize -----------------------------------------------------
            // Locks must be gone before finalization mounts/writes the clone.
            lockedVolumes.clear();

            if (opts.newIds)
            {
                FinalizeNewIds(plan, target.get(), offlined);
            }
            else
            {
                if (!offlined)
                {
                    // Volumes are unlocked now; retry the offline attribute so
                    // the duplicated identity is not left online next to the
                    // source.
                    try
                    {
                        SetDiskOffline(target.get(), true);
                        offlined = true;
                    }
                    catch (const Error&)
                    {
                        // Reported truthfully by PrintSwapInstructions.
                    }
                }

                PrintSwapInstructions(plan, offlined);
            }

            return 0;
        }
        catch (const Error& e)
        {
            // Annotate every post-confirmation failure with the target's true state.
            std::wstring stateNote;
            if (targetModified)
            {
                // A failure AFTER the copy is not an incomplete clone: the data
                // was written and flushed, and only the epilogue failed.
                // Telling the user to re-clone or reinitialize here would throw
                // away a finished clone that needs one command (the commands are
                // in the message above, and the temp drive letters they
                // reference are deliberately left mounted).
                //
                // Keyed on copyComplete rather than on FinalizeFailure so that a
                // Ctrl+C during finalization is described just as truthfully.
                if (copyComplete)
                {
                    stateNote = L"\nTarget disk " + std::to_wstring(plan.targetDisk.number) +
                        L": the DATA COPY IS COMPLETE - only the finalization step above failed. "
                        L"Do NOT reinitialize the disk or re-run the clone; run the commands above instead.";
                }
                else
                {
                    stateNote = L"\nTarget disk " + std::to_wstring(plan.targetDisk.number) +
                        L": previous contents are DESTROYED and the clone is incomplete; "
                        L"re-run diskclone or reinitialize it in Disk Management.";
                }

                if (offlined)
                {
                    stateNote += L"\nThe target remains OFFLINE (persistent attribute); "
                                 L"online it in Disk Management to reuse it.";
                }
            }
            else
            {
                if (offlined)
                {
                    try
                    {
                        SetDiskOffline(target.get(), false);
                    }
                    catch (const Error&)
                    {
                        stateNote = L"\nNote: the target disk was left OFFLINE; online it in Disk Management.";
                    }
                }

                stateNote += L"\nTarget disk " + std::to_wstring(plan.targetDisk.number) +
                    L" was NOT modified.";
            }

            throw Error(e.Code(), e.Message() + stateNote);
        }
    }
}

int wmain(int argc, wchar_t** argv)
{
    SetConsoleCtrlHandler(CtrlHandler, TRUE);
    try
    {
        if (argc < 2)
        {
            Usage();
            return static_cast<int>(ExitCode::Usage);
        }

        std::wstring verb = argv[1];
        if (verb == L"--version" || verb == L"version")
        {
            wprintf(L"diskclone %s\n", DC_VERSION_STRING);
            return 0;
        }

        if (verb == L"help" || verb == L"--help" || verb == L"-h" || verb == L"-?" || verb == L"/?")
        {
            return CmdHelp();
        }

        if (verb == L"completion")
        {
            return CmdCompletion(argc >= 3 ? argv[2] : L"powershell");
        }

        if (verb == L"harvest-drivers")
        {
            if (argc < 3)
            {
                fwprintf(stderr, L"harvest-drivers needs a target directory\n");
                Usage();
                return static_cast<int>(ExitCode::Usage);
            }

            return CmdHarvestDrivers(argv[2]);
        }

        if (verb == L"list") { return CmdList(); }
        if (verb == L"clone")
        {
            CloneOptions opts;
            for (int i = 2; i < argc; ++i)
            {
                std::wstring arg = argv[i];
                const bool takesValue = arg == L"--source" || arg == L"--target" || arg == L"--drivers";
                if (takesValue && i + 1 >= argc)
                {
                    fwprintf(stderr, L"%s needs a value\n", arg.c_str());
                    Usage();
                    return 1;
                }

                if (arg == L"--source" || arg == L"--target")
                {
                    int& diskNumber = arg == L"--source" ? opts.source : opts.target;
                    if (!ParseDiskNumber(argv[++i], diskNumber))
                    {
                        fwprintf(stderr, L"%s: not a disk number: %s\n", arg.c_str(), argv[i]);
                        Usage();
                        return 1;
                    }
                }
                else if (arg == L"--drivers")
                {
                    opts.driversPath = FullPath(argv[++i]);
                }
                else if (arg == L"--expand") { opts.expand = true; }
                else if (arg == L"--compact") { opts.compact = true; }
                else if (arg == L"--new-ids") { opts.newIds = true; }
                else if (arg == L"--force") { opts.force = true; }
                else if (arg == L"--dry-run") { opts.dryRun = true; }
                else if (arg == L"--strip-oem") { opts.stripOem = true; }
                else
                {
                    fwprintf(stderr, L"unknown option: %s\n", arg.c_str());
                    Usage();
                    return 1;
                }
            }

            if (opts.source < 0 || opts.target < 0)
            {
                Usage();
                return static_cast<int>(ExitCode::Usage);
            }

            // --expand packs trailing partitions against the END of a larger
            // target and grows Windows into the space; --compact packs them
            // down against Windows to fit a smaller one. Same partitions,
            // opposite directions — asking for both is a contradiction, not a
            // preference to resolve silently.
            if (opts.expand && opts.compact)
            {
                fwprintf(stderr,
                    L"--expand and --compact are mutually exclusive: one grows the layout to fill a\n"
                    L"larger target, the other packs it down to fit a smaller one.\n");
                return static_cast<int>(ExitCode::Usage);
            }

            // Both cross-machine options edit the clone's contents, which
            // means mounting it — impossible while it still carries the
            // source's disk identity (see bootfix.h).
            if ((opts.stripOem || !opts.driversPath.empty()) && !opts.newIds)
            {
                fwprintf(stderr,
                    L"%s requires --new-ids: it edits the clone's contents, which means mounting\n"
                    L"the clone, and a clone that keeps the source's disk identity cannot be\n"
                    L"brought online next to the source without Windows rewriting one of them.\n",
                    opts.stripOem ? L"--strip-oem" : L"--drivers");
                return static_cast<int>(ExitCode::Usage);
            }

            return CmdClone(opts);
        }

        Usage();
        return static_cast<int>(ExitCode::Usage);
    }
    catch (const Error& e)
    {
        fwprintf(stderr, L"\nerror: %s\n", e.Message().c_str());
        return static_cast<int>(e.Code());
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "\nfatal: %s\n", e.what());
        return static_cast<int>(ExitCode::CopyFailure);
    }
}
