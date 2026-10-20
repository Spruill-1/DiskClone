#pragma once

// Volume enumeration and the volume↔disk mapping the safety gauntlet depends
// on. Used by:
//   - The planner, to find which volumes back which partitions (VSS targets,
//     BitLocker sniffing, system/pagefile/boot-disk annotation).
//   - Target prep, for the lock/dismount fallback when a disk rejects the
//     offline attribute.
//   - --new-ids finalization, to wait for the clone's volumes to arrive.

#include "util.h"
#include <optional>

namespace DiskClone
{
    struct DiskInfo; // disks.h

    struct VolumeInfo
    {
        std::wstring guidPath;                 // \\?\Volume{...}\  (trailing backslash)
        std::wstring letters;                  // display string: "C:", or folder mounts
        std::wstring label;                    // filesystem label, e.g. "Backup" (may be empty)
        std::vector<std::wstring> mountPaths;  // raw mount paths incl. trailing backslash
        int diskNumber{ -1 };                  // -1 if multi-disk or unknown
        uint64_t offset{ 0 };                  // extent start on that disk
        uint64_t length{ 0 };
        bool multiExtent{ false };
    };

    // All volumes on the machine with their disk extents resolved.
    std::vector<VolumeInfo> EnumerateVolumes();

    // Volumes whose extents live on the given disk.
    std::vector<VolumeInfo> VolumesOnDisk(const std::vector<VolumeInfo>& all, int diskNumber);

    // Sets DiskInfo::isSystemDisk / isBootDisk / hasPagefile across the fleet.
    void AnnotateSystemAndPagefileDisks(std::vector<DiskInfo>& disks);

    // Filesystem sniffing: reads the first sector of a partition via the DISK
    // handle (works while volumes are mounted, no volume handle needed).
    enum class FsKind
    {
        Unknown,
        Ntfs,
        Fat,
        BitLocker,     // -FVE-FS- signature: encrypted OR suspended — refused either way
        Refs,
    };

    FsKind SniffFilesystem(HANDLE disk, uint64_t partitionOffset, uint32_t sectorSize);
    const wchar_t* FsKindName(FsKind kind);

    // Where an NTFS volume's allocation actually ends, from the volume bitmap.
    struct VolumeAllocationTail
    {
        uint64_t highestAllocatedLcn{ 0 };      // cluster number, for fsutil volume querycluster
        uint64_t allocationCeilingBytes{ 0 };   // end of that cluster: smallest size that still holds every cluster
    };

    // How far up the volume allocation currently reaches. A shrink below this
    // must RELOCATE what sits above the new size — which NTFS does routinely
    // for ordinary files, and refuses outright for immovable ones. So this is
    // emphatically NOT a hard floor on its own: it is the mark whose OCCUPANT
    // decides whether a shrink succeeds, which is why it is reported together
    // with the cluster number to hand to `fsutil volume querycluster`. Free
    // space alone cannot answer the question either way.
    //
    // Strictly read-only: opens the volume for read, takes NO lock (a
    // diagnostic needs no consistent image) and only reads the bitmap. Returns
    // nullopt for a non-NTFS or unreadable volume — this feeds a refusal
    // message, and a diagnostic must never turn a clean refusal into a crash,
    // so every failure degrades to "no diagnostic" rather than throwing.
    std::optional<VolumeAllocationTail> QueryVolumeAllocationTail(const std::wstring& guidPath);

    struct ImmovableFile
    {
        const wchar_t* name;
        uint64_t bytes;
    };

    // The files NTFS refuses to relocate during a shrink, with their actual
    // sizes on this volume. Knowing the shrink floor is only half an answer —
    // the other half is which files put it there and how to get rid of them,
    // and these three account for nearly every "why won't it shrink?" case.
    // Sizes come from GetFileAttributesEx, which reads metadata without
    // opening the file: pagefile.sys and hiberfil.sys cannot be opened at all
    // while in use, so anything handle-based would report nothing. Absent
    // files are simply omitted; an empty result is a normal answer.
    std::vector<ImmovableFile> QueryImmovableFiles(const std::wstring& guidPath);

    // Lock + dismount a volume and keep the handle (fallback target-prep path).
    wil::unique_hfile LockAndDismountVolume(const std::wstring& guidPath);

    // Volume GUID path of the volume backing the running OS (C:\Windows).
    std::wstring SystemVolumeGuidPath();
}
