#include "migrate.h"

#include <cstdio>

namespace DiskClone
{
    namespace
    {
        [[noreturn]] void MigrateFail(const std::wstring& why, const std::wstring& recovery)
        {
            throw Error(ExitCode::FinalizeFailure,
                why + L"\nThe data copy itself succeeded. Finish manually:\n" + recovery);
        }

        // OEM push-button-reset provisioning, relative to the clone's Windows
        // volume root. Recovery\WindowsRE is deliberately absent: that is the
        // recovery environment itself and must survive untouched.
        const wchar_t* const kOemProvisioningFolders[] =
        {
            L"Recovery\\Customizations",
            L"Recovery\\OEM",
            L"Recovery\\AutoApply",
        };

        constexpr const wchar_t* kBackupSuffix = L".diskclone-bak";

        bool DirectoryExists(const std::wstring& path)
        {
            DWORD attributes = GetFileAttributesW(path.c_str());
            return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
        }

        // Renames a directory whose ACL may grant nothing to Administrators —
        // C:\Recovery\Customizations is typically SYSTEM-only, so MoveFileExW
        // fails with ACCESS_DENIED even elevated. The process holds
        // SeBackup/SeRestore (privileges.cpp) and FILE_FLAG_BACKUP_SEMANTICS
        // makes the open honor them, which is what yields DELETE access here;
        // the rename itself then goes through the open handle.
        bool RenameWithBackupPrivilege(const std::wstring& from, const std::wstring& to)
        {
            wil::unique_hfile directory{ CreateFileW(from.c_str(), DELETE | SYNCHRONIZE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS, nullptr) };
            if (!directory) { return false; }

            const size_t nameBytes = to.size() * sizeof(wchar_t);
            std::vector<uint8_t> buffer(offsetof(FILE_RENAME_INFO, FileName) + nameBytes + sizeof(wchar_t), 0);
            auto* renameInfo = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
            renameInfo->ReplaceIfExists = FALSE;
            renameInfo->RootDirectory = nullptr;
            renameInfo->FileNameLength = static_cast<DWORD>(nameBytes);
            memcpy(renameInfo->FileName, to.c_str(), nameBytes);
            return SetFileInformationByHandle(directory.get(), FileRenameInfo,
                renameInfo, static_cast<DWORD>(buffer.size())) != FALSE;
        }

        // Bounded recursive .inf count. pnputil exports one subdirectory per
        // driver package, so real trees are shallow; the depth cap only guards
        // against a pathological or reparse-looped directory.
        size_t CountInfsRecursive(const std::wstring& directory, int depthRemaining)
        {
            if (depthRemaining < 0) { return 0; }

            size_t count = 0;
            WIN32_FIND_DATAW findData{};
            wil::unique_hfind findHandle{ FindFirstFileW((directory + L"\\*").c_str(), &findData) };
            if (!findHandle) { return 0; }

            do
            {
                std::wstring name = findData.cFileName;
                if (name == L"." || name == L"..") { continue; }
                if (findData.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { continue; }
                if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                {
                    count += CountInfsRecursive(directory + L"\\" + name, depthRemaining - 1);
                    continue;
                }

                if (name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".inf") == 0)
                {
                    ++count;
                }
            } while (FindNextFileW(findHandle.get(), &findData));

            return count;
        }
    }

    namespace
    {
        constexpr const wchar_t* kMarkerName = L"\\diskclone-harvest.txt";
        constexpr const char* kMarkerMagic = "diskclone-driver-export 1";

        std::wstring RegistryString(const wchar_t* subKey, const wchar_t* valueName)
        {
            wil::unique_hkey key;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
            {
                return L"";
            }

            wchar_t buffer[256]{};
            DWORD size = sizeof(buffer) - sizeof(wchar_t);
            DWORD type = 0;
            if (RegQueryValueExW(key.get(), valueName, nullptr, &type,
                    reinterpret_cast<LPBYTE>(buffer), &size) != ERROR_SUCCESS || type != REG_SZ)
            {
                return L"";
            }

            return buffer;
        }

        // Manufacturer/model straight from the SMBIOS values the firmware
        // publishes — inbox, and no WMI dependency.
        std::wstring ThisMachineModel()
        {
            const wchar_t* biosKey = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
            std::wstring manufacturer = RegistryString(biosKey, L"SystemManufacturer");
            std::wstring product = RegistryString(biosKey, L"SystemProductName");
            if (manufacturer.empty()) { return product; }
            if (product.empty()) { return manufacturer; }
            return manufacturer + L" " + product;
        }

        std::wstring ThisMachineName()
        {
            wchar_t name[MAX_COMPUTERNAME_LENGTH + 1]{};
            DWORD length = ARRAYSIZE(name);
            return GetComputerNameW(name, &length) ? std::wstring(name) : std::wstring(L"(unknown)");
        }

        std::string NarrowUtf8(const std::wstring& text)
        {
            if (text.empty()) { return {}; }
            int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (bytes <= 1) { return {}; }
            std::string narrow(static_cast<size_t>(bytes) - 1, '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, narrow.data(), bytes, nullptr, nullptr);
            return narrow;
        }

        void WriteDriverExportMarker(const std::wstring& directory, size_t infCount)
        {
            std::string content = std::string(kMarkerMagic) + "\n" +
                "machine=" + NarrowUtf8(ThisMachineName()) + "\n" +
                "model=" + NarrowUtf8(ThisMachineModel()) + "\n" +
                "inf-count=" + std::to_string(infCount) + "\n";

            wil::unique_hfile marker{ CreateFileW((directory + kMarkerName).c_str(), GENERIC_WRITE,
                0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr) };
            if (!marker)
            {
                const DWORD lastError = GetLastError();
                ThrowWin32Error(ExitCode::CopyFailure,
                    L"cannot write the driver export marker in " + directory, lastError);
            }

            DWORD written = 0;
            if (!WriteFile(marker.get(), content.data(), static_cast<DWORD>(content.size()), &written, nullptr) ||
                written != content.size())
            {
                const DWORD lastError = GetLastError();
                ThrowWin32Error(ExitCode::CopyFailure, L"cannot write the driver export marker", lastError);
            }
        }
    }

    bool ReadDriverExportMarker(const std::wstring& directory, DriverExport& exportInfo)
    {
        wil::unique_hfile marker{ CreateFileW((directory + kMarkerName).c_str(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) };
        if (!marker) { return false; }

        char raw[4096]{};
        DWORD read = 0;
        if (!ReadFile(marker.get(), raw, sizeof(raw) - 1, &read, nullptr) || read == 0) { return false; }

        std::string content(raw, read);
        if (content.rfind(kMarkerMagic, 0) != 0) { return false; }

        auto valueOf = [&content](const std::string& key) -> std::wstring
        {
            size_t at = content.find("\n" + key + "=");
            if (at == std::string::npos) { return L""; }
            size_t start = at + key.size() + 2;
            size_t end = content.find('\n', start);
            std::string value = content.substr(start, end == std::string::npos ? end : end - start);
            int chars = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
            if (chars <= 1) { return L""; }
            std::wstring wide(static_cast<size_t>(chars) - 1, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, wide.data(), chars);
            return wide;
        };

        exportInfo.machine = valueOf("machine");
        exportInfo.model = valueOf("model");
        std::wstring count = valueOf("inf-count");
        exportInfo.infCount = count.empty() ? 0 : static_cast<size_t>(_wtoi64(count.c_str()));
        return true;
    }

    size_t CountDriverInfs(const std::wstring& directory)
    {
        if (!DirectoryExists(directory)) { return 0; }
        return CountInfsRecursive(directory, 8);
    }

    void HarvestDrivers(const std::wstring& targetDirectory)
    {
        if (!CreateDirectoryW(targetDirectory.c_str(), nullptr) &&
            GetLastError() != ERROR_ALREADY_EXISTS)
        {
            const DWORD lastError = GetLastError();
            ThrowWin32Error(ExitCode::Usage,
                L"cannot create driver export directory " + targetDirectory, lastError);
        }

        // '*' exports every third-party package in the driver store — the OEM
        // and Windows Update drivers for THIS machine, which is exactly the
        // set a clone from another machine is missing.
        std::wstring command = System32Path(L"pnputil.exe") +
            L" /export-driver * " + QuoteArgument(targetDirectory);
        wprintf(L"Running: %s\n\n", command.c_str());
        int exitCode = RunProcess(command);
        if (exitCode != 0)
        {
            throw Error(ExitCode::CopyFailure,
                L"pnputil /export-driver failed with exit code " + std::to_wstring(exitCode));
        }

        size_t infCount = CountDriverInfs(targetDirectory);
        if (infCount == 0)
        {
            // Legitimate on a VM or a very clean install: the driver store
            // holds no third-party packages at all. Not an error here — the
            // hard gate is --drivers at clone time, which refuses an empty set
            // before anything is written.
            fwprintf(stderr,
                L"\nwarning: no third-party driver packages were exported to %s.\n"
                L"This machine's driver store has none - which is expected on a virtual\n"
                L"machine, but surprising on an OEM laptop. Do not pass this directory to\n"
                L"--drivers; it would be refused as empty.\n",
                targetDirectory.c_str());
            return;
        }

        // Stamp provenance so the clone-time plan can show WHICH machine this
        // came from. Harvesting on the wrong machine is otherwise invisible.
        WriteDriverExportMarker(targetDirectory, infCount);

        wprintf(L"\nExported %zu driver package(s) to %s\n", infCount, targetDirectory.c_str());
        wprintf(L"Harvested from: %s (%s)\n", ThisMachineModel().c_str(), ThisMachineName().c_str());
        wprintf(L"Use it when cloning into this machine:\n");
        wprintf(L"  diskclone clone --source N --target N --new-ids --drivers \"%s\"\n",
            targetDirectory.c_str());
    }

    void StripOemProvisioning(wchar_t windowsLetter)
    {
        const std::wstring volumeRoot = std::wstring(1, windowsLetter) + L":\\";
        size_t renamedCount = 0;
        for (const wchar_t* folder : kOemProvisioningFolders)
        {
            std::wstring from = volumeRoot + folder;
            if (!DirectoryExists(from)) { continue; }

            std::wstring to = from + kBackupSuffix;
            if (DirectoryExists(to))
            {
                fwprintf(stderr, L"OEM provisioning: %s already exists; leaving %s in place.\n",
                    to.c_str(), from.c_str());
                continue;
            }

            if (!RenameWithBackupPrivilege(from, to))
            {
                const DWORD lastError = GetLastError();
                MigrateFail(L"cannot rename the clone's OEM provisioning folder " + from +
                        L": (" + std::to_wstring(lastError) + L") " + ErrorMessage(lastError),
                    L"  Rename it by hand on the clone (elevated), or accept that\n"
                    L"  'Reset this PC' there will restore the source machine's OEM state:\n"
                    L"    rename \"" + from + L"\" \"" +
                    std::wstring(folder).substr(std::wstring(folder).find_last_of(L'\\') + 1) +
                    kBackupSuffix + L"\"");
            }

            wprintf(L"  OEM provisioning renamed aside: %s -> %s\n", folder,
                (std::wstring(folder) + kBackupSuffix).c_str());
            ++renamedCount;
        }

        if (renamedCount == 0)
        {
            wprintf(L"  OEM provisioning: nothing to strip (no Recovery\\Customizations, OEM or AutoApply).\n");
        }
    }

    void InjectDrivers(wchar_t windowsLetter, const std::wstring& driversDirectory)
    {
        // /Image: takes the ROOT of the offline Windows image (the volume that
        // contains \Windows), not the Windows directory itself.
        std::wstring command = System32Path(L"dism.exe") +
            L" /Image:" + std::wstring(1, windowsLetter) + L":\\" +
            L" /Add-Driver /Driver:" + QuoteArgument(driversDirectory) + L" /Recurse";
        wprintf(L"Running: %s\n", command.c_str());
        int exitCode = RunProcess(command);
        if (exitCode != 0)
        {
            MigrateFail(L"DISM /Add-Driver failed with exit code " + std::to_wstring(exitCode) +
                    L"; the clone has no drivers staged for the destination machine",
                L"  " + command + L"\n"
                L"  ...or let the destination machine fall back to inbox drivers and\n"
                L"  pull the rest from Windows Update after first boot.");
        }

        wprintf(L"  Drivers staged into the clone.\n");
    }
}
