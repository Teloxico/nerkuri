# Verifying Nerkuri downloads

Download Nerkuri from [GitHub Releases](https://github.com/Teloxico/nerkuri/releases). Check the **archive you downloaded** before extracting it. If the name, digest, build or publisher is unexpected, stop and [report the discrepancy](SECURITY.md).

## What is signed today

The [first 1.2 beta](https://github.com/Teloxico/nerkuri/releases/tag/v1.2.0-beta.1) predates build attestations. Compare it with the SHA-256 values on its release page. A checksum can detect a damaged download. A replacement of both the file and its published checksum can defeat this check.

- The three Windows programs in that beta have no Authenticode signature. Intel signs its own optional PresentMon helper. That signature covers only the helper.
- The Mac app has an ad hoc signature. Both Mac packages lack Developer ID signing and notarization.
- Linux downloads have no distribution package signature.

## Verify an attested build

For builds that include GitHub build provenance, install the [GitHub CLI](https://cli.github.com/) and run this command in the download directory. Replace the filename for Linux, Mac, `SHA256SUMS.txt` or a Store upload package.

```sh
gh attestation verify Nerkuri-Windows-x64.zip --repo Teloxico/nerkuri --signer-workflow Teloxico/nerkuri/.github/workflows/native.yml --source-ref refs/heads/main --deny-self-hosted-runners
```

Compare the source commit with the one listed for the release. To require an exact commit, add `--source-digest` followed by its full commit hash. A valid attestation identifies the workflow, source and file contents. A development build can also have provenance. Check that the release page lists the same file and revision. Windows and macOS have separate publisher checks.

## Signing policy

[Teloxico](https://github.com/Teloxico) is the project author, reviewer and release signing approver. Changes from other authors require maintainer review before signing. A maintainer must verify the source revision, build logs, test results, dependencies and files to be distributed. All project team members must use multifactor authentication on both GitHub and SignPath. Each request for a production Windows signature requires explicit approval in the signing service.

The [build workflow](https://github.com/Teloxico/nerkuri/blob/main/.github/workflows/native.yml) runs tests on GitHub-hosted machines. Only builds from the project's main branch qualify for project attestations. Pull requests do not receive signing credentials or permission to publish attestations. The workflow generates checksums and provenance after packaging. Release files must be copied unchanged from the verified output.

The Windows signing integration is optional and awaits external approval. No signing partnership is claimed. Only `Nerkuri.exe`, `nerkuri-cli.exe` and `nerkuri-recorder.exe` with matching Nerkuri version information are eligible. The workflow excludes third-party programs and arbitrary uploads. An invalid publisher, missing timestamp or mismatch between the submitted and returned Windows image digests blocks the verified download set. Intel's helper must match its [pinned digest](https://github.com/Teloxico/nerkuri/blob/main/docs/build.md#windows-frame-capture).

A Microsoft Store submission would use a separate MSIX package and Microsoft's certification process. A local preview MSIX has no trusted signature. A Store signature does not extend to a portable ZIP.

If a signing credential or build is suspected of compromise, suspend signing, revoke affected access, notify the signing provider and identify affected hashes in the release notes. Publish corrected builds under a new version after review. See the [privacy policy](PRIVACY.md) for data handling.
