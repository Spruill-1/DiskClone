#pragma once

// The planning brain. BuildClonePlan runs the read-only safety gauntlet and
// produces an immutable ClonePlan describing exactly what the clone will do:
// per-partition source→target mapping, copy strategy, --expand / --compact
// relocation, and the identity (disk GUID / MBR signature, partition GUIDs) to
// stamp on the target. Everything destructive elsewhere consumes this plan verbatim —
// including which partition is "the Windows partition", identified exactly
// once here so --expand sizing, --compact packing and --new-ids finalization
// can never disagree.

#include "disks.h"
#include "volumes.h"

namespace DiskClone
{
    enum class CopyStrategy
    {
        NtfsBitmap,    // used-clusters only, via FSCTL_GET_VOLUME_BITMAP
        Raw,           // full partition span through the source disk handle
    };

    struct PlannedPartition
    {
        PartitionInfo src;                 // source partition (offset/length/ids)
        uint64_t targetOffset{ 0 };
        uint64_t targetLength{ 0 };        // > src.length only for the expanded Windows partition
        CopyStrategy strategy{ CopyStrategy::Raw };
        FsKind fs{ FsKind::Unknown };
        bool isWindowsPartition{ false };
        std::wstring srcVolumeGuidPath;    // empty if no volume (MSR); has a TRAILING BACKSLASH
        std::wstring srcVolumeLetter;      // "C:" when the volume has one, else empty
    };

    struct CloneOptions
    {
        int source{ -1 };
        int target{ -1 };
        bool expand{ false };
        bool compact{ false };   // pack trailing partitions down; mutually exclusive with expand
        bool newIds{ false };
        bool force{ false };
        bool dryRun{ false };

        // Cross-machine options. Both modify the clone's contents, so both
        // require newIds (only that mode can mount the clone) — enforced in
        // BuildClonePlan.
        bool stripOem{ false };            // rename the source vendor's reset payload aside
        std::wstring driversPath;          // harvested driver set to stage into the clone
    };

    struct ClonePlan
    {
        CloneOptions opts;
        DiskInfo sourceDisk;
        DiskInfo targetDisk;
        std::vector<PlannedPartition> parts;   // in on-disk (source) order
        uint64_t requiredTargetBytes{ 0 };
        uint64_t totalCopyBytes{ 0 };          // upper bound (bitmap parts count full length)
        size_t driverInfCount{ 0 };            // .inf files found under opts.driversPath
        std::wstring driverSourceMachine;      // provenance recorded by harvest-drivers

        // What the target currently holds, rendered for humans (size, drive
        // letters, volume label). Shown in the plan AND at the confirmation
        // prompt: a disk number is easy to mistype, and the prompt cannot catch
        // that on its own because it only echoes back what the user typed.
        std::vector<std::wstring> targetContents;

        // Volume labels present on the target, used as the confirmation
        // challenge. Empty for an unlabelled or blank disk, in which case the
        // prompt falls back to the disk number.
        std::vector<std::wstring> targetLabels;

        // Identity to stamp on the target.
        GUID targetGptDiskId{};
        uint32_t targetMbrSignature{ 0 };
        bool sourceIsLive{ false };            // source hosts the running OS

        // Source carries boot infrastructure (GPT: an ESP; MBR: an active
        // partition). False for a plain data disk, where boot-repair steps and
        // swap-and-boot instructions are meaningless and actively misleading.
        bool sourceIsBootable{ false };
    };

    // Runs the read-only safety gauntlet and builds the plan. Throws
    // DiskClone::Error with ExitCode::SafetyRefusal on any refusal.
    ClonePlan BuildClonePlan(const CloneOptions& opts,
                             const std::vector<DiskInfo>& disks,
                             const std::vector<VolumeInfo>& volumes);

    // Renders the plan as a human-readable table.
    void PrintPlan(const ClonePlan& plan);

    // True for a dedicated Windows recovery partition (GPT WinRE type / MBR 0x27).
    bool IsRecoveryPartition(const ClonePlan& plan, const PlannedPartition& partition);

    // True when the clone's copied ReAgent.xml will no longer locate WinRE.
    // ReAgent.xml pins the recovery environment by (disk identity, absolute
    // byte offset), so either restamping the identity (--new-ids) or moving
    // the recovery partition (--expand up, --compact down) invalidates it.
    bool RecoveryRegistrationInvalidated(const ClonePlan& plan);

    // Serializes the target DRIVE_LAYOUT_INFORMATION_EX for SET_DRIVE_LAYOUT_EX.
    std::vector<uint8_t> BuildTargetLayoutBuffer(const ClonePlan& plan);
}
