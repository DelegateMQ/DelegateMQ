---
name: dmq-release
description: "Releasing a new DelegateMQ version, start to finish. Use when cutting a release, bumping the version, tagging, writing GitHub release notes, or publishing to the PlatformIO registry: the version number, every file that carries it, the changelog, checks, the release PR, tag, GitHub release, PlatformIO publish and what to verify afterwards."
---

# Releasing DelegateMQ

Branches: one `feature/<issue>-<name>` branch per GitHub issue, merged by PR into `develop`; `master` changes only through the release PR from `develop` (rulesets on both enforce PR-only with green CI). An issue's commit ends with `Closes #<n>` (one keyword per issue), and its PR description repeats it: GitHub acts on keywords only on the default branch, so the issue closes when the release merges into `master`. Git rules are in the workspace `CLAUDE.md` (`C:\Projects\Software\CLAUDE.md`); load the user-level `pio-publish` skill for the PlatformIO tools. Ask before each outward step (push, PR merge, tag push, GitHub release, `pio pkg publish`): the user may want to do it, or wait.

## 1. Pick the version (semver)

- Read `CHANGELOG.md` `[Unreleased]`. Any entry marked **Breaking**, or anything an existing application has to change to compile or keep working (include paths, a renamed or removed API, a changed default that faults where it didn't) makes it a **major** release. PlatformIO users take `^X.Y.Z`, so a breaking change in a minor release breaks them on their next build.
- New features without a break: minor. Fixes only: patch.
- Check the last published version: `git tag -l 'v*' --sort=-creatordate | head -3` (the library's tags; `dmq-mcp-v*` are the MCP server package's) and `curl -s https://api.registry.platformio.org/v3/packages/endurodave/library/DelegateMQ` (the `version.name` field). A version that is in a changelog heading but has no tag was never released: fold it into this one rather than skipping a number.

## 2. Bump the version everywhere

Replace the old version with the new one in:

| File | What |
|---|---|
| `library.json` | `"version"` |
| `CMakeLists.txt` | `project(DelegateProject VERSION X.Y.Z ...)` |
| `README.md` | `endurodave/DelegateMQ@^X.Y.Z` |
| `docs/BUILD.md` | `endurodave/DelegateMQ@^X.Y.Z` |
| `llms.txt` | `endurodave/DelegateMQ@^X.Y.Z` |
| `example/platformio/PLATFORMIO.md` | `@^X.Y.Z` (three places) |
| `example/platformio/async-delegates/platformio.ini` | the `lib_deps` comment |

Then `git grep -n "<old version>" -- . ':!external' ':!CHANGELOG.md'` must find nothing that refers to the library's version (other packages' versions, e.g. Cereal's, stay). Comments that name the version where a breaking change happened ("pre-4.0.0 form") name the release that carries it.

The Claude Code plugin (`plugins/delegatemq/.claude-plugin/plugin.json`) has its own version: bump it (minor for new guidance, patch for wording) if `plugins/` changed since the last tag (`git diff --stat v<last> -- plugins/`) and its version wasn't already bumped for that change. Installed plugins only update when it changes.

The MCP server's PyPI package `dmq-mcp` (`tools/mcp/`) has its own version too, and a library release doesn't publish it. If `tools/mcp/` changed since its last release (`git diff --stat $(git describe --tags --match 'dmq-mcp-v*' --abbrev=0 origin/master) -- tools/mcp/`), offer to release it after the library: bump `__version__` and `server.json` in the release PR, then tag the release merge commit `dmq-mcp-vX.Y.Z` as well; workflow `dmq-mcp` publishes it to PyPI and the MCP Registry (`tools/mcp/README.md`, "Versions and Releases"). Ask before pushing that tag, as for the library's.

## 3. Changelog

- `## [Unreleased]` becomes `## [X.Y.Z] - YYYY-MM-DD` (today). Exactly one section per version: merge any never-released section into it, subsections in the order `Added`, `Changed`, `Fixed`, no blank lines between bullets.
- A major release: the breaking entries come first under `Changed`, each with an **Upgrading** note.
- Entries follow `dmq-public-api` (user's point of view, how it was verified).

## 4. Check before the PR

- `python scripts/check_rules.py` and `python scripts/sync_agent_skills.py --check`.
- PlatformIO, from `example/platformio/async-delegates`: `pio run -e disco_f407vg`, `-e esp32dev`, `-e pico` (`native` needs gcc: CI only). Then `pio pkg pack` in the repo root and list the tarball (`tar --force-local -tzf ...`): `src`, `docs`, `example/platformio`, `LICENSE`, `README.md`, `CHANGELOG.md`, `llms.txt`, `library.json`; no `.pio/`, no `.gitignore`. A new top-level file users need goes into `library.json` `export.include`.
- The full suite as `dmq-testing` describes, if the release has library changes since the last full run.
- If `origin/master` has commits `develop` lacks (`git log --oneline origin/develop..origin/master`, e.g. a hotfix), merge `master` into `develop` through a PR first, so CI tests what will be released. Release merge commits alone don't count: they bring nothing `develop` lacks.

## 5. Release PRs

1. The version bump and changelog go on a branch `feature/release-vX.Y.Z` from `origin/develop`. Commit (stage files by name), push it, open a PR into `develop`, wait for green CI, `gh pr merge <n> --merge`.
2. Open a PR from `develop` into `master` titled `Release vX.Y.Z`. Its description lists the issues it ships, one keyword each (`Closes #20`, `Closes #21`); find them with `git log --oneline origin/master..origin/develop` and the merged PRs' descriptions, and add any whose commits lack the keyword. Wait until every check passes, then `gh pr merge <n> --merge` (merge commit, never squash). `develop` survives: its ruleset blocks deletion. Afterwards, check that those issues closed (`gh issue list --state open`).

## 6. Tag and GitHub release

```
git fetch origin && git checkout master && git pull
git tag -a vX.Y.Z -m ""          # on the merge commit
git push origin vX.Y.Z
git checkout develop && git pull
```

GitHub release, notes in the workspace style: first line `Release vX.Y.Z:`, then `- Topic: details` bullets summarizing the changelog section (breaking changes first, with a link to the changelog for the upgrade steps):

```
gh release create vX.Y.Z --title vX.Y.Z --notes-file <notes.md> --latest
```

## 7. PlatformIO registry

After the tag exists (the packed README links point at it):

1. `python scripts/package_readme.py`: packs with a README whose relative links become GitHub URLs pinned to `vX.Y.Z`, and checks none are left.
2. List the tarball as in step 4.
3. Build a fresh project with `lib_deps = file://<tarball>` for one board (`disco_f407vg`), in the scratchpad.
4. `pio pkg publish DelegateMQ-X.Y.Z.tar.gz --type library --no-interactive`.
5. Confirm with the `curl` above (`pio pkg show` lags).

## 8. After

- Docs site: the `docs.yml` run on `master` succeeded (`gh run list --workflow docs.yml -L 1`); `https://delegatemq.github.io/DelegateMQ/llms-full.txt` is current.
- Context7, if the repo is registered there: refresh it on context7.com so it re-reads the docs and `context7.json`.
- New changes go under a new `## [Unreleased]` heading.
