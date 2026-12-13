# Contributing to DelegateMQ

Bug reports, fixes, new ports and transports are welcome.

## Branches

- **Open pull requests against `develop`, not `master`.** `master` holds the latest release and changes only when a new version is released; GitHub offers `master` by default, so change the base branch when you open the PR.
- Work on a branch named after the issue: `feature/<issue>-<short-name>` or `fix/<issue>-<short-name>`.
- **Link the issue:** end the commit message with `Closes #<issue>` (one keyword per issue: `Closes #20, closes #21`), and put the same line in the pull request description. The issue closes when the release carrying your change reaches `master`, not when the PR merges into `develop`.
- For anything beyond a small fix, open an issue first so the approach can be agreed before you write the code.

## Before you open a pull request

- **Library code** (`src/delegate-mq/`) runs on microcontrollers and RTOSes, so it follows stricter rules than application code: no heap containers, no iostreams, every failure reported. They're listed in [CLAUDE.md](../CLAUDE.md) under "Library rules". Run `python scripts/check_rules.py` to check most of them.
- **Samples, tests and tools** are application code and follow [docs/APP-GUIDE.md](../docs/APP-GUIDE.md).
- Build and run the unit tests on your platform ([docs/BUILD.md](../docs/BUILD.md)). A change to an RTOS port or to timing-sensitive code should say which targets it was run on.
- A change users can see (API, default, config macro, error code) gets an entry under `[Unreleased]` in [CHANGELOG.md](../CHANGELOG.md).

## Review and merge

CI runs on every pull request: desktop builds with unit tests and sanitizers, embedded cross-compiles and PlatformIO builds. A pull request merges only when every check passes, as a merge commit.

## Reporting bugs

Use the bug report form. Several common mistakes fail silently and look like library bugs; the form lists them, and the [Application guide](../docs/APP-GUIDE.md) explains each one.
