# Release Checklist

A maintainer must review and complete this checklist before creating a
version tag. CI success alone is not authorization to publish.

## Before tagging

- [ ] Confirm the intended release version matches `project(infra VERSION ...)` in `CMakeLists.txt`.
- [ ] Update `CHANGELOG.md` and move the relevant Unreleased entries into a versioned section.
- [ ] Review public-header manifest and exported CMake targets.
- [ ] Confirm README and API compatibility documentation describe the actual release boundary.
- [ ] Review all open P0/P1 bugs, security advisories, and known platform limitations.
- [ ] Confirm Linux GCC, Linux Clang, Windows MSVC, ASan/UBSan, TSan, fuzz, soak, benchmark, API gate, and static-analysis checks for the exact release commit.
- [ ] Confirm the release commit contains no changes to the read-only `lsm-tree` repository.

## Tag and publish

- [ ] Create an annotated tag `vX.Y.Z` pointing to the reviewed commit.
- [ ] Push the tag; the release workflow independently verifies tag/version equality.
- [ ] Verify Linux and Windows package archives, installed-consumer tests, and SHA-256 files on the GitHub Release page.
- [ ] Review generated release notes and attached assets before announcing the release.

## After publishing

- [ ] Verify the release assets can be downloaded and their checksums validated.
- [ ] Record the source commit, compiler/toolchain versions, CMake version, and runner image.
- [ ] Open the next development cycle by updating the project version and changelog.
