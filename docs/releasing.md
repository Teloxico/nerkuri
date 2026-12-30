# Preparing a Nerkuri release

Use [Native builds](https://github.com/Teloxico/nerkuri/actions/workflows/native.yml) on `main`. Regular builds need no signing credentials. Keep both manual options off for an unsigned portable build and a Store preview. Neither option publishes a release, enrolls an account or submits an app to Microsoft.

## Choose the files to publish

1. Review the commit and dependency changes. Check that tests passed on Windows, Linux and both Mac targets. Intel Mac is cross-built on Apple silicon.
2. From the completed run, download **Verified-downloads**. Extract that outer container once. It holds four portable archives and `SHA256SUMS.txt`. The archives inside are the downloads. Keep their names and contents unchanged.
3. [Verify the attestations](../CODE_SIGNING.md) for all five files against the run's commit. On Linux, `sha256sum --check SHA256SUMS.txt` checks the four archives. Test the actual downloads on clean systems. Never substitute an intermediate build, signing input or Store preview.
4. Tag the exact tested commit. Include the full commit hash, platform signing status, [privacy policy](../PRIVACY.md) and [code signing policy](../CODE_SIGNING.md) in the release notes. Upload the five files, then download and verify them again. A failed signing request must be investigated before distributing a build.

## Microsoft Store

The workflow uses Microsoft's Windows SDK to validate, pack and unpack a desktop MSIX. It checks every file against the staged copy. **Store-x64-unsigned** is a separate artifact. Its MSIX has a GitHub attestation you can [verify](../CODE_SIGNING.md) before uploading to Partner Center. Its default `-preview.msix` uses a local identity. Keep it out of public downloads.

For a local preview, use PowerShell 7.3 or later with a Windows SDK installed. Start at the repository root with a fresh [Windows install directory and the verified PresentMon helper](build.md#windows-frame-capture). Choose an empty output folder. The script will not overwrite a previous package.

```powershell
./packaging/windows/New-StorePackage.ps1 -Directory build/portable -OutputDirectory build/store
```

If necessary, pass `-MakeAppx` with the absolute path to the SDK's x64 MakeAppx.exe. The package version follows the three-part CMake project version with a final zero. Increase the project version before each Store update.

### Prepare a submission

Reserve **Nerkuri** in [Partner Center](https://storedeveloper.microsoft.com/). Check the [submission checklist](https://learn.microsoft.com/en-us/windows/apps/publish/store-readiness-checklist). Enter the three **Product identity** values exactly, including capitalization.

| Partner Center | Repository variable | Local script parameter |
| --- | --- | --- |
| Package/Identity/Name | `STORE_IDENTITY_NAME` | `-IdentityName` |
| Package/Identity/Publisher | `STORE_PUBLISHER` | `-Publisher` |
| Package/Properties/PublisherDisplayName | `STORE_PUBLISHER_DISPLAY_NAME` | `-PublisherDisplayName` |

Set all three variables and select **Use the assigned Partner Center identity** when running the workflow, or pass all three parameters locally. If the reserved display name differs, update both the manifest and the artwork before submission. Use the [public privacy policy URL](https://github.com/Teloxico/nerkuri/blob/main/PRIVACY.md). Confirm Store analytics and error-report settings, update disclosures for any publisher data you accept, and complete the support, accessibility, screenshot and age-rating fields.

**Capability explanation for certification.** Nerkuri is a native desktop app. It uses `runFullTrust` to read process, hardware and network information available to the signed-in user, render a floating desktop window and launch the local frame timing helper on request. Within existing user permissions, users can adjust priority, processor affinity and EcoQoS, create automation rules and confirm termination of a process or its tree. Nerkuri requests no administrator privileges. Packaged installations can read available TCP counters and cannot turn them on with `--enable-estats`. Frame timing requires existing trace access. System readings still work without it.

Before submitting, test through an authorized signing and installation channel on a clean Windows account. Run the Windows App Certification Kit. Check that only Nerkuri appears in Start, its taskbar icon groups correctly, and `nerkuri-cli.exe --help` and `nerkuri-recorder.exe --help` work from another directory. Use disposable test processes to check priority, affinity, EcoQoS, automation and termination prompts. Test the HUD with and without trace access, user-selected vault paths, upgrades, uninstall and preservation of user-owned files. Use official certification results to resolve any capability concerns. Do not disable signature checks or distribute a test certificate.

## SignPath for portable Windows executables

[Apply to the Foundation](https://signpath.org/apply) after reviewing [the terms](https://signpath.org/terms). Describe the local checks for unsigned processes with listening sockets and the user-started connection test. Ask the Foundation to confirm eligibility. Provide evidence of actual use, the project license, build and release links, reviewer and approver roles and the two policies. Confirm the license of every dependency. Only publish their required credit once accepted.

After approval, configure the [GitHub integration](https://docs.signpath.io/trusted-build-systems/github) and import [signpath.xml](../packaging/windows/signpath.xml). Require a trusted GitHub-hosted build of this repository on `main` and manual approval for every production request. The configuration checks the three filenames, publisher metadata and version. The workflow passes the version from the built files after comparing it with CMake. The outer archive is GitHub's normal artifact ZIP. Its root contains only the three Nerkuri executables.

The [signpath environment](https://github.com/Teloxico/nerkuri/settings/environments) restricts deployments to the `main` branch and requires approval from Teloxico. Retain these restrictions and protect branch and workflow changes. Confirm these controls **before** adding the secret. An environment name alone supplies no protection.

| Kind | Environment entries |
| --- | --- |
| Secret | `SIGNPATH_API_TOKEN` for the signing request submitter only |
| Variables | `SIGNPATH_ORGANIZATION_ID`, `SIGNPATH_PROJECT_SLUG`, `SIGNPATH_POLICY_SLUG`, `SIGNPATH_CONFIGURATION_SLUG` |

Select **Request production signatures** on a manual main-branch run. Review the revision and the three inputs in SignPath before approving. The job allows 55 minutes for completion. It requires timestamped Authenticode signatures from SignPath Foundation and compares each Windows image digest with the input to signing. It checks Intel's signature and pinned hash independently. Complete an approved end-to-end test before announcing signed builds.

## Removal

Exit the dashboard and stop any running recorder. Delete an extracted portable directory or uninstall a Store installation through Windows **Installed apps**. Remove any shortcuts or startup tasks you created. Handle saved vaults and plaintext exports separately as described in [Privacy](../PRIVACY.md).
