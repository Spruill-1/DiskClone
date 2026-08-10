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
# Requires elevation (the tool itself demands it); GitHub Actions Windows
# runners already run elevated. Exit code 0 = all assertions passed.

param(
    [string]$ExePath = (Join-Path $PSScriptRoot '..\x64\Release\diskclone.exe'),
    [string]$WorkDir = $null
)

$ErrorActionPreference = 'Stop'
$ExePath = (Resolve-Path $ExePath).Path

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

Invoke-CloneRound 'GPT'
Invoke-CloneRound 'MBR'
if ($script:fail) { Write-Output 'RESULT: FAIL'; exit 1 } else { Write-Output 'RESULT: PASS'; exit 0 }
