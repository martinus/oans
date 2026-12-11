---
name: release
description: Cuts an oans release in two phases with scripts/release.sh, a version-bump PR and then the tag and GitHub release. Use when the user asks to release, tag or publish a new oans version, or asks what the next version number should be.
argument-hint: "X.Y.Z"
---

# Releasing

- A release is just a tag: the version is `git describe --tags`
  (Makefile), no `VERSION` file.
- `scripts/release.sh` has two phases; merging the bump PR is a human step:

```sh
scripts/release.sh prepare X.Y.Z          # bump man pages + Fedora spec + Debian changelog, run verify.sh, open the PR
#   → review & merge the "Bump version to X.Y.Z" PR
scripts/release.sh publish X.Y.Z [NOTES]  # tag the merged main + create the GH release
```

- After publishing, the Ubuntu PPA upload needs the maintainer's GPG key, so
  the user runs it: `scripts/ppa-upload.sh` (`packaging/debian/README.md`).
  `--no-sign --check` builds and tests every series without the key.
- After publishing, bump `packaging/aur/oans` (pkgver, pkgrel=1, sha256 of the
  tag archive, `.SRCINFO`) in a PR, and the user pushes both files to the AUR
  (`packaging/aur/README.md`, "On a new release"); the tarball exists only
  once the tag does, so `prepare` cannot do it.

- `prepare` refuses on a dirty tree or an existing tag. `publish` refuses
  until the bump is on `origin/main`, then tags and releases; without a
  `NOTES` file it seeds notes from the commit log.
- Publishing fires `.github/workflows/release.yml`: it builds and attaches
  `oans-X.Y.Z-linux-x86_64.tar.gz` + `.sha256` (built on Ubuntu 22.04 for a
  low glibc floor). `workflow_dispatch` with a `tag` input backfills assets
  for an existing release.
- The tag push also fires Copr's webhook, which builds the Fedora RPM from
  the tagged commit with the spec's `Version:` (`packaging/fedora/README.md`).
  Check the build at copr.fedorainfracloud.org/coprs/martinus/oans; a failed
  one is never fixed by moving the tag (that README, "When a Copr build fails").
- Incremental semver: feature batches are a minor bump (`1.1.1`→`1.2.0`):
  the CLI is a superset of duperemove's and hashfiles auto-rebuild. Major only
  for a real break.
