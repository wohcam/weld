# Security

weld applies patches that may come from anywhere, so a flaw in how it reads them matters. Thank you for reporting one.

## Report a vulnerability

Report it privately, through GitHub: on the repository's **Security** tab choose **Report a vulnerability**
(<https://github.com/wohcam/weld/security/advisories/new>). Do not open a public issue, discussion or pull request
for it. Include:

- the weld version or commit, the system and the compiler;
- the patch, file or folder that shows it, or a script that makes it, and the command or call that runs it;
- what happens, and what you expected.

You will get an answer in the advisory. Once a fix is ready it ships in a patch release, and the advisory is published
with it, crediting you unless you ask otherwise.

## What counts

Anything where a patch, an old file or a folder, however made, makes weld:

- read or write outside the memory it owns, crash, or run without end;
- allocate more than `ApplyOptions::memory_limit`, or write more than the new size a patch states;
- write outside its output file or the folder it updates, or follow a link out of it;
- report success for a new file whose bytes do not match the hashes the patch states.

Not a vulnerability: that weld applies a patch someone made up. weld checks that a patch rebuilds what the patch says,
not where the patch came from; authenticate patches before applying them (see
[Safety](docs/explanation/safety.md)). Nor is `DiffOptions::memory_budget`, which is a target, not a limit.

## Supported versions

| Version | Fixes |
|---|---|
| 1.0.x | Yes |
| Before 1.0 | No |

Fixes go into the latest 1.x minor release.
