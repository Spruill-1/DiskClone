# winget packaging

Templates for the [microsoft/winget-pkgs](https://github.com/microsoft/winget-pkgs)
submission. `render.ps1` fills in the version, release date, and per-architecture
SHA-256, and the release workflow runs it automatically and attaches the result
to the GitHub release as `winget-manifests.zip`.

## One-time decisions baked in here

| Field | Value | Note |
|---|---|---|
| `PackageIdentifier` | `Spruill-1.DiskClone` | The publisher half is the GitHub handle, matching every URL in the manifests (`PublisherUrl`, `PackageUrl`, `InstallerUrl`). winget-pkgs moderators check that the publisher plausibly owns the source, so keeping one name across the identifier and the URLs makes that immediate. Changing it means renaming all three template files, `$identifier` in `render.ps1`, and the submission path below. |
| `PortableCommandAlias` | `diskclone` | The name added to `PATH`. |
| `ManifestVersion` | `1.6.0` | Verified against a live published portable-zip manifest. Zip + portable support landed in 1.5.0/1.6.0, so nothing needed is missing; the newest schema at time of writing is 1.28.0. `wingetcreate` will emit a newer version if you regenerate, which is fine. |

## Submitting

The **first** submission creates the package. Either PR the rendered manifests
by hand, or let `wingetcreate` build them interactively (it picks a current
schema version and validates as it goes):

```
winget install Microsoft.WingetCreate
wingetcreate new https://github.com/Spruill-1/DiskClone/releases/download/v1.0.0/diskclone-1.0.0-x64.zip
```

**Subsequent** releases are a version bump. Download `winget-manifests.zip` from
the release, validate, and PR into
`manifests/s/Spruill-1/DiskClone/<version>/` — or automate it:

```
wingetcreate update Spruill-1.DiskClone --version 1.1.0 --submit ^
  --urls https://github.com/Spruill-1/DiskClone/releases/download/v1.1.0/diskclone-1.1.0-x64.zip ^
         https://github.com/Spruill-1/DiskClone/releases/download/v1.1.0/diskclone-1.1.0-arm64.zip
```

`--submit` needs a GitHub token with permission to fork and PR. That token is
deliberately **not** wired into the release workflow: submission stays a manual
step so a bad tag cannot auto-propagate into the public repository.

## Before submitting, always

```
winget validate --manifest <folder>
winget install --manifest <folder>
```

The second one installs locally from the manifest and is the only way to catch a
wrong `RelativeFilePath` — that path depends on the archive's internal layout,
which `Compress-Archive` decides. Today the release zips are built from a single
file, so `diskclone.exe` sits at the archive root. If the packaging step ever
starts including a folder, this path changes and validation alone will not
notice.

## Expected behavior once published

`winget install Spruill-1.DiskClone` places a shim in
`%LOCALAPPDATA%\Microsoft\WinGet\Links`, which is on `PATH`. Because
`src/app.manifest` requests `requireAdministrator`, **every** invocation
UAC-prompts — including read-only ones like `diskclone list`. That is expected
and documented in the main README; the PowerShell completer avoids it by
querying WMI rather than shelling out to `diskclone`.
