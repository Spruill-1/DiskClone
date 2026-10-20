#include "bootfix.h"
#include "migrate.h"
#include "volumes.h"

#include <winioctl.h>

#include <algorithm>
#include <initializer_list>

namespace DiskClone
{
    void SpliceMbrBootstrap(HANDLE sourceDisk, HANDLE targetDisk, uint32_t sectorSize)
    {
        auto sourceSector = AllocateAlignedBuffer(std::max<uint32_t>(sectorSize, 4096));
        auto targetSector = AllocateAlignedBuffer(std::max<uint32_t>(sectorSize, 4096));
        OVERLAPPED overlappedSource{};
        DWORD bytesTransferred = 0;
        if (!ReadFile(sourceDisk, sourceSector.get(), sectorSize, &bytesTransferred, &overlappedSource) ||
            bytesTransferred != sectorSize)
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::CopyFailure, L"failed to read source MBR", lastError);
        }

        OVERLAPPED overlappedTarget{};
        if (!ReadFile(targetDisk, targetSector.get(), sectorSize, &bytesTransferred, &overlappedTarget) ||
            bytesTransferred != sectorSize)
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::CopyFailure, L"failed to read target MBR", lastError);
        }

        memcpy(targetSector.get(), sourceSector.get(), 440);        // bootstrap only; keep sig+table+55AA
        OVERLAPPED overlappedWrite{};
        if (!WriteFile(targetDisk, targetSector.get(), sectorSize, &bytesTransferred, &overlappedWrite) ||
            bytesTransferred != sectorSize)
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::CopyFailure, L"failed to write target MBR", lastError);
        }
    }

    // -----------------------------------------------------------------------
    // --new-ids finalization
    // -----------------------------------------------------------------------

    namespace
    {
        [[noreturn]] void FinalizeFail(const std::wstring& why, const std::wstring& recovery)
        {
            throw Error(ExitCode::FinalizeFailure,
                why + L"\nThe data copy itself succeeded. Finish manually:\n" + recovery);
        }

        // Waits for the volume backing (diskNumber, partitionOffset) to appear.
        std::wstring WaitForVolume(int diskNumber, uint64_t partitionOffset, DWORD timeoutMs)
        {
            ULONGLONG startTick = GetTickCount64();
            for (;;)
            {
                for (const auto& volume : EnumerateVolumes())
                {
                    if (volume.diskNumber == diskNumber && volume.offset == partitionOffset)
                    {
                        return volume.guidPath;
                    }
                }

                if (GetTickCount64() - startTick > timeoutMs) { return L""; }
                Sleep(500);
            }
        }

        // Removes its mount point on destruction — unless dismissed (mountPoint
        // cleared), which the failure paths use to keep recovery commands valid.
        // Intentionally custom: no upstream helper offers dismissible,
        // delayed-arm cleanup keyed on a value assigned after construction.
        struct TempMount
        {
            std::wstring mountPoint;   // "W:\\"
            ~TempMount()
            {
                if (!mountPoint.empty()) { DeleteVolumeMountPointW(mountPoint.c_str()); }
            }
        };

        // Letters we have already handed out show up in GetLogicalDrives once
        // mounted, but callers pass them explicitly too: the mount may not have
        // happened yet, and an accidental double-assignment here would silently
        // point bcdboot or reagentc at the wrong volume.
        wchar_t FindFreeDriveLetter(std::initializer_list<wchar_t> excluded = {})
        {
            DWORD driveMask = GetLogicalDrives();
            for (wchar_t letter = L'Z'; letter >= L'G'; --letter)
            {
                if (driveMask & (1u << (letter - L'A'))) { continue; }
                if (std::find(excluded.begin(), excluded.end(), letter) != excluded.end()) { continue; }
                return letter;
            }

            return 0;
        }

        bool MountAt(const std::wstring& volumeGuidPath, wchar_t letter, TempMount& mount)
        {
            std::wstring mountPoint = std::wstring(1, letter) + L":\\";
            if (!SetVolumeMountPointW(mountPoint.c_str(), volumeGuidPath.c_str())) { return false; }
            mount.mountPoint = mountPoint;
            return true;
        }

        // With fresh partition GUIDs (and a fresh MBR signature), the clone's
        // HKLM\SYSTEM\MountedDevices still maps \DosDevices\C: to the OLD
        // identity; at first boot mountmgr would assign the boot volume a
        // different letter and the system breaks. Standard fix: clear
        // MountedDevices in the clone's own SYSTEM hive so mountmgr
        // regenerates it at boot. Requires SeBackup/SeRestore (enabled at
        // startup) for RegLoadKey.
        void ResetCloneMountedDevices(wchar_t windowsLetter)
        {
            const wchar_t* loadName = L"diskclone-clone-SYSTEM";
            std::wstring hivePath = std::wstring(1, windowsLetter) + L":\\Windows\\System32\\config\\SYSTEM";
            LSTATUS status = RegLoadKeyW(HKEY_LOCAL_MACHINE, loadName, hivePath.c_str());
            if (status != ERROR_SUCCESS)
            {
                FinalizeFail(L"cannot load the clone's SYSTEM hive to reset MountedDevices (error " +
                        std::to_wstring(status) + L")",
                    L"  On the clone's first boot, if drive letters are wrong: boot WinRE,\n"
                    L"  load the clone's SYSTEM hive in regedit and delete the values under\n"
                    L"  MountedDevices, then reboot.");
            }

            auto hiveUnloader = wil::scope_exit([&] { RegUnLoadKeyW(HKEY_LOCAL_MACHINE, loadName); });

            wil::unique_hkey mountedDevicesKey;
            std::wstring subkeyPath = std::wstring(loadName) + L"\\MountedDevices";
            status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkeyPath.c_str(), 0,
                KEY_QUERY_VALUE | KEY_SET_VALUE, &mountedDevicesKey);
            if (status == ERROR_FILE_NOT_FOUND) { return; }   // nothing recorded; mountmgr will populate
            if (status != ERROR_SUCCESS)
            {
                FinalizeFail(L"cannot open the clone's MountedDevices key (error " + std::to_wstring(status) + L")",
                    L"  Delete the values under MountedDevices in the clone's SYSTEM hive manually.");
            }

            // A PARTIALLY cleared map is worse than an untouched one: the stale
            // entries that survive still point at the source disk's identity,
            // which is the exact condition this function exists to prevent. So
            // every failure is reported rather than silently ending the loop —
            // and ERROR_NO_MORE_ITEMS ("done") is distinguished from a genuine
            // enumeration error, which the old single `break` conflated.
            const std::wstring recovery =
                L"  Boot WinRE, load the clone's SYSTEM hive in regedit and delete the\n"
                L"  values under MountedDevices, then reboot.";
            for (;;)
            {
                wchar_t valueName[512];
                DWORD valueNameLength = ARRAYSIZE(valueName);
                status = RegEnumValueW(mountedDevicesKey.get(), 0, valueName, &valueNameLength,
                    nullptr, nullptr, nullptr, nullptr);
                if (status == ERROR_NO_MORE_ITEMS) { break; }
                if (status != ERROR_SUCCESS)
                {
                    FinalizeFail(L"cannot enumerate the clone's MountedDevices values (error " +
                        std::to_wstring(status) + L")", recovery);
                }

                LSTATUS deleteStatus = RegDeleteValueW(mountedDevicesKey.get(), valueName);
                if (deleteStatus != ERROR_SUCCESS)
                {
                    FinalizeFail(L"cannot delete the clone's MountedDevices value '" +
                        std::wstring(valueName) + L"' (error " + std::to_wstring(deleteStatus) +
                        L"); the map is now partially reset", recovery);
                }
            }
        }

        // Re-points the clone's recovery environment.
        //
        // The clone carries a byte-for-byte copy of the source's ReAgent.xml,
        // which locates WinRE by (disk identity, absolute byte offset) — so
        // after --new-ids restamps the identity, or --expand relocates the
        // recovery partition, that copy points at nothing and both "Reset this
        // PC" and Advanced Startup fail to find the recovery environment.
        //
        // reagentc /setreimage is the inbox, supported way to rewrite that
        // registration in an OFFLINE image (same precedent as bcdboot: an
        // inbox tool doing a documented job we should not reimplement by
        // hand-editing an undocumented XML schema).
        //
        // recoveryMount is owned by the caller so that a failure here can keep
        // the temp drive letters mounted for the printed recovery commands.
        //
        // Returns whether a registration was actually rewritten, so the closing
        // summary only offers the fallback when there was something to repair.
        bool RepointCloneWinre(const ClonePlan& plan, wchar_t windowsLetter, TempMount& recoveryMount)
        {
            // A dedicated recovery partition first; otherwise WinRE lives on
            // the Windows partition itself (<win>:\Recovery\WindowsRE).
            std::wstring winreDirectory;
            for (const auto& planned : plan.parts)
            {
                if (!IsRecoveryPartition(plan, planned)) { continue; }

                std::wstring volumeGuidPath = WaitForVolume(plan.targetDisk.number, planned.targetOffset, 15000);
                if (volumeGuidPath.empty()) { continue; }

                wchar_t letter = FindFreeDriveLetter({ windowsLetter });
                if (!letter || !MountAt(volumeGuidPath, letter, recoveryMount)) { continue; }

                std::wstring candidate = std::wstring(1, letter) + L":\\Recovery\\WindowsRE";
                if (GetFileAttributesW((candidate + L"\\winre.wim").c_str()) != INVALID_FILE_ATTRIBUTES)
                {
                    winreDirectory = candidate;
                    break;
                }

                // A recovery-typed partition without a WinRE image (an OEM
                // restore partition, say) — release the letter and keep looking.
                DeleteVolumeMountPointW(recoveryMount.mountPoint.c_str());
                recoveryMount.mountPoint.clear();
            }

            if (winreDirectory.empty())
            {
                std::wstring inWindowsPartition = std::wstring(1, windowsLetter) + L":\\Recovery\\WindowsRE";
                if (GetFileAttributesW((inWindowsPartition + L"\\winre.wim").c_str()) != INVALID_FILE_ATTRIBUTES)
                {
                    winreDirectory = inWindowsPartition;
                }
            }

            if (winreDirectory.empty())
            {
                // Nothing registered means nothing broken — WinRE was already
                // absent or disabled on the source.
                fwprintf(stderr, L"No WinRE image on the clone; skipping recovery re-registration.\n");
                return false;
            }

            std::wstring command = System32Path(L"reagentc.exe") +
                L" /setreimage /path " + winreDirectory +
                L" /target " + std::wstring(1, windowsLetter) + L":\\Windows";
            fwprintf(stderr, L"Running: %s\n", command.c_str());
            int exitCode = RunProcess(command);
            if (exitCode != 0)
            {
                FinalizeFail(L"reagentc /setreimage failed with exit code " + std::to_wstring(exitCode) +
                        L"; the clone's recovery environment is not registered",
                    L"  " + command + L"\n"
                    L"  ...or, after the first boot from the clone (elevated):\n"
                    L"    reagentc /disable\n"
                    L"    reagentc /enable");
            }

            fwprintf(stderr, L"Recovery environment re-registered on the clone.\n");
            return true;
        }
    }

    void FinalizeNewIds(const ClonePlan& plan, HANDLE targetDisk, bool& targetOffline)
    {
        const bool isGpt = plan.sourceDisk.style == PARTITION_STYLE_GPT;

        // The Windows partition was identified ONCE during planning (layout.cpp
        // refuses --new-ids when it cannot be identified); no second heuristic here.
        const PlannedPartition* windowsPartition = nullptr;
        const PlannedPartition* bootPartition = nullptr;
        for (const auto& planned : plan.parts)
        {
            if (planned.isWindowsPartition) { windowsPartition = &planned; }
            if (isGpt && IsEqualGUID(planned.src.gptType, kEspType)) { bootPartition = &planned; }
            if (!isGpt && planned.src.mbrActive) { bootPartition = &planned; }
        }

        if (!windowsPartition)
        {
            FinalizeFail(L"internal error: no Windows partition was flagged in the plan",
                L"  1. Online the disk in Disk Management\n"
                L"  2. bcdboot <clone>:\\Windows /s <esp>: /f " + std::wstring(isGpt ? L"UEFI" : L"BIOS"));
        }

        // A data disk has no boot infrastructure to repair. Previously this
        // path hard-failed on the missing ESP AFTER a fully successful copy;
        // the right answer is to skip the boot steps, not to fail.
        const bool repairBoot = plan.sourceIsBootable;

        // BIOS boot files may live on the Windows partition itself when no
        // partition is marked active; GPT strictly requires the ESP.
        if (repairBoot && isGpt && !bootPartition)
        {
            FinalizeFail(L"the clone has no EFI System Partition; cannot repair boot files",
                L"  bcdboot <clone>:\\Windows /s <esp>: /f UEFI");
        }

        // 1. Bring the target online. Report it back immediately: every step
        //    below can throw, and the caller's error handler must not claim the
        //    disk is still offline.
        try
        {
            SetDiskOffline(targetDisk, false);
            targetOffline = false;
        }
        catch (const Error& e)
        {
            // Data copy succeeded; onlining is the only thing that failed.
            FinalizeFail(L"could not bring the target disk online (" + e.Message() + L")",
                L"  1. Disk Management: right-click disk " + std::to_wstring(plan.targetDisk.number) +
                L" -> Online\n"
                L"  2. bcdboot <clone>:\\Windows /s <esp>: /f " + std::wstring(isGpt ? L"UEFI" : L"BIOS"));
        }

        UpdateDiskProperties(targetDisk);

        // 2. Wait for volumes to arrive.
        std::wstring windowsVolume = WaitForVolume(plan.targetDisk.number, windowsPartition->targetOffset, 15000);
        if (windowsVolume.empty())
        {
            FinalizeFail(L"the clone's Windows volume did not come online",
                L"  bcdboot <clone>:\\Windows /s <esp>: /f " + std::wstring(isGpt ? L"UEFI" : L"BIOS"));
        }

        // 3. Temp mounts.
        TempMount windowsMount, espMount, recoveryMount;
        bool winreRepointed = false;
        wchar_t windowsLetter = FindFreeDriveLetter();
        if (!windowsLetter || !MountAt(windowsVolume, windowsLetter, windowsMount))
        {
            FinalizeFail(L"cannot assign a temp drive letter to the clone's Windows volume",
                L"  bcdboot <clone>:\\Windows /s <esp>: /f " + std::wstring(isGpt ? L"UEFI" : L"BIOS"));
        }

        // bcdboot MUST always receive /s: without it, it writes to the RUNNING
        // system's own boot partition — corrupting this machine's boot config
        // to point at a temporary drive letter. If the clone's boot partition
        // cannot be mounted, fail instead of falling through.
        std::wstring bootSwitch;
        const PlannedPartition* bootFilesTarget = bootPartition ? bootPartition : windowsPartition;   // BIOS: boot files can live on the Windows partition
        if (repairBoot)
        {
            std::wstring bootVolume = WaitForVolume(plan.targetDisk.number, bootFilesTarget->targetOffset, 15000);
            if (bootFilesTarget == windowsPartition)
            {
                bootSwitch = L" /s " + std::wstring(1, windowsLetter) + L":";
            }
            else if (bootVolume.empty())
            {
                FinalizeFail(L"the clone's boot partition (ESP/system) did not come online",
                    L"  bcdboot " + std::wstring(1, windowsLetter) + L":\\Windows /s <esp>: /f " +
                    std::wstring(isGpt ? L"UEFI" : L"BIOS"));
            }
            else
            {
                wchar_t bootLetter = FindFreeDriveLetter({ windowsLetter });
                if (!bootLetter || !MountAt(bootVolume, bootLetter, espMount))
                {
                    FinalizeFail(L"cannot assign a temp drive letter to the clone's boot partition",
                        L"  bcdboot " + std::wstring(1, windowsLetter) + L":\\Windows /s <esp>: /f " +
                        std::wstring(isGpt ? L"UEFI" : L"BIOS"));
                }

                bootSwitch = L" /s " + std::wstring(1, bootLetter) + L":";
            }
        }

        // Steps 4-6: on any failure below, KEEP the temp drive letters mounted
        // so the printed recovery commands (which reference them) remain valid.
        try
        {
            // 4/5. Boot repair — only meaningful for a disk that boots. A data
            //      disk skips straight to the content steps.
            if (repairBoot)
            {
                // bootSwitch is guaranteed non-empty by construction above.
                std::wstring command = System32Path(L"bcdboot.exe") + L" " +
                    std::wstring(1, windowsLetter) + L":\\Windows" +
                    bootSwitch + L" /f " + (isGpt ? L"UEFI" : L"BIOS");
                fwprintf(stderr, L"Running: %s\n", command.c_str());
                int exitCode = RunProcess(command);
                if (exitCode != 0)
                {
                    FinalizeFail(L"bcdboot failed with exit code " + std::to_wstring(exitCode),
                        L"  " + command);
                }

                CheckCancelled();

                // Re-point WinRE: the copied ReAgent.xml pins it by disk ID and
                // byte offset, both of which this mode changes.
                winreRepointed = RepointCloneWinre(plan, windowsLetter, recoveryMount);
                CheckCancelled();
            }
            else
            {
                fwprintf(stderr, L"Source has no boot partition; skipping boot repair (data disk).\n");
            }

            // 6. Cross-machine adjustments, before the hive work below: both
            //    of these service the clone's Windows volume, and DISM loads
            //    that image's hives itself.
            if (plan.opts.stripOem)
            {
                StripOemProvisioning(windowsLetter);
            }

            if (!plan.opts.driversPath.empty())
            {
                InjectDrivers(windowsLetter, plan.opts.driversPath);
            }

            CheckCancelled();

            // 7. Reset the clone's MountedDevices so its fresh partition IDs
            //    get re-mapped at first boot (drive-letter preservation). Only
            //    the boot volume's own hive governs letters at boot, so this is
            //    a system-disk concern.
            if (repairBoot)
            {
                ResetCloneMountedDevices(windowsLetter);
            }

            // 8. Extend the NTFS filesystem if --expand grew the Windows partition.
            if (plan.opts.expand && windowsPartition->targetLength > windowsPartition->src.length)
            {
                std::wstring volumeNoSlash = windowsVolume;
                if (!volumeNoSlash.empty() && volumeNoSlash.back() == L'\\') { volumeNoSlash.pop_back(); }
                wil::unique_hfile volume{ CreateFileW(volumeNoSlash.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr) };
                if (!volume)
                {
                    FinalizeFail(L"cannot open the clone's Windows volume to extend it",
                        L"  diskpart:  select volume " + std::wstring(1, windowsLetter) + L"  /  extend filesystem");
                }

                // One sector SHORT of the partition, not the whole partition:
                // NTFS cannot occupy its last sector, because that is where the
                // backup boot sector lives (the BPB's NumberSectors excludes
                // it — copy.cpp depends on exactly this relationship to
                // reconstruct it). Asking for the full count requests one more
                // sector than NTFS can accept.
                uint64_t partitionSectors =
                    windowsPartition->targetLength / plan.sourceDisk.logicalSectorSize;
                LONGLONG newSectorCount = static_cast<LONGLONG>(
                    partitionSectors > 0 ? partitionSectors - 1 : 0);
                DWORD bytesReturned = 0;
                if (!DeviceIoControl(volume.get(), FSCTL_EXTEND_VOLUME, &newSectorCount, sizeof(newSectorCount),
                        nullptr, 0, &bytesReturned, nullptr))
                {
                    FinalizeFail(L"FSCTL_EXTEND_VOLUME failed",
                        L"  diskpart:  select volume " + std::wstring(1, windowsLetter) + L"  /  extend filesystem");
                }

                fwprintf(stderr, L"Extended NTFS to fill the expanded partition.\n");
            }
        }
        catch (const Error& e)
        {
            windowsMount.mountPoint.clear();          // leave the letters mounted
            espMount.mountPoint.clear();
            recoveryMount.mountPoint.clear();
            throw Error(e.Code(), e.Message() +
                L"\n  (the temp drive letters above remain mounted so these commands work)");
        }

        wprintf(L"\nClone finalized with new identity. Both disks can remain connected.\n");
        if (winreRepointed)
        {
            // /setreimage rewrites ReAgent.xml, but bcdboot has just authored a
            // fresh BCD store without the source's WinRE boot entry, and whether
            // Windows recreates that entry on the first boot of a non-generalized
            // image has not been verified on real hardware. So offer the
            // fallback as a check, not as a step everyone must run.
            wprintf(L"WinRE was re-pointed offline. After the first boot from the clone, check it\n");
            wprintf(L"with 'reagentc /info'; if it does not show Enabled, run (elevated):\n");
            wprintf(L"      reagentc /disable && reagentc /enable\n");
        }
    }

    void PrintSwapInstructions(const ClonePlan& plan, bool targetOffline)
    {
        wprintf(L"\nClone complete. The target disk keeps the source's identity.\n");
        if (targetOffline)
        {
            wprintf(L"It was left OFFLINE to avoid an identity collision while both disks are connected.\n");
            wprintf(L"\n");
            wprintf(L"*** DO NOT bring this disk online in Disk Management. ***\n");
            wprintf(L"An offline disk looks broken, and 'Online' is the obvious thing to click - but\n");
            wprintf(L"Windows resolves the duplicate identity by REWRITING one disk's ID, which is\n");
            wprintf(L"exactly what makes the clone stop booting. Leave it offline until the drives\n");
            wprintf(L"have been swapped; the firmware brings its own boot disk online by itself.\n");
        }
        else
        {
            wprintf(L"WARNING: this device does not support the offline attribute, so the clone is\n");
            wprintf(L"ONLINE with a duplicate disk identity. DISCONNECT IT NOW, before Windows\n");
            wprintf(L"resolves the collision by rewriting its identity (which would break booting).\n");
        }

        wprintf(L"\nTo use the clone:\n");
        wprintf(L"  1. Shut down and physically swap the drives (remove or replace the source).\n");
        if (plan.sourceIsBootable)
        {
            wprintf(L"  2. Boot - firmware forces its boot disk online automatically.\n");
        }
        else
        {
            // A data disk is not a boot disk: nothing brings it online for you,
            // and its volume will not be C:.
            wprintf(L"  2. Start up. This is a DATA disk, so nothing brings it online for you -\n");
            wprintf(L"     open Disk Management and set it Online once the source is disconnected.\n");
        }

        // This mode cannot fix the recovery registration itself: doing so
        // would mean bringing the clone online while it still carries the
        // source's disk identity, and Windows resolves a duplicate identity by
        // rewriting one of the two disks - destroying the true clone.
        const bool recoveryNeedsFix = RecoveryRegistrationInvalidated(plan);
        if (plan.opts.expand || recoveryNeedsFix)
        {
            wprintf(L"  3. Then run these once (elevated):\n");
            if (plan.opts.expand)
            {
                wprintf(L"       diskpart\n");
                if (plan.sourceIsBootable)
                {
                    wprintf(L"       select volume C\n");
                }
                else
                {
                    // Never "select volume C" here — on a data-disk clone that
                    // is the RUNNING system volume, which has nothing to do
                    // with the clone. The clone's letter is not knowable now.
                    wprintf(L"       list volume            (find the clone's volume)\n");
                    wprintf(L"       select volume <n>\n");
                }

                wprintf(L"       extend filesystem\n");
                wprintf(L"       exit\n");
                wprintf(L"     The partition was already grown; this grows the filesystem into it.\n");
            }

            if (recoveryNeedsFix)
            {
                wprintf(L"       reagentc /disable\n");
                wprintf(L"       reagentc /enable\n");
                wprintf(L"     The recovery partition moved. The clone's WinRE registration pins it\n");
                wprintf(L"     by disk ID and byte offset, so until you re-register it, 'Reset this\n");
                wprintf(L"     PC' and Advanced Startup will not find the recovery environment.\n");
                // /disable has to resolve the CURRENT registration in order to
                // unwind it, and that is the very thing that is stale — so the
                // first command can fail for the same reason the fix is needed.
                wprintf(L"     If 'reagentc /disable' reports it cannot find the recovery environment,\n");
                wprintf(L"     the registration is too stale for it to unwind. Point reagentc straight\n");
                wprintf(L"     at the image instead - give the recovery partition a letter in diskpart\n");
                wprintf(L"     (select disk / select partition / assign letter=R), then:\n");
                wprintf(L"       reagentc /setreimage /path R:\\Recovery\\WindowsRE\n");
                wprintf(L"       reagentc /enable\n");
                wprintf(L"     (--new-ids performs this re-point for you while the clone is mounted.)\n");
            }
        }
    }
}
