# How to release mpcabi

## Bump the version

Set `MPCABI_VERSION_MAJOR`, `_MINOR`, `_PATCH`, `_STRING` and `_NUMBER` in `include/mpcabi/version.hpp` and, for a new
minor release, the version that each `examples/*/CMakeLists.txt` passes to `find_package(mpcabi X.Y ...)`. Then run:

<!-- run: ci -->
```bash
cmake -P cmake/CheckVersion.cmake
```

It fails when the macros disagree, when an example asks for another minor release, or when `CHANGELOG.md` starts with
neither `## [Unreleased]` nor the `## [X.Y.Z] - YYYY-MM-DD` heading of this version.

## Update the CHANGELOG

Rename `## [Unreleased]` to `## [X.Y.Z] - YYYY-MM-DD` with the release date, and open an empty `## [Unreleased]` above
it. The section of a minor release starts with its Compatibility paragraph
([compatibility](../reference/compatibility.md#version-numbers)). At the end of the file, `[Unreleased]` compares from
the new tag, and a definition for `[X.Y.Z]` points to its release.

## Write the migration notes

For a minor release that changes the API or a behavior that callers rely on, add each removed or changed name with its
replacement, and each behavior change with what to check, to `docs/migration.md`, whose new code compiles in
`tests/docs/migration.cpp`.

## Run the gates

Every job of `ci.yml` passes on the release commit. A manual run of the release workflow on it (Actions, release, Run
workflow) builds the assets and keeps them as the artifact `release-assets`, without publishing.

## Tag the release

Tag the release commit with `git tag -a vX.Y.Z -m "mpcabi X.Y.Z"`, check the tag with
`cmake -DMPCABI_RELEASE_TAG=vX.Y.Z -P cmake/CheckVersion.cmake`, which also wants the newest dated CHANGELOG heading to
name the version, and push it with `git push origin vX.Y.Z`.

## Run the release workflow

The tag starts `.github/workflows/release.yml`. It checks the tag as above, runs `ci.yml`, builds on Windows a ZIP of a
static mpcabi with its Debug and Release libraries, and publishes the GitHub release `mpcabi X.Y.Z`: the ZIP, the source
archive `mpcabi-X.Y.Z.tar.gz` and `SHA256SUMS`, with the version's CHANGELOG section as notes. It publishes no Linux
binary.

## Build the documentation

A tag also starts `.github/workflows/docs.yml`, which builds the API reference and deploys it to GitHub Pages,
<https://fplu.github.io/mpcabi/> ([build it locally](../reference/api.md#building-the-api-reference)).

## Before the first public release

In the repository settings, once:

- Pages: take the source from GitHub Actions; Environments, `github-pages`: let tags `v*` deploy.
- Advanced Security: enable private vulnerability reporting, which `SECURITY.md` links, and Dependabot alerts.
- Branches: require the jobs of `ci.yml` on `main`.

Make the repository public, then check every link online, without the exclusion of `github.com/fplu/mpcabi` that the
private repository needed:

<!-- illustrative -->
```bash
uvx --from lychee-bin==0.24.2 lychee --no-progress --include-fragments=anchor-only '**/*.md'
```
