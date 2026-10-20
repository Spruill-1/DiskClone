#include "volumes.h"
#include "disks.h"

#include <winioctl.h>

#include <algorithm>
#include <cstring>

namespace DiskClone
{
    namespace
    {
        // FindFirstVolume handles have their own closer and INVALID_HANDLE_VALUE
        // semantics; composed from WIL's unique_any family rather than a
        // hand-rolled guard.
        using unique_hfind_volume = wil::unique_any_handle_invalid<decltype(&::FindVolumeClose), ::FindVolumeClose>;

        wil::unique_hfile OpenVolumeNoTrailingSlash(const std::wstring& guidPath, DWORD access)
        {
            std::wstring path = guidPath;
            if (!path.empty() && path.back() == L'\\') { path.pop_back(); }
            return wil::unique_hfile{ CreateFileW(path.c_str(), access,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr) };
        }

        // The volume device (\Device\HarddiskVolumeN) backing the in-use system
        // partition — the partition holding the boot files (ESP on UEFI, active
        // partition on BIOS) — as recorded by Windows setup/boot. This is how we
        // catch the split-disk configuration where the boot files live on a
        // different physical disk than C:\Windows.
        std::wstring SystemPartitionDeviceName()
        {
            wil::unique_hkey setupKey;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\Setup", 0, KEY_QUERY_VALUE, &setupKey) != ERROR_SUCCESS)
            {
                return L"";
            }

            wchar_t systemPartition[MAX_PATH]{};
            DWORD valueSize = sizeof(systemPartition);
            DWORD valueType = 0;
            LSTATUS status = RegQueryValueExW(setupKey.get(), L"SystemPartition", nullptr, &valueType,
                reinterpret_cast<LPBYTE>(systemPartition), &valueSize);
            if (status != ERROR_SUCCESS || valueType != REG_SZ) { return L""; }
            systemPartition[ARRAYSIZE(systemPartition) - 1] = L'\0';
            return systemPartition;
        }

        // \Device\HarddiskVolumeN for a \\?\Volume{...}\ path, via QueryDosDevice.
        std::wstring VolumeDeviceName(const std::wstring& guidPath)
        {
            // Strip the "\\?\" prefix and trailing backslash -> "Volume{...}"
            std::wstring volumeName = guidPath;
            if (volumeName.rfind(L"\\\\?\\", 0) == 0) { volumeName = volumeName.substr(4); }
            if (!volumeName.empty() && volumeName.back() == L'\\') { volumeName.pop_back(); }
            wchar_t deviceName[MAX_PATH]{};
            if (!QueryDosDeviceW(volumeName.c_str(), deviceName, ARRAYSIZE(deviceName))) { return L""; }
            return deviceName;
        }
    }

    std::vector<VolumeInfo> EnumerateVolumes()
    {
        std::vector<VolumeInfo> volumes;
        wchar_t volumeName[MAX_PATH];
        unique_hfind_volume findHandle{ FindFirstVolumeW(volumeName, MAX_PATH) };
        if (!findHandle) { return volumes; }

        do
        {
            VolumeInfo volume;
            volume.guidPath = volumeName;

            // Filesystem label. Best-effort: fails for volumes with no media or
            // an unreadable filesystem, which is not an error here - the label
            // exists only so destructive prompts can name a disk the way its
            // owner thinks of it.
            wchar_t label[MAX_PATH]{};
            if (GetVolumeInformationW(volumeName, label, ARRAYSIZE(label),
                    nullptr, nullptr, nullptr, nullptr, 0))
            {
                volume.label = label;
            }

            // Mount points / drive letters
            DWORD neededChars = 0;
            std::vector<wchar_t> pathsBuffer(MAX_PATH);
            if (GetVolumePathNamesForVolumeNameW(volumeName, pathsBuffer.data(),
                    static_cast<DWORD>(pathsBuffer.size()), &neededChars) ||
                (GetLastError() == ERROR_MORE_DATA &&
                 (pathsBuffer.resize(neededChars),
                  GetVolumePathNamesForVolumeNameW(volumeName, pathsBuffer.data(), neededChars, &neededChars))))
            {
                for (const wchar_t* mountPath = pathsBuffer.data(); *mountPath; mountPath += wcslen(mountPath) + 1)
                {
                    volume.mountPaths.emplace_back(mountPath);
                    if (!volume.letters.empty()) { volume.letters += L" "; }
                    std::wstring mountPoint = mountPath;
                    if (!mountPoint.empty() && mountPoint.back() == L'\\' && mountPoint.size() <= 3)
                    {
                        mountPoint.pop_back();
                    }

                    volume.letters += mountPoint;
                }
            }

            // Disk extents
            wil::unique_hfile volumeHandle = OpenVolumeNoTrailingSlash(volumeName, 0);
            if (volumeHandle)
            {
                alignas(VOLUME_DISK_EXTENTS)
                uint8_t extentsBuffer[sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT)]{};
                DWORD bytesReturned = 0;
                if (DeviceIoControl(volumeHandle.get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                        nullptr, 0, extentsBuffer, sizeof(extentsBuffer), &bytesReturned, nullptr))
                {
                    auto* extents = reinterpret_cast<VOLUME_DISK_EXTENTS*>(extentsBuffer);
                    if (extents->NumberOfDiskExtents == 1)
                    {
                        volume.diskNumber = static_cast<int>(extents->Extents[0].DiskNumber);
                        volume.offset = static_cast<uint64_t>(extents->Extents[0].StartingOffset.QuadPart);
                        volume.length = static_cast<uint64_t>(extents->Extents[0].ExtentLength.QuadPart);
                    }
                    else if (extents->NumberOfDiskExtents > 1)
                    {
                        volume.multiExtent = true;
                    }
                }
            }

            volumes.push_back(std::move(volume));
        } while (FindNextVolumeW(findHandle.get(), volumeName, MAX_PATH));
        return volumes;
    }

    std::vector<VolumeInfo> VolumesOnDisk(const std::vector<VolumeInfo>& all, int diskNumber)
    {
        std::vector<VolumeInfo> result;
        for (const auto& volume : all)
        {
            if (volume.diskNumber == diskNumber)
            {
                result.push_back(volume);
            }
        }

        return result;
    }

    std::wstring SystemVolumeGuidPath()
    {
        wchar_t windowsDirectory[MAX_PATH];
        if (!GetWindowsDirectoryW(windowsDirectory, MAX_PATH))
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::SafetyRefusal, L"GetWindowsDirectoryW failed", lastError);
        }

        // Mount point of the volume containing the Windows directory, e.g. "C:\"
        std::wstring rootPath = windowsDirectory;
        size_t firstSlash = rootPath.find(L'\\');
        rootPath = rootPath.substr(0, firstSlash + 1);
        wchar_t volumeName[MAX_PATH];
        if (!GetVolumeNameForVolumeMountPointW(rootPath.c_str(), volumeName, MAX_PATH))
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::SafetyRefusal, L"GetVolumeNameForVolumeMountPointW failed", lastError);
        }

        return volumeName;
    }

    void AnnotateSystemAndPagefileDisks(std::vector<DiskInfo>& disks)
    {
        auto volumes = EnumerateVolumes();
        std::wstring systemVolume = SystemVolumeGuidPath();
        std::wstring bootPartitionDevice = SystemPartitionDeviceName();

        // Pagefile detection: probe every real mount path of the volume itself —
        // never a substring of a folder-mount path (which would test the HOST
        // volume) — plus the volume GUID path directly, which also covers
        // pagefiles on letterless volumes.
        //
        // The presence of the FILE is not the question; whether this machine is
        // USING it is. A disk that previously ran Windows keeps a stale
        // pagefile.sys forever, and treating that as "in use" would refuse the
        // single most common clone target: an old system disk being reused. The
        // live pagefile is held open by the memory manager, so an exclusive open
        // fails with a sharing violation while a stale one opens cleanly.
        auto isInUse = [](const std::wstring& path)
        {
            wil::unique_hfile file{ CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) };
            if (file) { return false; }
            const DWORD lastError = GetLastError();
            // Anything other than a clean open is treated as in use: better to
            // refuse a clone than to overwrite this machine's paging file.
            return lastError != ERROR_FILE_NOT_FOUND && lastError != ERROR_PATH_NOT_FOUND;
        };

        auto hasPagefile = [&isInUse](const VolumeInfo& volume)
        {
            std::vector<std::wstring> probeRoots = volume.mountPaths;
            probeRoots.push_back(volume.guidPath);
            for (const auto& probeRoot : probeRoots)
            {
                for (const wchar_t* pagefileName : { L"pagefile.sys", L"swapfile.sys" })
                {
                    std::wstring path = probeRoot + pagefileName;
                    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES && isInUse(path))
                    {
                        return true;
                    }
                }
            }

            return false;
        };

        for (auto& disk : disks)
        {
            for (const auto& volume : volumes)
            {
                if (volume.diskNumber != disk.number) { continue; }
                if (volume.guidPath == systemVolume) { disk.isSystemDisk = true; }
                if (!bootPartitionDevice.empty() && VolumeDeviceName(volume.guidPath) == bootPartitionDevice)
                {
                    disk.isBootDisk = true;
                }

                if (hasPagefile(volume)) { disk.hasPagefile = true; }
            }
        }
    }

    FsKind SniffFilesystem(HANDLE disk, uint64_t partitionOffset, uint32_t sectorSize)
    {
        // Read one logical sector at the partition start through the disk handle.
        auto sectorBuffer = AllocateAlignedBuffer(std::max<uint32_t>(sectorSize, 4096));
        OVERLAPPED overlapped{};
        overlapped.Offset = static_cast<DWORD>(partitionOffset & 0xFFFFFFFF);
        overlapped.OffsetHigh = static_cast<DWORD>(partitionOffset >> 32);
        DWORD bytesRead = 0;
        if (!ReadFile(disk, sectorBuffer.get(), sectorSize, &bytesRead, &overlapped) || bytesRead < 512)
        {
            return FsKind::Unknown;
        }

        const uint8_t* sector = sectorBuffer.get();
        if (memcmp(sector + 3, "NTFS    ", 8) == 0) { return FsKind::Ntfs; }
        if (memcmp(sector + 3, "-FVE-FS-", 8) == 0) { return FsKind::BitLocker; }
        // ReFS: no BPB OEM at offset 3; FileSystemName "ReFS" at offset 3 in
        // the Volume Boot Record per the ReFS on-disk VBR definition.
        if (memcmp(sector + 3, "ReFS    ", 8) == 0) { return FsKind::Refs; }
        // FAT12/16 signature at 54, FAT32 at 82.
        if (memcmp(sector + 82, "FAT32   ", 8) == 0) { return FsKind::Fat; }
        if (memcmp(sector + 54, "FAT16   ", 8) == 0 || memcmp(sector + 54, "FAT12   ", 8) == 0 ||
            memcmp(sector + 54, "FAT     ", 8) == 0)
        {
            return FsKind::Fat;
        }

        return FsKind::Unknown;
    }

    const wchar_t* FsKindName(FsKind kind)
    {
        switch (kind)
        {
        case FsKind::Ntfs: return L"NTFS";
        case FsKind::Fat: return L"FAT";
        case FsKind::BitLocker: return L"BitLocker";
        case FsKind::Refs: return L"ReFS";
        default: return L"?";
        }
    }

    std::optional<VolumeAllocationTail> QueryVolumeAllocationTail(const std::wstring& guidPath)
    {
        wil::unique_hfile volume = OpenVolumeNoTrailingSlash(guidPath, GENERIC_READ);
        if (!volume) { return std::nullopt; }

        NTFS_VOLUME_DATA_BUFFER volumeData{};
        DWORD bytesReturned = 0;
        if (!DeviceIoControl(volume.get(), FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0,
                &volumeData, sizeof(volumeData), &bytesReturned, nullptr))
        {
            return std::nullopt;
        }

        const uint64_t clusterSize = static_cast<uint64_t>(volumeData.BytesPerCluster);
        if (clusterSize == 0) { return std::nullopt; }

        // Walk the whole bitmap tracking the last set bit. Scanning forward
        // rather than seeking backward from the end keeps this identical in
        // shape to the copy engine's bitmap walk; the cost is one pass of
        // ~1 bit per cluster (about 60 MiB of FSCTL output for a 2 TiB volume),
        // paid only on a refusal path that is about to send the user off to
        // run a shrink that takes far longer.
        const uint32_t kBitmapChunk = 4 * 1024 * 1024;
        std::vector<uint8_t> bitmapBuffer(sizeof(VOLUME_BITMAP_BUFFER) + kBitmapChunk);
        uint64_t nextLcn = 0;
        uint64_t highestAllocated = 0;
        bool sawAllocated = false;
        bool moreChunks = true;
        while (moreChunks)
        {
            STARTING_LCN_INPUT_BUFFER startingLcn{};
            startingLcn.StartingLcn.QuadPart = static_cast<LONGLONG>(nextLcn);
            DWORD bitmapBytes = 0;
            BOOL succeeded = DeviceIoControl(volume.get(), FSCTL_GET_VOLUME_BITMAP,
                &startingLcn, sizeof(startingLcn),
                bitmapBuffer.data(), static_cast<DWORD>(bitmapBuffer.size()), &bitmapBytes, nullptr);
            DWORD errorCode = succeeded ? ERROR_SUCCESS : GetLastError();
            if (!succeeded && errorCode != ERROR_MORE_DATA) { return std::nullopt; }

            moreChunks = !succeeded;   // ERROR_MORE_DATA -> more chunks follow

            auto* bitmap = reinterpret_cast<VOLUME_BITMAP_BUFFER*>(bitmapBuffer.data());
            uint64_t baseCluster = static_cast<uint64_t>(bitmap->StartingLcn.QuadPart);
            uint64_t clusterCount = static_cast<uint64_t>(bitmap->BitmapSize.QuadPart);
            uint64_t usableBits = std::min<uint64_t>(clusterCount,
                (bitmapBytes - offsetof(VOLUME_BITMAP_BUFFER, Buffer)) * 8ull);
            for (uint64_t bit = 0; bit < usableBits; ++bit)
            {
                if ((bitmap->Buffer[bit >> 3] >> (bit & 7)) & 1)
                {
                    highestAllocated = baseCluster + bit;
                    sawAllocated = true;
                }
            }

            nextLcn = baseCluster + usableBits;
            if (usableBits == 0) { break; }
        }

        if (!sawAllocated) { return std::nullopt; }

        VolumeAllocationTail tail;
        tail.highestAllocatedLcn = highestAllocated;
        // The END of that cluster: shrinking to exactly this size still keeps
        // every allocated cluster inside the volume.
        tail.allocationCeilingBytes = (highestAllocated + 1) * clusterSize;
        return tail;
    }

    std::vector<ImmovableFile> QueryImmovableFiles(const std::wstring& guidPath)
    {
        // Ordered largest-impact first, which is also the order a user should
        // deal with them: hibernation is one command, the pagefile needs a
        // dialog, and swapfile.sys follows the pagefile setting rather than
        // having its own control.
        static constexpr const wchar_t* kCandidates[] =
        {
            L"hiberfil.sys",
            L"pagefile.sys",
            L"swapfile.sys",
        };

        std::wstring root = guidPath;
        if (!root.empty() && root.back() != L'\\') { root.push_back(L'\\'); }

        std::vector<ImmovableFile> found;
        for (const wchar_t* candidate : kCandidates)
        {
            WIN32_FILE_ATTRIBUTE_DATA attributes{};
            if (!GetFileAttributesExW((root + candidate).c_str(), GetFileExInfoStandard, &attributes))
            {
                continue;   // absent, or not ours to see: not a diagnostic failure
            }

            uint64_t bytes = (static_cast<uint64_t>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
            if (bytes > 0) { found.push_back({ candidate, bytes }); }
        }

        return found;
    }

    wil::unique_hfile LockAndDismountVolume(const std::wstring& guidPath)
    {
        wil::unique_hfile volumeHandle = OpenVolumeNoTrailingSlash(guidPath, GENERIC_READ | GENERIC_WRITE);
        if (!volumeHandle)
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::CopyFailure, L"cannot open volume " + guidPath, lastError);
        }

        DWORD bytesReturned = 0;
        if (!DeviceIoControl(volumeHandle.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytesReturned, nullptr))
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::CopyFailure,
                L"FSCTL_LOCK_VOLUME failed for " + guidPath + L" (volume in use)", lastError);
        }

        if (!DeviceIoControl(volumeHandle.get(), FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytesReturned, nullptr))
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::CopyFailure, L"FSCTL_DISMOUNT_VOLUME failed for " + guidPath, lastError);
        }

        return volumeHandle;
    }
}
