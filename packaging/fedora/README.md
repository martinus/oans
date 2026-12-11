# Fedora packaging (Copr)

The RPM spec for Fedora, kept in-tree like [`../aur/`](../aur) so it versions
alongside the code, and built by [Copr](https://copr.fedorainfracloud.org):

- [`oans.spec`](oans.spec): the package. `Version:` is the latest release;
  `scripts/release.sh prepare` bumps it, resets `Release:` to 1 and adds a
  `%changelog` entry.
- [`oans.rpmlintrc`](oans.rpmlintrc): the rpmlint findings kept on purpose,
  each with its reason.
- [`../../.copr/Makefile`](../../.copr/Makefile): builds the source RPM for
  Copr's `make srpm` method from the checked-out commit.

Users install with (Fedora 44, 45, rawhide; x86_64 and aarch64):

```sh
sudo dnf copr enable martinus/oans
sudo dnf install oans
```

The package installs only the `oans` name, so Fedora's `duperemove` package
installs beside it. `make install` of 1.15.0 and older still adds
`duperemove` links; the spec deletes them until `Version:` is past 1.15.0.

## One-off Copr setup

This needs the maintainer, once.

1. Create a Fedora account at <https://accounts.fedoraproject.org>, then log
   in at <https://copr.fedorainfracloud.org> with it.
2. New Project, named `oans`:
   - Chroots: `fedora-N-x86_64` and `fedora-N-aarch64` for each supported
     Fedora release N, plus `fedora-rawhide-x86_64` and
     `fedora-rawhide-aarch64`.
   - Tick "Follow Fedora branching", so the chroots of a new release appear
     when Fedora branches it from rawhide.
3. Packages, New package, type SCM:
   - Package name `oans`.
   - Clone URL `https://github.com/martinus/oans.git`.
   - Committish empty (the default branch; a webhook build passes the tag).
   - Subdirectory empty.
   - Spec File `packaging/fedora/oans.spec`.
   - SRPM build method `make srpm`.
   - Tick "Auto-rebuild", or the webhook is ignored.

   Or with `copr-cli` (API token from <https://copr.fedorainfracloud.org/api/>):

   ```sh
   copr-cli add-package-scm oans --name oans \
       --clone-url https://github.com/martinus/oans.git \
       --spec packaging/fedora/oans.spec --method make_srpm --webhook-rebuild on
   ```

4. In the Copr project, Settings, Integrations: copy the GitHub webhook URL,
   `https://copr.fedorainfracloud.org/webhooks/github/<ID>/<UUID>/`, and append
   the package name: `.../<UUID>/oans/`. Copr matches a tag to a package by
   its name (`oans-1.16.0`); a tag named `v1.16.0` matches nothing, so the
   package must be named in the URL.
5. On GitHub, the repository's Settings, Webhooks, Add webhook:
   - Payload URL: the URL from step 4, ending in `/oans/`.
   - Content type: `application/json`.
   - Secret: leave empty. Copr checks the UUID in the URL, not a signature,
     so the URL is the secret: do not post it anywhere public.
   - Events: "Let me select individual events", tick "Branch or tag creation"
     and untick "Pushes". With an empty Committish, Copr builds every pushed
     commit on any branch, which would ship unreleased code under the last
     release's version. Copr ignores branch creation, so only a new tag
     builds.

   The Integrations page lists each webhook Copr received ("Webhook History"),
   and GitHub's webhook page shows each delivery and Copr's answer.
6. The first build. The `v1.15.0` tag predates this directory and
   `.copr/Makefile`, so Copr cannot build it: the first Copr build is the
   next release's tag. To try the setup before then, build `main` into a
   throwaway project rather than `oans`, whose users would get unreleased code
   as 1.15.0:

   ```sh
   copr-cli create oans-test --chroot fedora-rawhide-x86_64 --delete-after-days 7
   copr-cli buildscm oans-test --clone-url https://github.com/martinus/oans.git \
       --spec packaging/fedora/oans.spec --method make_srpm
   ```

## How a release reaches Copr

1. `scripts/release.sh prepare X.Y.Z` bumps the spec with the man pages; the
   bump PR merges.
2. `scripts/release.sh publish X.Y.Z` pushes the tag `vX.Y.Z`. GitHub sends
   Copr a "create" event for it.
3. Copr clones the repository, checks out `vX.Y.Z` and runs
   `make -f .copr/Makefile srpm outdir=... spec=.../packaging/fedora/oans.spec`
   as root in a Fedora mock chroot with network. The Makefile installs
   `git-core` there (mock's default chroot plus `make` and `dnf`; no git), builds
   `Source0` from the tagged commit with `git archive`, refuses a tagged
   commit none of whose tags is `v` plus the spec's `Version:` (an untagged
   one builds), and writes the SRPM.
4. Copr builds the SRPM in every enabled chroot and publishes the repository;
   `dnf upgrade` picks it up.

GitHub sends no "create" event when more than three tags are pushed at once.
Build such a tag by hand, naming it:

```sh
copr-cli buildscm oans --clone-url https://github.com/martinus/oans.git \
    --commit vX.Y.Z --spec packaging/fedora/oans.spec --method make_srpm
```

Not `copr-cli build-package oans --name oans`: that builds the package's
default source, `main`.

## When a Copr build fails

The build page at <https://copr.fedorainfracloud.org/coprs/martinus/oans/builds/>
links each chroot's `builder-live.log`. Never move the tag: the GitHub release
assets and the AUR checksum hang on it.

- A packaging fault (a missing `BuildRequires`, a file list): fix the spec on
  `main`. To ship it before the next release, branch from the tag, apply the
  same fix with `Release: 2%{?dist}` and a `%changelog` line, push the branch
  and build it with `copr-cli buildscm ... --commit <branch>`.
- A code fault on one chroot (a new rawhide compiler, say): a patch release.

## Testing locally

There is no need for `mock`; a Fedora container does the same steps. Build
from a clone, not a worktree (a worktree's `.git` points outside the mount),
and keep `_topdir` on a real file system: the container's overlay root has
`fsync=volatile`, so the fiemap unit tests' fsynced fixture is still in
delalloc there and they fail.

A fiemap failure in `%check` means `fsync` did nothing: that overlay, or mock
with `nosync = True`. Copr's builders keep the mock root on tmpfs
(`tmpfs_enable = True` in fedora-infra ansible's `site-defaults.cfg`), which
has no FIEMAP, so those tests skip there.

```sh
rm -rf ~/.itest-scratch/oans-rpm                  # rootless podman: its files are yours
git clone -q . ~/.itest-scratch/oans-rpm/src      # commits only: the srpm is git archive HEAD
podman run --rm -v ~/.itest-scratch/oans-rpm:/w:Z registry.fedoraproject.org/fedora:rawhide sh -exc '
  dnf -y -q install make rpm-build rpmlint glibc-langpack-en "dnf-command(builddep)"
  make -f /w/src/.copr/Makefile srpm outdir=/w/srpm
  dnf -y -q builddep /w/srpm/*.src.rpm
  rpmbuild --define "_topdir /w/rpmbuild" --rebuild /w/srpm/*.src.rpm
  rpmlint -r /w/src/packaging/fedora/oans.rpmlintrc /w/src/packaging/fedora/oans.spec \
      /w/srpm/*.src.rpm /w/rpmbuild/RPMS/*/*.rpm'
```

Then install `oans-*.x86_64.rpm` in a fresh container: `oans --version`
prints `oans vX.Y.Z`, not `oans unknown`, and `dnf install duperemove` still
works beside it. To build from
the release tarball instead, `spectool -g` (rpmdevtools) downloads `Source0`
and `rpmbuild -ba` builds it. With mock, `mock -r fedora-rawhide-x86_64
--rebuild <srpm>` does the build step.

rpmlint is clean with `-r oans.rpmlintrc`; without it, it reports the two
findings that file filters.

## What was checked, and what was not

Checked for 1.15.0 (December 2026) in `fedora:45` and `fedora:rawhide`
containers on x86_64:

- the srpm target in a container without git, `dnf builddep`,
  `rpmbuild --rebuild` with `%check`, and rpmlint;
- installing the RPM in a fresh container: `oans --version`, Fedora's
  `duperemove` installed beside it (its own binary at `/usr/bin/duperemove`),
  `systemd-analyze verify` of the units, and that removing the
  package disables an enabled `oans@NAME.timer`;
- with systemd running as PID 1 (`podman run --systemd=always`, `/sbin/init`):
  an upgrade with an enabled, active `oans@media.timer` prints no scriptlet
  error and leaves the timer enabled and active, and removal stops and
  disables it;
- the srpm target's tag check: an untagged HEAD builds; `foo`, or `foo` with
  a `v` tag other than the spec's, is refused;
- a build from the real GitHub `v1.15.0` tarball via `spectool -g`;
- the binary's `DW_AT_producer`: Fedora's flags, `-O2` once and
  `-D_FORTIFY_SOURCE=3`.

On aarch64, a `fedora:45` container under qemu-user: the srpm target, the
build with `%check`, rpmlint and `oans --version`.

Not checked, for want of a Copr account or the mock group:

- A real Copr build, the Copr web UI and the webhook. The setup steps follow
  Copr's documentation
  (<https://docs.copr.fedorainfracloud.org/user_documentation.html>; the old
  docs.pagure.org address is gone) and its source: the GitHub webhook handler
  (`frontend/coprs_frontend/coprs/views/webhooks_ns/webhooks_general.py`),
  the package matching (`logic/packages_logic.py`) and the `make srpm` chroot
  (`rpmbuild/mock-source-build.cfg.j2`: mock's default config plus `make` and
  `dnf`). UI labels may have moved since.
- A `mock` build: the containers ran the same rpmbuild steps without it.
