#pragma once

// Cross-machine migration helpers — the pieces that make a clone usable in a
// DIFFERENT machine than the one it came from. All of them work on inbox tools
// (pnputil, DISM), and all of them modify the clone's *contents*, so the ones
// that touch the clone require it to be mounted, which in turn requires
// --new-ids (see bootfix.h: a clone still carrying the source's identity
// cannot be brought online next to the source).
//
// The problem they solve: a faithful clone carries the SOURCE machine's OEM
// layer and driver set. Two consequences worth separating:
//
//   - The source vendor's push-button-reset provisioning lives INSIDE the
//     Windows partition (Recovery\Customizations, Recovery\OEM,
//     Recovery\AutoApply). "Reset this PC" re-applies it — including under
//     Cloud Download, which replaces the Windows bits from Microsoft but
//     deliberately reinstates local OEM customization. Excluding the OEM
//     recovery *partition* does not prevent this; the payload is not there.
//   - The destination machine's drivers are absent. Harvest them from that
//     machine while it still boots (HarvestDrivers -> pnputil), then stage
//     them into the clone before its first boot (InjectDrivers -> DISM).

#include "util.h"

namespace DiskClone
{
    // Exports every third-party driver package from THIS machine's driver
    // store into targetDirectory. Run on the DESTINATION machine before its
    // disk is replaced; the result is what --drivers consumes.
    void HarvestDrivers(const std::wstring& targetDirectory);

    // Number of .inf files under a harvested driver directory. Called at plan
    // time so a wrong --drivers path is refused before anything is written.
    size_t CountDriverInfs(const std::wstring& directory);

    // Provenance recorded by harvest-drivers, so a driver set can be traced to
    // the machine it came from. Without it, an export taken on the wrong
    // machine — the cloning workstation instead of the destination — is
    // indistinguishable from a correct one, and the mistake only shows up as
    // missing hardware after the clone boots.
    struct DriverExport
    {
        std::wstring machine;   // computer name at harvest time
        std::wstring model;     // SMBIOS manufacturer + product
        size_t infCount{ 0 };   // packages counted at harvest time
    };

    // Reads the marker harvest-drivers leaves behind. False if the directory is
    // not a diskclone export at all — which is also what stops --drivers from
    // accepting an arbitrary directory that merely happens to contain a .inf.
    bool ReadDriverExportMarker(const std::wstring& directory, DriverExport& exportInfo);

    // Renames the source vendor's push-button-reset provisioning aside on the
    // mounted clone, so a later "Reset this PC" yields clean Windows instead of
    // the source vendor's factory state. Reversible: the folders are renamed,
    // never deleted. Never touches Recovery\WindowsRE — that is the recovery
    // environment itself, not OEM provisioning.
    void StripOemProvisioning(wchar_t windowsLetter);

    // Stages a harvested driver set into the mounted clone so the destination
    // machine's hardware is matched at first boot rather than falling back to
    // inbox drivers and waiting on Windows Update.
    void InjectDrivers(wchar_t windowsLetter, const std::wstring& driversDirectory);
}
