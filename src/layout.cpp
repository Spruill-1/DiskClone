#include "layout.h"
#include "migrate.h"

#include <winioctl.h>
#include <objbase.h>

#include <algorithm>
#include <cstdio>

namespace DiskClone
{
    namespace
    {
        const DiskInfo* FindDisk(const std::vector<DiskInfo>& disks, int number)
        {
            for (const auto& disk : disks)
            {
                if (disk.number == number) { return &disk; }
            }

            return nullptr;
        }

        [[noreturn]] void Refuse(const std::wstring& why)
        {
            throw Error(ExitCode::SafetyRefusal, why);
        }

        GUID NewGuid()
        {
            GUID guid{};
            // Runs during planning, before anything is written: refusal, not copy failure.
            if (FAILED(CoCreateGuid(&guid)))
            {
                throw Error(ExitCode::SafetyRefusal, L"CoCreateGuid failed");
            }

            return guid;
        }

        // Identify the partition holding the running OS volume, or fall back
        // to the largest NTFS basic-data partition.
        size_t FindWindowsPartition(const DiskInfo& sourceDisk,
                                    const std::vector<PlannedPartition>& parts,
                                    const std::vector<VolumeInfo>& volumes,
                                    bool sourceIsSystemDisk)
        {
            if (sourceIsSystemDisk)
            {
                std::wstring systemVolume = SystemVolumeGuidPath();
                for (const auto& volume : volumes)
                {
                    if (volume.guidPath != systemVolume || volume.diskNumber != sourceDisk.number) { continue; }
                    for (size_t i = 0; i < parts.size(); ++i)
                    {
                        if (parts[i].src.offset == volume.offset) { return i; }
                    }
                }
            }

            // The source is not this machine's OS disk — a foreign disk on a
            // technician's workstation, or a second Windows disk. Probe for an
            // actual Windows installation rather than guessing by size: the
            // partition's volume is mounted, so this is just a file test, and
            // the answer drives both --expand sizing and the bcdboot target.
            size_t probedIndex = SIZE_MAX;
            size_t probeMatches = 0;
            for (size_t i = 0; i < parts.size(); ++i)
            {
                for (const auto& volume : volumes)
                {
                    if (volume.diskNumber != sourceDisk.number || volume.offset != parts[i].src.offset)
                    {
                        continue;
                    }

                    if (GetFileAttributesW((volume.guidPath + L"Windows\\System32\\config\\SYSTEM").c_str())
                        != INVALID_FILE_ATTRIBUTES)
                    {
                        probedIndex = i;
                        ++probeMatches;
                    }
                }
            }

            if (probeMatches == 1) { return probedIndex; }
            if (probeMatches > 1) { return SIZE_MAX; }   // several Windows installs: refuse, do not guess

            // Nothing probeable (unmounted volumes, for instance). Fall back to
            // the NTFS basic-data partition only when there is exactly ONE
            // candidate, so the answer is forced rather than chosen. With two or
            // more, "largest" would silently prefer a big data partition over
            // the real OS partition, so leave it unidentified — --expand and
            // --new-ids refuse on SIZE_MAX, which is the honest outcome.
            size_t onlyCandidate = SIZE_MAX;
            size_t candidateCount = 0;
            for (size_t i = 0; i < parts.size(); ++i)
            {
                const auto& partition = parts[i];
                bool basicData = sourceDisk.style == PARTITION_STYLE_GPT
                    ? IsEqualGUID(partition.src.gptType, kBasicDataType)
                    : (partition.src.mbrType == 0x07);
                if (partition.fs == FsKind::Ntfs && basicData)
                {
                    onlyCandidate = i;
                    ++candidateCount;
                }
            }

            return candidateCount == 1 ? onlyCandidate : SIZE_MAX;
        }

        std::wstring PartitionKindName(const ClonePlan& plan, const PlannedPartition& partition)
        {
            if (plan.sourceDisk.style == PARTITION_STYLE_GPT)
            {
                if (IsEqualGUID(partition.src.gptType, kEspType)) { return L"ESP"; }
                if (IsEqualGUID(partition.src.gptType, kMsrType)) { return L"MSR"; }
                if (IsEqualGUID(partition.src.gptType, kWinReType)) { return L"Recovery"; }
                if (IsEqualGUID(partition.src.gptType, kBasicDataType)) { return L"Data"; }
                return L"Other";
            }

            switch (partition.src.mbrType)
            {
            case 0x07: return L"NTFS";
            case 0x0B:
            case 0x0C: return L"FAT32";
            case 0x27: return L"Recovery";
            default:
            {
                wchar_t label[16];
                swprintf_s(label, L"0x%02X", partition.src.mbrType);
                return label;
            }
            }
        }

        // The target-too-small refusal is the one users are most likely to hit
        // and least able to act on from a bare "X < Y". The number that matters
        // is not the target's size but where the layout's last partition ENDS,
        // and the remedy is either a flag they did not pass or a shrink only
        // they can perform. Do the arithmetic for them and name the partition
        // that is actually binding — guessing wrong here costs a full re-run
        // against a disk that takes an hour to copy.
        [[noreturn]] void RefuseTargetTooSmall(const ClonePlan& plan, uint64_t gptReserve)
        {
            const uint64_t targetSize = plan.targetDisk.size;

            std::wstring message = L"target too small: " + FormatBytes(targetSize) +
                L" available, " + FormatBytes(plan.requiredTargetBytes) + L" required.\n\n";
            message += L"  Partition lengths are copied verbatim, so the planned layout must fit\n"
                       L"  as-is. It currently ends at " + FormatBytes(plan.requiredTargetBytes) +
                L", past the end of the target disk:\n\n";

            // Carry the starting offset as well as the size: without it a
            // partition whose size and end round to the same figure (offset
            // 32 MiB + 1.0 GiB prints as "1.0 GiB" for both) reads as a bug in
            // the tool rather than as the display rounding it is.
            message += L"    #    Kind       Starts at       Size            Ends at\n";
            for (size_t i = 0; i < plan.parts.size(); ++i)
            {
                const auto& planned = plan.parts[i];
                wchar_t row[240];
                swprintf_s(row, L"    %-4zu %-10s %-15s %-15s %-15s%s\n",
                    i + 1,
                    PartitionKindName(plan, planned).c_str(),
                    FormatBytes(planned.targetOffset).c_str(),
                    FormatBytes(planned.targetLength).c_str(),
                    FormatBytes(planned.targetOffset + planned.targetLength).c_str(),
                    planned.isWindowsPartition ? L"  <- Windows" : L"");
                message += row;
            }

            message += L"\n";

            size_t windowsIndex = SIZE_MAX;
            for (size_t i = 0; i < plan.parts.size(); ++i)
            {
                if (plan.parts[i].isWindowsPartition) { windowsIndex = i; break; }
            }

            if (windowsIndex == SIZE_MAX)
            {
                message += L"  No Windows partition could be identified, so --compact cannot run:\n"
                           L"  it uses that partition as the anchor deciding what may move.\n"
                           L"  Use a target of at least " + FormatBytes(plan.requiredTargetBytes) + L".";
                Refuse(message);
            }

            // Replay --compact's packing to report what it would buy, whether or
            // not it was requested. Kept in step with the real loop in
            // BuildClonePlan by construction: same anchor, same alignment.
            const auto& windows = plan.parts[windowsIndex];
            const uint64_t windowsStart = windows.src.offset;
            const uint64_t windowsEndPacked = AlignUp(windowsStart + windows.targetLength, kMiB);
            uint64_t packedCursor = windowsEndPacked;
            for (const auto& planned : plan.parts)
            {
                if (planned.src.offset <= windowsStart || planned.isWindowsPartition) { continue; }
                packedCursor = std::min(planned.src.offset, AlignUp(packedCursor, kMiB)) + planned.targetLength;
            }

            const uint64_t packedRequired = packedCursor + gptReserve;
            const uint64_t trailingFootprint = packedCursor - windowsEndPacked;
            const uint64_t reclaimable = plan.requiredTargetBytes > packedRequired
                ? plan.requiredTargetBytes - packedRequired
                : 0;

            if (!plan.opts.compact && reclaimable > 0)
            {
                message += L"  " + FormatBytes(reclaimable) +
                    L" of that is unallocated space sitting between partitions.\n";
                if (targetSize >= packedRequired)
                {
                    message += L"  --compact closes those gaps by packing the partitions after the Windows\n"
                               L"  partition down against it, bringing the requirement to " +
                        FormatBytes(packedRequired) + L",\n"
                        L"  which fits. Re-run with --compact.";
                    Refuse(message);
                }

                message += L"  --compact would close them, bringing the requirement to " +
                    FormatBytes(packedRequired) + L", which still\n  does not fit.\n\n";
            }

            // Every byte reclaimable by moving partitions has been reclaimed. What
            // remains is the Windows partition's own length, and only a filesystem
            // shrink on the SOURCE can change that — which diskclone will not do,
            // because it never writes to the source disk.
            const uint64_t overhead = windowsStart + trailingFootprint + gptReserve;
            const uint64_t alignedLimit = targetSize > overhead
                ? AlignDown(targetSize - trailingFootprint - gptReserve, kMiB)
                : 0;
            if (alignedLimit <= windowsStart)
            {
                message += L"  Even a zero-length Windows partition would not fit: the partitions\n"
                           L"  around it already account for " + FormatBytes(overhead) +
                    L". Use a larger target.";
                Refuse(message);
            }

            const uint64_t maxWindows = alignedLimit - windowsStart;
            const uint64_t shrinkBy = windows.targetLength > maxWindows
                ? windows.targetLength - maxWindows
                : 0;

            message += L"  The Windows partition (" + FormatBytes(windows.targetLength) +
                L") is what does not fit. Only a filesystem\n"
                L"  shrink on the SOURCE can change that, and diskclone never writes to the\n"
                L"  source disk - so that step is yours:\n\n"
                L"    1. Disk Management -> right-click the Windows volume -> Shrink Volume\n"
                L"       (or: diskpart -> select volume <letter> -> shrink desired=" +
                std::to_wstring(AlignUp(shrinkBy, kMiB) / kMiB) + L")\n"
                L"    2. Shrink by at least " + FormatBytes(shrinkBy) + L", leaving " +
                FormatBytes(maxWindows) + L" or less\n"
                L"    3. Re-run this command with --compact\n\n";

            // "Shrink by 931 GiB" is only actionable if NTFS will actually go
            // that far, and free space is a poor predictor: what binds is the
            // HIGHEST ALLOCATED CLUSTER, because NTFS will not relocate an
            // immovable file to get below it. Reading that from the volume
            // bitmap turns "Windows only offered me 600 GiB and I don't know
            // why" into a number and a command that names the file in the way.
            std::optional<VolumeAllocationTail> tail;
            if (!windows.srcVolumeGuidPath.empty())
            {
                tail = QueryVolumeAllocationTail(windows.srcVolumeGuidPath);
            }

            if (tail.has_value())
            {
                if (tail->allocationCeilingBytes > maxWindows)
                {
                    // Do NOT present this as a verdict. The highest allocated
                    // cluster is where allocation ENDS, not where movement
                    // stops: NTFS relocates ordinary files during a shrink as a
                    // matter of course, and only immovable ones pin it. Saying
                    // "the shrink will not reach it" talks users out of shrinks
                    // that would have worked - observed in practice, where the
                    // cluster at the top of a 1.8 TiB volume turned out to be a
                    // VS Code extension bundle. Report the number, then hand
                    // over the command that settles which case this is.
                    wchar_t lcnHex[32];
                    swprintf_s(lcnHex, L"0x%llx", static_cast<unsigned long long>(tail->highestAllocatedLcn));

                    // fsutil names a volume by drive letter or by device path.
                    // The trailing-backslash GUID form that the volume APIs hand
                    // back is the one spelling it rejects outright ("A local NTFS
                    // volume is required"), so never paste guidPath in verbatim.
                    std::wstring fsutilVolume = windows.srcVolumeLetter;
                    if (fsutilVolume.empty())
                    {
                        fsutilVolume = windows.srcVolumeGuidPath;
                        if (!fsutilVolume.empty() && fsutilVolume.back() == L'\\') { fsutilVolume.pop_back(); }
                    }

                    message += L"  Allocation ceiling: the highest allocated cluster sits at " +
                        FormatBytes(tail->allocationCeilingBytes) + L", above the\n"
                        L"  " + FormatBytes(maxWindows) + L" you need. Shrinking past it means relocating what is up\n"
                        L"  there, and whether that works depends entirely on WHAT is up there - NTFS\n"
                        L"  moves ordinary files as a matter of course, and immovable ones not at all.\n"
                        L"  Settle which case this is (elevated):\n"
                        L"    fsutil volume querycluster " + fsutilVolume + L" " + lcnHex + L"\n"
                        L"      an ordinary file  -> the shrink can move it; expect to repeat the\n"
                        L"                           shrink a few times, and 'defrag " +
                        (windows.srcVolumeLetter.empty() ? std::wstring(L"<drive>") : windows.srcVolumeLetter) +
                        L" /X' helps\n"
                        L"      pagefile/hiberfil -> a real floor; clear it as below, then reboot\n"
                        L"      $Mft / $LogFile / anything under \\$Extend -> NTFS metadata, immovable;\n"
                        L"                           chkdsk and a defrag pass are the only levers";
                }
                else
                {
                    message += L"  Allocation ceiling: nothing is allocated above " +
                        FormatBytes(tail->allocationCeilingBytes) + L", which is already below\n"
                        L"  the " + FormatBytes(maxWindows) + L" you need - so the shrink has nothing to relocate and\n"
                        L"  should succeed outright.";
                }
            }
            else
            {
                message += L"  Windows may decline to shrink that far when immovable files sit high\n"
                           L"  in the volume.";
            }

            // Naming the immovable files WITH THEIR SIZES is the difference
            // between advice and instructions: these are the files that put the
            // shrink floor where it is, a user cannot see them in Explorer, and
            // "you have 1.4 TiB free" gives no hint that 52 GiB of it is
            // unreclaimable until two settings change and the machine reboots.
            std::vector<ImmovableFile> immovable;
            if (!windows.srcVolumeGuidPath.empty())
            {
                immovable = QueryImmovableFiles(windows.srcVolumeGuidPath);
            }

            if (!immovable.empty())
            {
                uint64_t immovableTotal = 0;
                message += L"\n\n  Immovable files on that volume - NTFS will not relocate these, so a\n"
                           L"  shrink stops at the highest one no matter how much free space there is:\n";
                for (const auto& file : immovable)
                {
                    wchar_t row[128];
                    swprintf_s(row, L"    %-16s %s\n", file.name, FormatBytes(file.bytes).c_str());
                    message += row;
                    immovableTotal += file.bytes;
                }

                message += L"    " + std::wstring(16, L'-') + L"\n";
                wchar_t totalRow[128];
                swprintf_s(totalRow, L"    %-16s %s\n\n", L"total", FormatBytes(immovableTotal).c_str());
                message += totalRow;

                message += L"  Removing them before the shrink is the single highest-leverage step:\n"
                           L"    powercfg /h off\n"
                           L"        removes hiberfil.sys (also turns off Fast Startup)\n"
                           L"    sysdm.cpl -> Advanced -> Performance: Settings -> Advanced ->\n"
                           L"    Virtual Memory: Change -> uncheck automatic -> No paging file -> Set\n"
                           L"        removes pagefile.sys and swapfile.sys\n"
                           L"  REBOOT after both, then shrink. Restore both once the clone is made.\n"
                           L"  Shadow-copy storage (System Protection) is the third usual culprit:\n"
                           L"    vssadmin list shadowstorage";
            }

            Refuse(message);
        }
    }

    ClonePlan BuildClonePlan(const CloneOptions& opts,
                             const std::vector<DiskInfo>& disks,
                             const std::vector<VolumeInfo>& volumes)
    {
        const DiskInfo* sourceDisk = FindDisk(disks, opts.source);
        const DiskInfo* targetDisk = FindDisk(disks, opts.target);
        if (!sourceDisk) { Refuse(L"source disk " + std::to_wstring(opts.source) + L" not found"); }
        if (!targetDisk) { Refuse(L"target disk " + std::to_wstring(opts.target) + L" not found"); }
        if (opts.source == opts.target) { Refuse(L"source and target are the same disk"); }
        if (targetDisk->isSystemDisk) { Refuse(L"target disk hosts the running operating system"); }
        if (targetDisk->isBootDisk) { Refuse(L"target disk hosts the system partition (boot files) in use by this machine"); }
        if (targetDisk->hasPagefile) { Refuse(L"target disk hosts an active pagefile"); }
        if (!sourceDisk->layoutKnown) { Refuse(L"cannot read the source disk's partition table (I/O error); refusing to guess"); }
        if (!targetDisk->layoutKnown)
        {
            Refuse(L"cannot read the target disk's partition table (I/O error); refusing to treat it as empty - the dynamic-disk check needs it");
        }

        if (IsDynamicOrStorageSpaces(*sourceDisk)) { Refuse(L"source is a dynamic disk or Storage Spaces member (unsupported)"); }
        if (IsDynamicOrStorageSpaces(*targetDisk)) { Refuse(L"target is a dynamic disk or Storage Spaces member (unsupported)"); }
        if (sourceDisk->logicalSectorSize != targetDisk->logicalSectorSize)
        {
            Refuse(L"logical sector sizes differ (source " + std::to_wstring(sourceDisk->logicalSectorSize) +
                L", target " + std::to_wstring(targetDisk->logicalSectorSize) +
                L") - cloning across 512e/4Kn is unsupported");
        }

        if (sourceDisk->style != PARTITION_STYLE_GPT && sourceDisk->style != PARTITION_STYLE_MBR)
        {
            Refuse(L"source disk has no recognized partition table (RAW)");
        }

        if (sourceDisk->partitions.empty()) { Refuse(L"source disk has no partitions"); }

        if (sourceDisk->style == PARTITION_STYLE_MBR)
        {
            for (const auto& partition : sourceDisk->partitions)
            {
                if (partition.mbrType == 0x05 || partition.mbrType == 0x0F)
                {
                    Refuse(L"source has MBR extended/logical partitions (unsupported in v1)");
                }
            }
        }

        // Validate the harvested driver set before any destructive work, so a
        // mistyped --drivers path costs nothing.
        size_t driverInfCount = 0;
        DriverExport driverExport;
        if (!opts.driversPath.empty())
        {
            // Require the harvest marker, not merely "a directory containing a
            // .inf" — that weaker test passes for almost any Windows volume, so
            // --drivers D:\ would send DISM recursing over the whole disk.
            if (!ReadDriverExportMarker(opts.driversPath, driverExport))
            {
                Refuse(L"--drivers: " + opts.driversPath +
                    L" is not a diskclone driver export (no diskclone-harvest.txt). "
                    L"Create one ON THE DESTINATION MACHINE with: diskclone harvest-drivers <dir>");
            }

            driverInfCount = CountDriverInfs(opts.driversPath);
            if (driverInfCount == 0)
            {
                Refuse(L"--drivers: no .inf files found under " + opts.driversPath +
                    L" - point it at a directory produced by 'diskclone harvest-drivers'");
            }
        }

        ClonePlan plan;
        plan.opts = opts;
        plan.sourceDisk = *sourceDisk;
        plan.targetDisk = *targetDisk;
        plan.sourceIsLive = sourceDisk->isSystemDisk;
        plan.driverInfCount = driverInfCount;
        if (!opts.driversPath.empty())
        {
            plan.driverSourceMachine = driverExport.model.empty()
                ? driverExport.machine
                : driverExport.model + L" (" + driverExport.machine + L")";
            if (plan.driverSourceMachine.empty()) { plan.driverSourceMachine = L"(not recorded)"; }
        }

        // Describe the target in terms its owner recognizes. The safety gauntlet
        // above only rejects disks this machine is USING; an external backup
        // drive holding the only copy of something passes every check, so the
        // last defense is showing the user what is on it before they confirm.
        for (const auto& partition : targetDisk->partitions)
        {
            std::wstring description = FormatBytes(partition.length);
            for (const auto& volume : volumes)
            {
                if (volume.diskNumber != targetDisk->number || volume.offset != partition.offset) { continue; }
                if (!volume.letters.empty()) { description += L"  " + volume.letters; }
                if (!volume.label.empty())
                {
                    description += L"  \"" + volume.label + L"\"";
                    plan.targetLabels.push_back(volume.label);
                }
            }

            plan.targetContents.push_back(description);
        }

        // Sniff filesystems through a read handle on the source disk. BitLocker
        // (on OR suspended) is refused here: volsnap sits above fvevol, so a
        // shadow-copy read returns plaintext, and copying plaintext under FVE
        // metadata would produce an incoherent clone.
        wil::unique_hfile sourceDiskHandle = OpenPhysicalDisk(sourceDisk->number, GENERIC_READ);
        for (const auto& partition : sourceDisk->partitions)
        {
            PlannedPartition planned;
            planned.src = partition;
            planned.targetOffset = partition.offset;
            planned.targetLength = partition.length;

            bool isMsr = sourceDisk->style == PARTITION_STYLE_GPT && IsEqualGUID(partition.gptType, kMsrType);
            planned.fs = isMsr
                ? FsKind::Unknown
                : SniffFilesystem(sourceDiskHandle.get(), partition.offset, sourceDisk->logicalSectorSize);
            if (planned.fs == FsKind::BitLocker)
            {
                Refuse(L"partition at offset " + FormatBytes(partition.offset) +
                    L" is BitLocker-protected (on or suspended). Fully decrypt first: manage-bde -off <letter>:");
            }

            planned.strategy = planned.fs == FsKind::Ntfs ? CopyStrategy::NtfsBitmap : CopyStrategy::Raw;

            for (const auto& volume : volumes)
            {
                if (volume.diskNumber == sourceDisk->number && volume.offset == partition.offset)
                {
                    planned.srcVolumeGuidPath = volume.guidPath;

                    // Keep a plain drive letter when there is one, for commands
                    // printed for the user to run. VolumeInfo::letters is a
                    // display string that may hold several mounts space-separated
                    // (including folder mount points), so take it from the raw
                    // mount paths and only when it is a bare "X:\".
                    for (const auto& mountPath : volume.mountPaths)
                    {
                        if (mountPath.size() == 3 && mountPath[1] == L':' && mountPath[2] == L'\\')
                        {
                            planned.srcVolumeLetter = mountPath.substr(0, 2);
                            break;
                        }
                    }
                }
            }

            plan.parts.push_back(std::move(planned));
        }

        // Does this disk boot anything? An ESP (GPT) or an active partition
        // (MBR) is what makes the difference between cloning a system disk and
        // cloning a data disk, and the two need different epilogues.
        for (const auto& planned : plan.parts)
        {
            plan.sourceIsBootable = plan.sourceIsBootable ||
                (sourceDisk->style == PARTITION_STYLE_GPT
                    ? IsEqualGUID(planned.src.gptType, kEspType) != FALSE
                    : planned.src.mbrActive);
        }

        uint64_t gptReserve = sourceDisk->style == PARTITION_STYLE_GPT ? kMiB : 0;

        // Identify the Windows partition ONCE, here — --expand sizing, --compact
        // packing and the --new-ids finalizer (bcdboot target) must agree on the
        // same partition. This runs BEFORE the target-size check because
        // --compact rewrites the layout that check measures.
        {
            size_t windowsIndex = FindWindowsPartition(*sourceDisk, plan.parts, volumes, sourceDisk->isSystemDisk);
            if (windowsIndex != SIZE_MAX)
            {
                plan.parts[windowsIndex].isWindowsPartition = true;
            }
            else if (opts.expand)
            {
                Refuse(L"--expand: cannot identify the Windows partition (no NTFS basic-data partition); retry without --expand");
            }
            else if (opts.compact)
            {
                Refuse(L"--compact: cannot identify the Windows partition (no NTFS basic-data partition); "
                    L"it is the anchor that decides which partitions may move");
            }
            else if (opts.newIds)
            {
                Refuse(L"--new-ids: cannot identify the Windows partition (no NTFS basic-data partition) for bcdboot");
            }
        }

        // --compact: pack the partitions that follow the Windows partition down
        // against it, closing unallocated gaps so an otherwise oversized layout
        // fits a smaller target. The mirror of --expand — same anchor (nothing
        // at or before the Windows partition moves, because the ESP and any
        // platform/firmware partitions ahead of it are referenced by absolute
        // location), opposite direction.
        //
        // No partition changes LENGTH here. The copy engine writes every extent
        // at a volume-relative offset, so a partition that kept its length
        // carries a byte-identical filesystem no matter where it lands. That is
        // what makes this purely mechanical: only the partition table moves, and
        // no filesystem is inspected, trusted, or modified.
        if (opts.compact)
        {
            size_t windowsIndex = 0;
            while (windowsIndex < plan.parts.size() && !plan.parts[windowsIndex].isWindowsPartition)
            {
                ++windowsIndex;
            }

            const auto& windowsPartition = plan.parts[windowsIndex];
            uint64_t windowsStart = windowsPartition.src.offset;
            uint64_t cursor = AlignUp(windowsStart + windowsPartition.src.length, kMiB);
            for (auto& planned : plan.parts)
            {
                if (planned.src.offset <= windowsStart || planned.isWindowsPartition) { continue; }

                // Packing only ever moves a partition DOWN. A source whose table
                // is already tighter than the cursor would mean overlapping
                // partitions upstream; leave those alone rather than shuffle a
                // layout we do not understand.
                uint64_t packedStart = std::min(planned.src.offset, AlignUp(cursor, kMiB));
                planned.targetOffset = packedStart;
                cursor = packedStart + planned.targetLength;
            }
        }

        // Required size: end of the last partition AS PLANNED (--compact may have
        // moved it down) + GPT reserve.
        uint64_t lastPartitionEnd = 0;
        for (const auto& planned : plan.parts)
        {
            lastPartitionEnd = std::max(lastPartitionEnd, planned.targetOffset + planned.targetLength);
        }

        plan.requiredTargetBytes = lastPartitionEnd + gptReserve;
        if (targetDisk->size < plan.requiredTargetBytes)
        {
            RefuseTargetTooSmall(plan, gptReserve);
        }

        // --expand: relocate trailing partitions to disk end, grow Windows partition.
        if (opts.expand)
        {
            size_t windowsIndex = 0;
            while (windowsIndex < plan.parts.size() && !plan.parts[windowsIndex].isWindowsPartition)
            {
                ++windowsIndex;
            }

            uint64_t usableEnd = AlignDown(targetDisk->size - gptReserve, kMiB);
            if (sourceDisk->style == PARTITION_STYLE_MBR)
            {
                constexpr uint64_t k2TiB = 2ull * 1024 * 1024 * 1024 * 1024;
                if (usableEnd > k2TiB)
                {
                    fwprintf(stderr, L"warning: MBR addressing caps usable space at 2 TiB; capping expansion\n");
                    usableEnd = k2TiB;
                }
            }

            // Trailing partitions (start after the Windows partition start):
            // pack at the disk end in reverse order. AlignDown keeps every
            // start MiB-aligned and non-overlapping even for partitions whose
            // sizes are not MiB multiples.
            uint64_t cursor = usableEnd;
            uint64_t windowsStart = plan.parts[windowsIndex].src.offset;
            for (size_t i = plan.parts.size(); i-- > 0;)
            {
                auto& planned = plan.parts[i];
                if (planned.src.offset <= windowsStart || planned.isWindowsPartition) { continue; }
                uint64_t relocatedStart = AlignDown(cursor - planned.src.length, kMiB);
                planned.targetOffset = relocatedStart;
                planned.targetLength = planned.src.length;
                cursor = relocatedStart;
            }

            auto& windowsPartition = plan.parts[windowsIndex];
            if (cursor < windowsPartition.src.offset + windowsPartition.src.length)
            {
                Refuse(L"--expand produced a smaller Windows partition; target layout does not fit");
            }

            windowsPartition.targetLength = cursor - windowsPartition.src.offset;
        }

        // Copy-volume upper bound for progress totals.
        for (const auto& planned : plan.parts)
        {
            plan.totalCopyBytes += planned.src.length;
        }

        // Identity: default mode preserves everything (true clone, swap-and-boot);
        // --new-ids regenerates the disk identity AND the partition unique GUIDs
        // (type GUIDs, attributes, and names are preserved) so the clone can
        // coexist online next to the source.
        if (opts.newIds)
        {
            plan.targetGptDiskId = NewGuid();
            uint32_t signature = static_cast<uint32_t>(GetTickCount64() ^ (GetCurrentProcessId() << 16));
            plan.targetMbrSignature = signature ? signature : 0x1234ABCD;
            for (auto& planned : plan.parts)
            {
                planned.src.gptId = NewGuid();
            }
        }
        else
        {
            plan.targetGptDiskId = sourceDisk->gptDiskId;
            plan.targetMbrSignature = sourceDisk->mbrSignature;
        }

        return plan;
    }

    std::vector<uint8_t> BuildTargetLayoutBuffer(const ClonePlan& plan)
    {
        size_t partitionCount = plan.parts.size();

        // MBR layouts must carry entries in multiples of 4 (the primary
        // table's slots), with unused slots present as PARTITION_ENTRY_UNUSED —
        // IOCTL_DISK_SET_DRIVE_LAYOUT_EX rejects other counts.
        size_t emittedCount = plan.sourceDisk.style == PARTITION_STYLE_MBR
            ? ((partitionCount + 3) / 4) * 4
            : partitionCount;
        size_t bufferBytes = offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) +
                             emittedCount * sizeof(PARTITION_INFORMATION_EX);
        std::vector<uint8_t> layoutBuffer(bufferBytes, 0);
        auto* layout = reinterpret_cast<DRIVE_LAYOUT_INFORMATION_EX*>(layoutBuffer.data());
        layout->PartitionCount = static_cast<DWORD>(emittedCount);

        if (plan.sourceDisk.style == PARTITION_STYLE_GPT)
        {
            layout->PartitionStyle = PARTITION_STYLE_GPT;
            layout->Gpt.DiskId = plan.targetGptDiskId;
            layout->Gpt.StartingUsableOffset.QuadPart = 0;   // let the driver compute
            layout->Gpt.UsableLength.QuadPart = 0;
            layout->Gpt.MaxPartitionCount = 128;
        }
        else
        {
            layout->PartitionStyle = PARTITION_STYLE_MBR;
            layout->Mbr.Signature = plan.targetMbrSignature;
        }

        for (size_t i = 0; i < partitionCount; ++i)
        {
            const auto& planned = plan.parts[i];
            PARTITION_INFORMATION_EX& entry = layout->PartitionEntry[i];
            entry.StartingOffset.QuadPart = static_cast<LONGLONG>(planned.targetOffset);
            entry.PartitionLength.QuadPart = static_cast<LONGLONG>(planned.targetLength);
            entry.PartitionNumber = static_cast<DWORD>(i + 1);
            entry.RewritePartition = TRUE;
            if (plan.sourceDisk.style == PARTITION_STYLE_GPT)
            {
                entry.PartitionStyle = PARTITION_STYLE_GPT;
                entry.Gpt.PartitionType = planned.src.gptType;
                entry.Gpt.PartitionId = planned.src.gptId;
                entry.Gpt.Attributes = planned.src.gptAttributes;
                wcsncpy_s(entry.Gpt.Name, planned.src.gptName.c_str(), _TRUNCATE);
            }
            else
            {
                entry.PartitionStyle = PARTITION_STYLE_MBR;
                entry.Mbr.PartitionType = planned.src.mbrType;
                entry.Mbr.BootIndicator = planned.src.mbrActive ? TRUE : FALSE;
                entry.Mbr.RecognizedPartition = TRUE;
                entry.Mbr.HiddenSectors = static_cast<DWORD>(planned.targetOffset / plan.sourceDisk.logicalSectorSize);
            }
        }

        // Pad MBR layouts to the emitted count with explicit unused entries.
        for (size_t i = partitionCount; i < emittedCount; ++i)
        {
            PARTITION_INFORMATION_EX& entry = layout->PartitionEntry[i];
            entry.PartitionStyle = PARTITION_STYLE_MBR;
            entry.PartitionNumber = static_cast<DWORD>(i + 1);
            entry.RewritePartition = TRUE;
            entry.Mbr.PartitionType = PARTITION_ENTRY_UNUSED;
        }

        return layoutBuffer;
    }

    bool IsRecoveryPartition(const ClonePlan& plan, const PlannedPartition& partition)
    {
        return plan.sourceDisk.style == PARTITION_STYLE_GPT
            ? IsEqualGUID(partition.src.gptType, kWinReType)
            : partition.src.mbrType == 0x27;
    }

    // ReAgent.xml locates WinRE by disk identity plus a raw byte offset, e.g.
    //
    //   <WinreLocation path="\Recovery\WindowsRE" id="0"
    //                  offset="1998238777344" guid="{b0623cce-...}"/>
    //
    // where guid is the GPT DISK GUID (not the partition's). The clone gets a
    // byte-for-byte copy of that file, so it goes stale when --new-ids
    // restamps the identity, or when --expand or --compact relocates the
    // recovery partition. WinRE inside the Windows partition survives both
    // relocation modes (that partition never moves — it is --compact's anchor,
    // and --expand grows it in place) but not --new-ids.
    bool RecoveryRegistrationInvalidated(const ClonePlan& plan)
    {
        if (plan.opts.newIds) { return true; }
        for (const auto& planned : plan.parts)
        {
            if (planned.targetOffset != planned.src.offset && IsRecoveryPartition(plan, planned))
            {
                return true;
            }
        }

        return false;
    }

    void PrintPlan(const ClonePlan& plan)
    {
        std::wstring flags;
        if (plan.opts.expand) { flags += L"  [--expand]"; }
        if (plan.opts.compact) { flags += L"  [--compact]"; }
        if (plan.opts.newIds) { flags += L"  [--new-ids]"; }
        if (plan.opts.stripOem) { flags += L"  [--strip-oem]"; }
        if (!plan.opts.driversPath.empty()) { flags += L"  [--drivers]"; }
        wprintf(L"\nClone plan: disk %d -> disk %d%s\n",
            plan.opts.source, plan.opts.target, flags.c_str());
        wprintf(L"  Source: %s, %s, %s%s\n",
            plan.sourceDisk.model.c_str(), FormatBytes(plan.sourceDisk.size).c_str(),
            plan.sourceDisk.style == PARTITION_STYLE_GPT ? L"GPT" : L"MBR",
            plan.sourceIsLive ? L" (RUNNING SYSTEM - VSS snapshot will be used)" : L"");
        wprintf(L"  Target: %s, %s  ** ALL DATA WILL BE DESTROYED **\n",
            plan.targetDisk.model.c_str(), FormatBytes(plan.targetDisk.size).c_str());
        if (plan.targetContents.empty())
        {
            wprintf(L"          currently empty (no partitions)\n");
        }
        else
        {
            wprintf(L"          currently holds %zu partition(s), ALL of which will be lost:\n",
                plan.targetContents.size());
            for (const auto& description : plan.targetContents)
            {
                wprintf(L"            - %s\n", description.c_str());
            }
        }
        wprintf(L"  Identity: %s\n",
            plan.opts.newIds ? L"new disk/partition IDs + bcdboot repair"
                             : L"preserved (swap disks before first boot from clone)");
        if (plan.opts.stripOem)
        {
            wprintf(L"  OEM reset payload: Recovery\\Customizations, Recovery\\OEM and\n"
                    L"                     Recovery\\AutoApply renamed aside on the clone (reversible),\n"
                    L"                     so 'Reset this PC' there yields clean Windows.\n");
        }

        if (!plan.opts.driversPath.empty())
        {
            wprintf(L"  Drivers: staging %zu driver package(s) from %s\n",
                plan.driverInfCount, plan.opts.driversPath.c_str());
            wprintf(L"           harvested from: %s\n", plan.driverSourceMachine.c_str());
            wprintf(L"           ^ this must be the machine the CLONE will run in, not this one.\n");
        }

        wprintf(L"\n");
        wprintf(L"  %-4s %-9s %-13s %-13s %-13s %-13s %-7s %s\n",
            L"#", L"Kind", L"Src offset", L"Src size", L"Tgt offset", L"Tgt size", L"FS", L"Copy");
        for (size_t i = 0; i < plan.parts.size(); ++i)
        {
            const auto& planned = plan.parts[i];
            wprintf(L"  %-4zu %-9s %-13s %-13s %-13s %-13s %-7s %s%s\n",
                i + 1, PartitionKindName(plan, planned).c_str(),
                FormatBytes(planned.src.offset).c_str(), FormatBytes(planned.src.length).c_str(),
                FormatBytes(planned.targetOffset).c_str(), FormatBytes(planned.targetLength).c_str(),
                FsKindName(planned.fs),
                planned.strategy == CopyStrategy::NtfsBitmap ? L"used clusters" : L"raw",
                !planned.isWindowsPartition ? L""
                    : plan.opts.expand ? L" (Windows, expanded)"
                    : plan.opts.compact ? L" (Windows, anchor)" : L" (Windows)");
        }

        wprintf(L"\n");

        // MBR records a basic volume in HKLM\SYSTEM\MountedDevices as
        // {disk signature + partition starting byte offset}. --expand and
        // --compact both preserve the signature but change the offset of
        // anything they relocate, so the clone's copied map no longer matches
        // and mountmgr assigns a fresh letter at first boot. GPT is immune (letters follow the partition
        // GUID, which is preserved), and --new-ids clears the map deliberately —
        // so this only bites MBR in the default identity mode, where the clone
        // cannot be mounted to repair it. All that is left is to say so.
        if (plan.sourceDisk.style == PARTITION_STYLE_MBR && !plan.opts.newIds)
        {
            for (const auto& planned : plan.parts)
            {
                if (planned.targetOffset == planned.src.offset || IsRecoveryPartition(plan, planned))
                {
                    continue;
                }

                wprintf(L"  Drive letters: an MBR data partition is being relocated, and MBR records\n"
                        L"                 drive letters by partition offset. On the clone it may come\n"
                        L"                 back under a DIFFERENT letter, breaking anything that hard-\n"
                        L"                 codes its path. Reassign it in Disk Management after the\n"
                        L"                 first boot, or use --new-ids (which resets that map).\n\n");
                break;
            }
        }

        if (RecoveryRegistrationInvalidated(plan))
        {
            if (plan.opts.newIds)
            {
                wprintf(L"  Recovery: the clone's WinRE registration will be re-pointed automatically\n"
                        L"            (reagentc /setreimage).\n\n");
            }
            else
            {
                wprintf(L"  Recovery: the recovery partition moves, so the clone's WinRE registration\n"
                        L"            (which pins WinRE by disk ID + byte offset) will be stale.\n"
                        L"            'Reset this PC' and Advanced Startup will not find the recovery\n"
                        L"            environment until you run, after the first boot from the clone:\n"
                        L"              reagentc /disable\n"
                        L"              reagentc /enable\n\n");
            }
        }
    }
}
