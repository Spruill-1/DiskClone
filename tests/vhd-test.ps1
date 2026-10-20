# End-to-end clone test against scratch VHDX disks — no physical disk is ever
# touched. For each partition style (GPT, MBR):
#   1. Create + attach a 2 GiB source and 4 GiB target VHDX via inbox diskpart.
#   2. Partition the source (GPT: MSR + NTFS data + trailing WinRE-typed
#      recovery; MBR: active NTFS primary), write random test files, and record
#      their SHA-256 hashes.
#   3. Run `diskclone clone --expand --force` between the two virtual disks.
#   4. Verify: identity preservation (GPT disk GUID / MBR signature + sector-0
#      bootstrap), partition table equality, relocation of trailing partitions
#      to the disk end with their contents intact, data-partition expansion,
#      file hashes on the mounted clone, the WinRE re-registration guidance,
#      the deferred `extend filesystem` step, and a clean chkdsk.
#
# The GPT round's trailing recovery partition is what exercises --expand's
# relocation logic: the partition must move to the disk end byte-for-byte, and
# because ReAgent.xml pins WinRE by (disk id, byte offset), the tool must tell
# the user to re-register it.
#
# A third round covers --compact, the mirror case: a 4 GiB source whose layout
# ends past 3 GiB only because of an unallocated gap, cloned onto a 2 GiB
# target. It asserts both halves of the contract — the refusal without the flag
# must name it and quantify the gap, and the clone with it must pack the
# trailing partition down while changing no partition's LENGTH.
#
# A fourth round, SHRINKADVICE, covers the case --compact cannot rescue: the
# Windows partition alone is larger than the target. It is a pure --dry-run
# (the refusal happens during planning) asserting the shrink diagnostic - the
# diskpart size, the allocation-ceiling wording, and that the emitted
# `fsutil volume querycluster` command actually runs.
#
# Requires elevation (the tool itself demands it); GitHub Actions Windows
# runners already run elevated. Exit code 0 = all assertions passed.

param(
    [string]$ExePath = (Join-Path $PSScriptRoot '..\x64\Release\diskclone.exe'),
    [string]$WorkDir = $null
)

$ErrorActionPreference = 'Stop'
$ExePath = (Resolve-Path $ExePath).Path

# Fail fast and say why. Unelevated, every round dies on its first diskpart
# call, and PowerShell 7 reports that as "StandardOutputEncoding is only
# supported when standard output is redirected" (its retry through the shell
# for a UAC prompt cannot coexist with the piped output), which names nothing
# about elevation.
$principal = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Output 'ERROR: run this test from an elevated (Administrator) prompt - diskpart and diskclone both require it.'
    Write-Output 'RESULT: FAIL'
    exit 1
}

$msrType = '{e3c9e316-0b5c-4db8-817d-f92df00215ae}'
$winreType = '{de94bba4-06d1-4d40-a16a-bfd50179d6ac}'

# Prefer RUNNER_TEMP on CI: the default TEMP there contains 8.3 short-name
# segments (RUNNER~1), which mount-point APIs reject as "not valid".
if (-not $WorkDir) {
    $tempBase = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { $env:TEMP }
    $WorkDir = Join-Path $tempBase 'diskclone-vhdtest'
}

New-Item -ItemType Directory -Force $WorkDir | Out-Null
$script:fail = $false

function Check($name, $condition) {
    if ($condition) { Write-Output "PASS: $name" } else { Write-Output "FAIL: $name"; $script:fail = $true }
}

function Read-Sector0($diskNumber) {
    $stream = New-Object System.IO.FileStream("\\.\PHYSICALDRIVE$diskNumber", 'Open', 'Read', 'ReadWrite')
    try { $buffer = New-Object byte[] 512; [void]$stream.Read($buffer, 0, 512); return $buffer }
    finally { $stream.Dispose() }
}

# Path formats in Get-Disk's Location vary across environments (8.3 segments,
# casing), and disk arrival can lag the diskpart attach — so match virtual
# disks by unique filename, case-insensitively, with a retry window.
function Find-VhdDisk([string]$VhdPath) {
    $leafName = Split-Path $VhdPath -Leaf
    for ($attempt = 0; $attempt -lt 15; $attempt++) {
        $disk = Get-Disk | Where-Object {
            $_.BusType -eq 'File Backed Virtual' -and $_.Location -and
            ((Split-Path $_.Location -Leaf) -ieq $leafName)
        }
        if ($disk) { return $disk }
        Start-Sleep -Seconds 1
    }

    return $null
}

# Whether automount assigns a cloned volume a drive letter is nondeterministic
# across environments and even across runs — so take whatever access path
# already exists, and only add a folder mount point when there is none.
# diskpart, chkdsk, and Get-Volume -FilePath all accept mount-point paths.
function Get-MountRoot($DiskNumber, $Partition, [string]$Tag) {
    $letterPath = @($Partition.AccessPaths) | Where-Object { $_ -match '^[A-Za-z]:\\$' } | Select-Object -First 1
    if ($letterPath) {
        return [pscustomobject]@{ Root = $letterPath.TrimEnd('\'); Selector = $letterPath.Substring(0, 1) }
    }

    $mountDir = Join-Path $WorkDir "mnt-$Tag"
    New-Item -ItemType Directory -Force $mountDir | Out-Null
    Add-PartitionAccessPath -DiskNumber $DiskNumber -PartitionNumber $Partition.PartitionNumber -AccessPath $mountDir
    return [pscustomobject]@{ Root = $mountDir; Selector = "`"$mountDir`"" }
}

function Invoke-CloneRound([string]$Style) {
    Write-Output "===== ROUND: $Style ====="
    $sourceVhd = Join-Path $WorkDir "clonesrc-$Style.vhdx"
    $targetVhd = Join-Path $WorkDir "clonetgt-$Style.vhdx"
    try {
        foreach ($vhd in @($sourceVhd, $targetVhd)) {
            if (Test-Path $vhd) {
                "select vdisk file=`"$vhd`"`ndetach vdisk" | diskpart | Out-Null
                Remove-Item $vhd -Force -ErrorAction SilentlyContinue
            }
        }
        $diskpartOutput = @"
create vdisk file="$sourceVhd" maximum=2048 type=expandable
attach vdisk
create vdisk file="$targetVhd" maximum=4096 type=expandable
attach vdisk
"@ | diskpart

        $sourceDisk = Find-VhdDisk $sourceVhd
        $targetDisk = Find-VhdDisk $targetVhd
        if (-not $sourceDisk -or -not $targetDisk) {
            Write-Output "diskpart output was:"
            $diskpartOutput | ForEach-Object { "  $_" }
            Get-Disk | Format-Table Number, BusType, Size, Location -AutoSize | Out-String | Write-Output
            throw "could not find attached VHD disks"
        }
        if ([math]::Abs($sourceDisk.Size - 2GB) -gt 200MB -or [math]::Abs($targetDisk.Size - 4GB) -gt 200MB) { throw "size sanity check failed - aborting" }
        Write-Output "source disk: $($sourceDisk.Number)  target disk: $($targetDisk.Number)"

        Initialize-Disk -Number $sourceDisk.Number -PartitionStyle $Style
        if ($Style -eq 'GPT') {
            New-Partition -DiskNumber $sourceDisk.Number -GptType $msrType -Size 16MB | Out-Null
            # Sized (not UseMaximumSize) so a trailing recovery partition fits:
            # --expand must relocate that one to the disk end and grow this one
            # into the gap it leaves behind.
            $partition = New-Partition -DiskNumber $sourceDisk.Number -Size 1GB -AssignDriveLetter
            $recoveryPartition = New-Partition -DiskNumber $sourceDisk.Number -GptType $winreType -Size 300MB -AssignDriveLetter
        } else {
            $partition = New-Partition -DiskNumber $sourceDisk.Number -UseMaximumSize -IsActive -AssignDriveLetter
            $recoveryPartition = $null
        }
        $volume = Format-Volume -Partition $partition -FileSystem NTFS -NewFileSystemLabel "SRC$Style" -Confirm:$false
        $sourceLetter = $volume.DriveLetter
        Write-Output "source volume: ${sourceLetter}:"

        $random = [System.Random]::new(42)
        New-Item -ItemType Directory -Path "${sourceLetter}:\data" | Out-Null
        foreach ($i in 1..5) {
            $bytes = New-Object byte[] (10MB)
            $random.NextBytes($bytes)
            [System.IO.File]::WriteAllBytes("${sourceLetter}:\data\file$i.bin", $bytes)
        }
        $sourceHashes = Get-ChildItem "${sourceLetter}:\data" | Get-FileHash -Algorithm SHA256 | Sort-Object Path
        try { Write-VolumeCache -DriveLetter $sourceLetter } catch { }

        # Stand in for a real WinRE image: the point is that a relocated
        # partition's bytes survive the move exactly.
        $recoveryHash = $null
        if ($recoveryPartition) {
            Format-Volume -Partition $recoveryPartition -FileSystem NTFS -NewFileSystemLabel 'WINRE' -Confirm:$false | Out-Null
            Update-HostStorageCache -ErrorAction SilentlyContinue
            # Do not assume a recovery-typed partition gets a drive letter —
            # go through the same access-path fallback used for the clone.
            $recoveryPartition = Get-Partition -DiskNumber $sourceDisk.Number -PartitionNumber $recoveryPartition.PartitionNumber
            $srcRecoveryMount = Get-MountRoot $sourceDisk.Number $recoveryPartition "$Style-src-re"
            $winreDir = Join-Path $srcRecoveryMount.Root 'Recovery\WindowsRE'
            New-Item -ItemType Directory -Path $winreDir -Force | Out-Null
            $wimBytes = New-Object byte[] (32MB)
            $random.NextBytes($wimBytes)
            [System.IO.File]::WriteAllBytes((Join-Path $winreDir 'winre.wim'), $wimBytes)
            $recoveryHash = (Get-FileHash (Join-Path $winreDir 'winre.wim') -Algorithm SHA256).Hash
            if ($srcRecoveryMount.Selector -match '^[A-Za-z]$') {
                try { Write-VolumeCache -DriveLetter $srcRecoveryMount.Selector } catch { }
            }
            Write-Output "source recovery volume: $($srcRecoveryMount.Root)"
        }

        $sourceParts = Get-Partition -DiskNumber $sourceDisk.Number | Sort-Object Offset |
            Select-Object Offset, Size, Type, GptType, Guid, IsActive, MbrType
        $sourceDiskInfo = Get-Disk -Number $sourceDisk.Number

        Write-Output "--- running diskclone ($Style) ---"
        $cloneOutput = cmd /c "`"$ExePath`" clone --source $($sourceDisk.Number) --target $($targetDisk.Number) --expand --force 2>&1"
        $exitCode = $LASTEXITCODE
        $cloneOutput | ForEach-Object { "$_" }
        Write-Output "--- diskclone exit: $exitCode ---"
        Check "[$Style] clone exit code 0" ($exitCode -eq 0)
        if ($exitCode -ne 0) { throw "clone failed" }

        # ReAgent.xml pins WinRE by (disk id, byte offset), so a relocated
        # recovery partition must produce re-registration guidance — and a
        # layout with nothing relocated must NOT (no crying wolf).
        $cloneText = ($cloneOutput -join "`n")
        if ($recoveryPartition) {
            Check "[$Style] WinRE re-registration guidance printed" ($cloneText -match 'reagentc /enable')
        } else {
            Check "[$Style] no WinRE guidance when nothing relocated" ($cloneText -notmatch 'reagentc')
        }

        if ($Style -eq 'MBR') {
            $sourceSector = Read-Sector0 $sourceDisk.Number
            $targetSector = Read-Sector0 $targetDisk.Number
            $bootstrapEqual = $true
            for ($i = 0; $i -lt 440; $i++) { if ($sourceSector[$i] -ne $targetSector[$i]) { $bootstrapEqual = $false; break } }
            Check "[MBR] 440-byte bootstrap spliced" $bootstrapEqual
            $signatureEqual = $true
            for ($i = 440; $i -lt 444; $i++) { if ($sourceSector[$i] -ne $targetSector[$i]) { $signatureEqual = $false; break } }
            Check "[MBR] disk signature preserved in sector 0" $signatureEqual
            Check "[MBR] boot record 55AA" ($targetSector[510] -eq 0x55 -and $targetSector[511] -eq 0xAA)
        }

        "select vdisk file=`"$sourceVhd`"`ndetach vdisk" | diskpart | Out-Null
        Start-Sleep -Seconds 1
        Set-Disk -Number $targetDisk.Number -IsOffline $false
        Start-Sleep -Seconds 2

        $targetDiskInfo = Get-Disk -Number $targetDisk.Number
        if ($Style -eq 'GPT') {
            Check "[GPT] disk GUID preserved" ($targetDiskInfo.Guid -eq $sourceDiskInfo.Guid)
        } else {
            Check "[MBR] disk signature preserved (Get-Disk)" ($targetDiskInfo.Signature -eq $sourceDiskInfo.Signature)
        }
        $targetParts = Get-Partition -DiskNumber $targetDisk.Number | Sort-Object Offset |
            Select-Object Offset, Size, Type, GptType, Guid, IsActive, MbrType
        Check "[$Style] partition count preserved" (@($targetParts).Count -eq @($sourceParts).Count)
        for ($i = 0; $i -lt @($sourceParts).Count; $i++) {
            $src = @($sourceParts)[$i]; $tgt = @($targetParts)[$i]
            if ($Style -eq 'GPT') {
                Check "[$Style] partition $i type+guid" (
                    "$($tgt.GptType)" -eq "$($src.GptType)" -and "$($tgt.Guid)" -eq "$($src.Guid)")
                if ("$($src.GptType)" -eq $winreType) {
                    # Relocated to the disk end, same size, contents unchanged.
                    Check "[$Style] recovery partition moved toward the disk end" ($tgt.Offset -gt $src.Offset)
                    Check "[$Style] recovery partition size unchanged" ($tgt.Size -eq $src.Size)
                    Check "[$Style] recovery partition packed at the disk end" (
                        ($tgt.Offset + $tgt.Size) -gt ($targetDiskInfo.Size - 5MB))
                } else {
                    Check "[$Style] partition $i offset preserved" ($tgt.Offset -eq $src.Offset)
                }
            } else {
                Check "[$Style] partition $i offset+type+active" (
                    $tgt.Offset -eq $src.Offset -and $tgt.MbrType -eq $src.MbrType -and $tgt.IsActive -eq $src.IsActive)
            }
        }

        # The data partition is the one --expand grows; pick it by size rather
        # than position, since a trailing recovery partition now sits last.
        $srcData = @($sourceParts) | Sort-Object Size | Select-Object -Last 1
        $tgtData = @($targetParts) | Sort-Object Size | Select-Object -Last 1
        Check "[$Style] data partition expanded" ($tgtData.Size -gt $srcData.Size)
        Write-Output "data partition: $([math]::Round($srcData.Size/1MB))MB -> $([math]::Round($tgtData.Size/1MB))MB"

        Update-HostStorageCache -ErrorAction SilentlyContinue
        $dataPartition = Get-Partition -DiskNumber $targetDisk.Number | Sort-Object Size | Select-Object -Last 1
        $dataMount = Get-MountRoot $targetDisk.Number $dataPartition $Style
        $mountRoot = $dataMount.Root
        $diskpartSelector = $dataMount.Selector

        $mounted = Test-Path (Join-Path $mountRoot 'data')
        Write-Output "clone mounted at: $mountRoot"
        Check "[$Style] clone volume mounted" $mounted
        if (-not $mounted) {
            Write-Output "diagnostics: partition access paths: $($dataPartition.AccessPaths -join ', ')"
            throw "mount failed"
        }

        $targetHashes = Get-ChildItem (Join-Path $mountRoot 'data') | Get-FileHash -Algorithm SHA256 | Sort-Object Path
        Check "[$Style] file count matches" (@($targetHashes).Count -eq @($sourceHashes).Count)
        for ($i = 0; $i -lt @($sourceHashes).Count; $i++) {
            Check "[$Style] hash file$($i+1)" (@($targetHashes)[$i].Hash -eq @($sourceHashes)[$i].Hash)
        }

        # The relocated partition's payload must survive the move byte-for-byte.
        if ($recoveryHash) {
            $clonedRecovery = Get-Partition -DiskNumber $targetDisk.Number | Sort-Object Offset | Select-Object -Last 1
            $recoveryMount = Get-MountRoot $targetDisk.Number $clonedRecovery "$Style-re"
            $wimPath = Join-Path $recoveryMount.Root 'Recovery\WindowsRE\winre.wim'
            if (Test-Path $wimPath) {
                Check "[$Style] relocated recovery payload intact" (
                    (Get-FileHash $wimPath -Algorithm SHA256).Hash -eq $recoveryHash)
            } else {
                Check "[$Style] relocated recovery payload intact" $false
                Write-Output "diagnostics: recovery access paths: $($clonedRecovery.AccessPaths -join ', ')"
            }
        }

        $volumeSizeBefore = (Get-Volume -FilePath ($mountRoot + '\')).Size
        "select volume $diskpartSelector`nextend filesystem" | diskpart | Out-Null
        $volumeSizeAfter = (Get-Volume -FilePath ($mountRoot + '\')).Size
        Write-Output "volume size: $([math]::Round($volumeSizeBefore/1MB))MB -> $([math]::Round($volumeSizeAfter/1MB))MB"
        Check "[$Style] extend filesystem grew the volume" ($volumeSizeAfter -gt $volumeSizeBefore)

        $chkdskOutput = cmd /c "chkdsk $mountRoot /scan 2>&1"
        Check "[$Style] chkdsk found no problems" (($chkdskOutput -join ' ') -match 'found no problems')
    }
    catch {
        Write-Output "TEST ERROR [$Style]: $($_.Exception.Message)"
        $script:fail = $true
    }
    finally {
        foreach ($vhd in @($sourceVhd, $targetVhd)) {
            try { "select vdisk file=`"$vhd`"`ndetach vdisk" | diskpart | Out-Null } catch { }
            try { Remove-Item $vhd -Force -ErrorAction SilentlyContinue } catch { }
        }

        foreach ($tag in @($Style, "$Style-re", "$Style-src-re")) {
            try { Remove-Item (Join-Path $WorkDir "mnt-$tag") -Force -Recurse -ErrorAction SilentlyContinue } catch { }
        }
    }
}

# --compact is --expand's mirror, and needs the mirror setup: a source whose
# layout is TOO LONG for the target only because of an unallocated gap, and a
# target physically smaller than the source. The gap stands in for the space a
# user frees by shrinking their Windows volume in Disk Management; the trailing
# recovery partition stands in for what that shrink strands at the old disk end
# and what no inbox tool can move.
function Invoke-CompactRound {
    $Style = 'COMPACT'
    Write-Output "===== ROUND: $Style ====="
    $sourceVhd = Join-Path $WorkDir 'clonesrc-compact.vhdx'
    $targetVhd = Join-Path $WorkDir 'clonetgt-compact.vhdx'
    try {
        foreach ($vhd in @($sourceVhd, $targetVhd)) {
            if (Test-Path $vhd) {
                "select vdisk file=`"$vhd`"`ndetach vdisk" | diskpart | Out-Null
                Remove-Item $vhd -Force -ErrorAction SilentlyContinue
            }
        }

        # Source 4 GiB, target 2 GiB — the target is HALF the source.
        $diskpartOutput = @"
create vdisk file="$sourceVhd" maximum=4096 type=expandable
attach vdisk
create vdisk file="$targetVhd" maximum=2048 type=expandable
attach vdisk
"@ | diskpart

        $sourceDisk = Find-VhdDisk $sourceVhd
        $targetDisk = Find-VhdDisk $targetVhd
        if (-not $sourceDisk -or -not $targetDisk) {
            Write-Output "diskpart output was:"
            $diskpartOutput | ForEach-Object { "  $_" }
            throw "could not find attached VHD disks"
        }
        if ([math]::Abs($sourceDisk.Size - 4GB) -gt 200MB -or [math]::Abs($targetDisk.Size - 2GB) -gt 200MB) { throw "size sanity check failed - aborting" }
        Check "[$Style] target is smaller than the source" ($targetDisk.Size -lt $sourceDisk.Size)
        Write-Output "source disk: $($sourceDisk.Number) (4 GiB)  target disk: $($targetDisk.Number) (2 GiB)"

        Initialize-Disk -Number $sourceDisk.Number -PartitionStyle GPT
        New-Partition -DiskNumber $sourceDisk.Number -GptType $msrType -Size 16MB | Out-Null
        $partition = New-Partition -DiskNumber $sourceDisk.Number -Size 1GB -AssignDriveLetter
        # Explicit high offset leaves ~2 GiB of unallocated space behind it, so
        # the source layout ends past 3 GiB and cannot fit the 2 GiB target
        # until --compact closes that gap.
        $recoveryPartition = New-Partition -DiskNumber $sourceDisk.Number -GptType $winreType -Size 300MB -Offset 3GB
        $volume = Format-Volume -Partition $partition -FileSystem NTFS -NewFileSystemLabel 'SRCCOMPACT' -Confirm:$false
        $sourceLetter = $volume.DriveLetter

        $random = [System.Random]::new(7)
        New-Item -ItemType Directory -Path "${sourceLetter}:\data" | Out-Null
        foreach ($i in 1..5) {
            $bytes = New-Object byte[] (10MB)
            $random.NextBytes($bytes)
            [System.IO.File]::WriteAllBytes("${sourceLetter}:\data\file$i.bin", $bytes)
        }
        $sourceHashes = Get-ChildItem "${sourceLetter}:\data" | Get-FileHash -Algorithm SHA256 | Sort-Object Path
        try { Write-VolumeCache -DriveLetter $sourceLetter } catch { }

        Format-Volume -Partition $recoveryPartition -FileSystem NTFS -NewFileSystemLabel 'WINRE' -Confirm:$false | Out-Null
        Update-HostStorageCache -ErrorAction SilentlyContinue
        $recoveryPartition = Get-Partition -DiskNumber $sourceDisk.Number -PartitionNumber $recoveryPartition.PartitionNumber
        $srcRecoveryMount = Get-MountRoot $sourceDisk.Number $recoveryPartition 'compact-src-re'
        $winreDir = Join-Path $srcRecoveryMount.Root 'Recovery\WindowsRE'
        New-Item -ItemType Directory -Path $winreDir -Force | Out-Null
        $wimBytes = New-Object byte[] (32MB)
        $random.NextBytes($wimBytes)
        [System.IO.File]::WriteAllBytes((Join-Path $winreDir 'winre.wim'), $wimBytes)
        $recoveryHash = (Get-FileHash (Join-Path $winreDir 'winre.wim') -Algorithm SHA256).Hash
        if ($srcRecoveryMount.Selector -match '^[A-Za-z]$') {
            try { Write-VolumeCache -DriveLetter $srcRecoveryMount.Selector } catch { }
        }

        $sourceParts = Get-Partition -DiskNumber $sourceDisk.Number | Sort-Object Offset |
            Select-Object Offset, Size, Type, GptType, Guid
        $sourceDiskInfo = Get-Disk -Number $sourceDisk.Number
        $srcRecovery = @($sourceParts) | Where-Object { "$($_.GptType)" -eq $winreType } | Select-Object -First 1
        $srcData = @($sourceParts) | Sort-Object Size | Select-Object -Last 1

        # 1. Without --compact the layout does not fit, and the refusal must say
        #    so in terms the user can act on: name the flag, and show the gap.
        Write-Output "--- diskclone WITHOUT --compact (expect refusal) ---"
        $refusalOutput = cmd /c "`"$ExePath`" clone --source $($sourceDisk.Number) --target $($targetDisk.Number) --dry-run 2>&1"
        $refusalExit = $LASTEXITCODE
        $refusalOutput | ForEach-Object { "$_" }
        $refusalText = ($refusalOutput -join "`n")
        Check "[$Style] oversized layout is refused" ($refusalExit -ne 0)
        Check "[$Style] refusal names --compact as the remedy" ($refusalText -match '--compact')
        Check "[$Style] refusal reports reclaimable unallocated space" ($refusalText -match 'unallocated space')
        Check "[$Style] refusal shows the partition table" ($refusalText -match 'Ends at')
        Check "[$Style] refusal shows each partition's starting offset" ($refusalText -match 'Starts at')
        # Console output must stay ASCII: a non-ASCII character in a wide string
        # literal survives the compiler but not the console code page, and lands
        # in front of the user as mojibake in the one message they most need to
        # read. Caught exactly that way once already.
        Check "[$Style] refusal output is pure ASCII" (
            -not ($refusalText.ToCharArray() | Where-Object { [int]$_ -gt 126 }))

        # 2. With --compact it fits. --new-ids is deliberately NOT used: this
        #    must work in the identity-preserving mode too.
        Write-Output "--- diskclone WITH --compact ---"
        $cloneOutput = cmd /c "`"$ExePath`" clone --source $($sourceDisk.Number) --target $($targetDisk.Number) --compact --force 2>&1"
        $exitCode = $LASTEXITCODE
        $cloneOutput | ForEach-Object { "$_" }
        Write-Output "--- diskclone exit: $exitCode ---"
        Check "[$Style] clone exit code 0" ($exitCode -eq 0)
        if ($exitCode -ne 0) { throw "compact clone failed" }
        Check "[$Style] WinRE re-registration guidance printed" (($cloneOutput -join "`n") -match 'reagentc')

        "select vdisk file=`"$sourceVhd`"`ndetach vdisk" | diskpart | Out-Null
        Start-Sleep -Seconds 1
        Set-Disk -Number $targetDisk.Number -IsOffline $false
        Start-Sleep -Seconds 2

        $targetDiskInfo = Get-Disk -Number $targetDisk.Number
        Check "[$Style] disk GUID preserved" ($targetDiskInfo.Guid -eq $sourceDiskInfo.Guid)
        $targetParts = Get-Partition -DiskNumber $targetDisk.Number | Sort-Object Offset |
            Select-Object Offset, Size, Type, GptType, Guid
        Check "[$Style] partition count preserved" (@($targetParts).Count -eq @($sourceParts).Count)

        $tgtRecovery = @($targetParts) | Where-Object { "$($_.GptType)" -eq $winreType } | Select-Object -First 1
        $tgtData = @($targetParts) | Sort-Object Size | Select-Object -Last 1

        # The anchor and everything ahead of it must not have moved, and NOTHING
        # may change length — --compact rewrites the table, never a filesystem.
        Check "[$Style] anchor partition offset unchanged" ($tgtData.Offset -eq $srcData.Offset)
        Check "[$Style] anchor partition size unchanged" ($tgtData.Size -eq $srcData.Size)
        Check "[$Style] recovery partition size unchanged" ($tgtRecovery.Size -eq $srcRecovery.Size)
        Check "[$Style] recovery partition GUID preserved" ("$($tgtRecovery.Guid)" -eq "$($srcRecovery.Guid)")
        Check "[$Style] recovery partition moved DOWN" ($tgtRecovery.Offset -lt $srcRecovery.Offset)

        # Packed against the anchor: the gap is closed to within one alignment unit.
        $anchorEnd = $tgtData.Offset + $tgtData.Size
        $packingSlack = $tgtRecovery.Offset - $anchorEnd
        Write-Output "packing slack: $packingSlack bytes (anchor ends $anchorEnd, recovery starts $($tgtRecovery.Offset))"
        Check "[$Style] recovery packed against the anchor" ($packingSlack -ge 0 -and $packingSlack -lt 1MB)
        Check "[$Style] whole layout fits the smaller target" (
            ($tgtRecovery.Offset + $tgtRecovery.Size) -le $targetDiskInfo.Size)

        Update-HostStorageCache -ErrorAction SilentlyContinue
        $dataPartition = Get-Partition -DiskNumber $targetDisk.Number | Sort-Object Size | Select-Object -Last 1
        $dataMount = Get-MountRoot $targetDisk.Number $dataPartition 'compact'
        $mountRoot = $dataMount.Root
        $mounted = Test-Path (Join-Path $mountRoot 'data')
        Check "[$Style] clone volume mounted" $mounted
        if (-not $mounted) { throw "mount failed" }

        $targetHashes = Get-ChildItem (Join-Path $mountRoot 'data') | Get-FileHash -Algorithm SHA256 | Sort-Object Path
        Check "[$Style] file count matches" (@($targetHashes).Count -eq @($sourceHashes).Count)
        for ($i = 0; $i -lt @($sourceHashes).Count; $i++) {
            Check "[$Style] hash file$($i+1)" (@($targetHashes)[$i].Hash -eq @($sourceHashes)[$i].Hash)
        }

        $clonedRecovery = Get-Partition -DiskNumber $targetDisk.Number | Sort-Object Offset | Select-Object -Last 1
        $recoveryMount = Get-MountRoot $targetDisk.Number $clonedRecovery 'compact-re'
        $wimPath = Join-Path $recoveryMount.Root 'Recovery\WindowsRE\winre.wim'
        if (Test-Path $wimPath) {
            Check "[$Style] packed recovery payload intact" (
                (Get-FileHash $wimPath -Algorithm SHA256).Hash -eq $recoveryHash)
        } else {
            Check "[$Style] packed recovery payload intact" $false
            Write-Output "diagnostics: recovery access paths: $($clonedRecovery.AccessPaths -join ', ')"
        }

        $chkdskOutput = cmd /c "chkdsk $mountRoot /scan 2>&1"
        Check "[$Style] chkdsk found no problems" (($chkdskOutput -join ' ') -match 'found no problems')
        $chkdskRecovery = cmd /c "chkdsk $($recoveryMount.Root) /scan 2>&1"
        Check "[$Style] chkdsk clean on the moved recovery volume" (($chkdskRecovery -join ' ') -match 'found no problems')
    }
    catch {
        Write-Output "TEST ERROR [$Style]: $($_.Exception.Message)"
        $script:fail = $true
    }
    finally {
        foreach ($vhd in @($sourceVhd, $targetVhd)) {
            try { "select vdisk file=`"$vhd`"`ndetach vdisk" | diskpart | Out-Null } catch { }
            try { Remove-Item $vhd -Force -ErrorAction SilentlyContinue } catch { }
        }

        foreach ($tag in @('compact', 'compact-re', 'compact-src-re')) {
            try { Remove-Item (Join-Path $WorkDir "mnt-$tag") -Force -Recurse -ErrorAction SilentlyContinue } catch { }
        }
    }
}

# The case --compact CANNOT rescue: the Windows partition alone is larger than
# the target, so no amount of relocation helps and only a filesystem shrink on
# the source would. Nothing destructive runs - the refusal happens during
# planning - so this round is a pure --dry-run. It exists to cover the shrink
# diagnostic (QueryVolumeAllocationTail), which the COMPACT round never reaches
# because there --compact does fit.
function Invoke-ShrinkAdviceRound {
    $Style = 'SHRINKADVICE'
    Write-Output "===== ROUND: $Style ====="
    $sourceVhd = Join-Path $WorkDir 'clonesrc-shrink.vhdx'
    $targetVhd = Join-Path $WorkDir 'clonetgt-shrink.vhdx'
    $tinyVhd   = Join-Path $WorkDir 'clonetgt-tiny.vhdx'
    try {
        foreach ($vhd in @($sourceVhd, $targetVhd, $tinyVhd)) {
            if (Test-Path $vhd) {
                "select vdisk file=`"$vhd`"`ndetach vdisk" | diskpart | Out-Null
                Remove-Item $vhd -Force -ErrorAction SilentlyContinue
            }
        }
        @"
create vdisk file="$sourceVhd" maximum=4096 type=expandable
attach vdisk
create vdisk file="$targetVhd" maximum=2048 type=expandable
attach vdisk
"@ | diskpart | Out-Null

        $sourceDisk = Find-VhdDisk $sourceVhd
        $targetDisk = Find-VhdDisk $targetVhd
        if (-not $sourceDisk -or -not $targetDisk) { throw "could not find attached VHD disks" }

        Initialize-Disk -Number $sourceDisk.Number -PartitionStyle GPT
        New-Partition -DiskNumber $sourceDisk.Number -GptType $msrType -Size 16MB | Out-Null
        # 3 GiB of Windows partition cannot fit a 2 GiB target no matter how it
        # is packed, so the refusal must fall through to the shrink advice. The
        # extra 512 KiB is deliberate: it makes the required shrink a non-whole
        # number of MiB, which is the case where printing a truncated
        # "shrink desired=" leaves the partition just too big to fit.
        $partition = New-Partition -DiskNumber $sourceDisk.Number -Size (3GB + 512KB) -AssignDriveLetter
        $volume = Format-Volume -Partition $partition -FileSystem NTFS -NewFileSystemLabel 'SRCSHRINK' -Confirm:$false
        $sourceLetter = $volume.DriveLetter

        # Write a file, then force allocation high in the volume so the shrink
        # floor is a real measurement rather than trivially zero.
        New-Item -ItemType Directory -Path "${sourceLetter}:\data" | Out-Null
        $bytes = New-Object byte[] (200MB)
        [System.Random]::new(11).NextBytes($bytes)
        [System.IO.File]::WriteAllBytes("${sourceLetter}:\data\bulk.bin", $bytes)

        # Plant stand-ins for the files NTFS refuses to relocate. diskclone
        # finds these with GetFileAttributesEx, which stats purely by name, so
        # ordinary files of the right names exercise the real lookup, sizing and
        # totalling path. swapfile.sys is deliberately NOT planted: its absence
        # must keep it out of the report.
        [System.IO.File]::WriteAllBytes("${sourceLetter}:\hiberfil.sys", (New-Object byte[] (64MB)))
        [System.IO.File]::WriteAllBytes("${sourceLetter}:\pagefile.sys", (New-Object byte[] (128MB)))
        try { Write-VolumeCache -DriveLetter $sourceLetter } catch { }

        Write-Output "--- diskclone --compact --dry-run (expect refusal with shrink advice) ---"
        $out = cmd /c "`"$ExePath`" clone --source $($sourceDisk.Number) --target $($targetDisk.Number) --compact --dry-run 2>&1"
        $exit = $LASTEXITCODE
        $out | ForEach-Object { "$_" }
        $text = ($out -join "`n")

        Check "[$Style] refused even with --compact" ($exit -ne 0)
        Check "[$Style] refusal is pure ASCII" (-not ($text.ToCharArray() | Where-Object { [int]$_ -gt 126 }))
        Check "[$Style] names the Windows partition as the blocker" ($text -match 'Windows partition \(')
        Check "[$Style] gives Disk Management / diskpart steps" ($text -match 'Shrink Volume' -and $text -match 'shrink desired=')
        # The diagnostic under test: a real bitmap-derived allocation ceiling.
        # Here it lands BELOW the requirement, so the tool must say the shrink
        # has nothing to relocate rather than emit a pointless fsutil command.
        Check "[$Style] reports a bitmap-derived allocation ceiling" ($text -match 'Allocation ceiling')
        Check "[$Style] says the shrink should succeed outright" ($text -match 'should succeed outright')
        Check "[$Style] no fsutil hint when the ceiling is already low enough" (
            $text -notmatch 'fsutil volume querycluster')
        # The highest allocated cluster is NOT by itself a hard floor - NTFS
        # relocates ordinary files during a shrink as a matter of course.
        # Claiming otherwise talks users out of shrinks that would have worked
        # (seen for real: the cluster at the top of a 1.8 TiB volume was a
        # VS Code extension bundle), so that wording must never come back.
        Check "[$Style] never claims the shrink cannot reach the target" (
            $text -notmatch 'will not\s+reach it')
        # The immovable-file report: names, real sizes, a total, and the two
        # commands that actually remove them. This is what turns "1.4 TiB free
        # but Windows only offers 600 GiB" into something a user can act on.
        # Scope these to the table itself. The advice prose below it mentions
        # swapfile.sys legitimately ("removes pagefile.sys and swapfile.sys"),
        # so a whole-output search cannot tell "absent, correctly unlisted" from
        # "present and listed" - and would let the size checks match anywhere.
        $tableMatch = [regex]::Match($text, '(?s)Immovable files on that volume(.*?)Removing them before the shrink')
        Check "[$Style] immovable-file table present" $tableMatch.Success
        if ($tableMatch.Success) {
            $table = $tableMatch.Groups[1].Value
            Check "[$Style] lists hiberfil.sys with its size" ($table -match 'hiberfil\.sys\s+64\.0 MiB')
            Check "[$Style] lists pagefile.sys with its size" ($table -match 'pagefile\.sys\s+128\.0 MiB')
            Check "[$Style] totals the immovable files" ($table -match 'total\s+192\.0 MiB')
            Check "[$Style] omits absent swapfile.sys from the table" ($table -notmatch 'swapfile\.sys')
        }
        Check "[$Style] gives the hibernation command" ($text -match 'powercfg /h off')
        Check "[$Style] gives the pagefile dialog path" ($text -match 'sysdm\.cpl' -and $text -match 'No paging file')
        Check "[$Style] says to reboot before shrinking" ($text -match 'REBOOT')
        Check "[$Style] names shadow-copy storage as the third culprit" ($text -match 'vssadmin list shadowstorage')

        Check "[$Style] nothing was written to the target" (
            (Get-Disk -Number $targetDisk.Number).PartitionStyle -eq 'RAW')

        # Force the OTHER floor branch. Against a target this small the shrink
        # floor necessarily sits ABOVE what is needed, which is what emits the
        # fsutil command. That command is then RUN: a hint the user cannot paste
        # is worse than no hint, and only executing it proves the volume
        # spelling is right (the trailing-backslash GUID form the volume APIs
        # hand back is exactly the one fsutil rejects).
        @"
create vdisk file="$tinyVhd" maximum=512 type=expandable
attach vdisk
"@ | diskpart | Out-Null
        $tinyDisk = Find-VhdDisk $tinyVhd
        if (-not $tinyDisk) { throw "could not attach the tiny target VHD" }

        Write-Output "--- diskclone --compact --dry-run against a 512 MiB target ---"
        $tinyOut = cmd /c "`"$ExePath`" clone --source $($sourceDisk.Number) --target $($tinyDisk.Number) --compact --dry-run 2>&1"
        $tinyOut | ForEach-Object { "$_" }
        $tinyText = ($tinyOut -join "`n")

        Check "[$Style] tiny target reports the ceiling as too high" (
            $tinyText -match 'Allocation ceiling' -and $tinyText -match 'above the')
        Check "[$Style] tiny target does not prejudge the outcome" ($tinyText -notmatch 'will not\s+reach it')
        Check "[$Style] explains movable vs immovable at that cluster" (
            $tinyText -match 'an ordinary file' -and $tinyText -match 'immovable')
        $hint = [regex]::Match($tinyText, 'fsutil volume querycluster \S+ 0x[0-9a-f]+').Value
        Check "[$Style] fsutil hint emitted" ($hint -ne '')
        Check "[$Style] fsutil volume argument has no trailing backslash" (
            $tinyText -notmatch 'querycluster \S*\\ 0x')
        Check "[$Style] fsutil hint names a drive letter or device path" (
            $tinyText -match 'querycluster ([A-Za-z]:|\\\\\?\\Volume\{[0-9a-fA-F-]+\}) 0x[0-9a-f]+')
        if ($hint) {
            $hintOut = (cmd /c "$hint 2>&1") -join ' '
            Write-Output "fsutil said: $hintOut"
            Check "[$Style] emitted fsutil command actually runs" (
                $hintOut -notmatch 'syntax is incorrect' -and
                $hintOut -notmatch 'A local NTFS volume is required' -and
                $hintOut -notmatch 'Invalid parameter')
        }

        # Last, because it changes the source: follow the advice EXACTLY. Shrink
        # by the printed diskpart amount, re-run, and the same target must now
        # be accepted. Advice that is off by a fraction of a MiB sends the user
        # round the loop again for no visible reason.
        $desired = [regex]::Match($text, 'shrink desired=(\d+)')
        Check "[$Style] diskpart amount is a number" $desired.Success
        if ($desired.Success) {
            $shrinkMiB = [uint64]$desired.Groups[1].Value
            $current = Get-Partition -DriveLetter $sourceLetter
            Resize-Partition -DriveLetter $sourceLetter -Size ($current.Size - $shrinkMiB * 1MB)
            Write-Output "shrank source by $shrinkMiB MiB as advised"

            Write-Output "--- diskclone --compact --dry-run after following the advice ---"
            $retryOut = cmd /c "`"$ExePath`" clone --source $($sourceDisk.Number) --target $($targetDisk.Number) --compact --dry-run 2>&1"
            $retryExit = $LASTEXITCODE
            $retryOut | ForEach-Object { "$_" }
            Check "[$Style] following the advice exactly makes the clone fit" ($retryExit -eq 0)
        }
    }
    catch {
        Write-Output "TEST ERROR [$Style]: $($_.Exception.Message)"
        $script:fail = $true
    }
    finally {
        foreach ($vhd in @($sourceVhd, $targetVhd, $tinyVhd)) {
            try { "select vdisk file=`"$vhd`"`ndetach vdisk" | diskpart | Out-Null } catch { }
            try { Remove-Item $vhd -Force -ErrorAction SilentlyContinue } catch { }
        }
    }
}

Invoke-CloneRound 'GPT'
Invoke-CloneRound 'MBR'
Invoke-CompactRound
Invoke-ShrinkAdviceRound
if ($script:fail) { Write-Output 'RESULT: FAIL'; exit 1 } else { Write-Output 'RESULT: PASS'; exit 0 }
