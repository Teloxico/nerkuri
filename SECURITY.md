# Reporting a problem

For a routine bug, include the Nerkuri version, what you clicked or ran, what you expected and what happened. Replace paths, account names and addresses with placeholders.

To make a short report from the extracted folder, run `./nerkuri-cli --report .` or `.\nerkuri-cli.exe --report .` on Windows. Inspect the new Markdown file before sharing it. It lists coarse resource levels, issue codes and a trigger category. It doesn't upload anything. A new CLI process takes its own snapshot and can't recover an incident from an earlier desktop session.

**Keep vault files, keys, passwords, raw snapshots, network addresses, screenshots of personal data and crash dumps private.** Never attach the output of `--no-anonymize`. It contains detailed diagnostics.

For a suspected security flaw, use GitHub's **Report a vulnerability** option if available. Otherwise, ask for a private reporting channel without posting the fault details, data or reproduction steps publicly.

## Protect your recording

- Keep a copy of the reader key and its passphrase. Losing either can make the history unreadable.
- Store the public pin and a recent verification receipt separately. A valid older copy of a vault can pass verification unless you compare it with an independent receipt.
- Treat exported files as plaintext. Check the output directory after an interrupted export.
- A person controlling the computer or recorder account could observe live readings or alter them before encryption. Anyone with the writer key could sign new records. Encryption alone cannot establish the accuracy of the original readings.

See [security and recovery](RECORDER.md#security-and-recovery) for archive behavior, backup precautions and limits.
