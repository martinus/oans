# Debian/Ubuntu packaging and the Launchpad PPA

The `debian/` directory of the oans package, kept in-tree so it versions with the
code, and the Launchpad PPA `ppa:martin-ankerl/oans` built from it:

```sh
sudo add-apt-repository ppa:martin-ankerl/oans
sudo apt install oans
```

It lives here rather than at the top level so that a future Debian maintainer's
own `debian/` does not clash with it. [`scripts/ppa-upload.sh`](../../scripts/ppa-upload.sh)
copies it in as `debian/` (without this README) when it builds a source package.

- The upstream tarball is GitHub's archive of the release tag
  (`https://github.com/martinus/oans/archive/refs/tags/vX.Y.Z.tar.gz`), used as
  `oans_X.Y.Z.orig.tar.gz`. It has no `.git` and no `version` file, so
  `debian/rules` passes `VERSION=vX.Y.Z` to every make call; the AUR
  [README](../aur/README.md#why-the-pkgbuild-passes-version) says why every call.
- `debian/rules` also passes `OPT= HARDENING=`: the Makefile appends `-O2` and
  `-D_FORTIFY_SOURCE=2` with `override`, which would beat the distribution's own
  flags. The compiler gets exactly what `dpkg-buildflags` and the toolchain
  defaults give (`-O2`, `_FORTIFY_SOURCE=3` on 24.04 and later, LTO, stack clash
  and CET protection), as `DW_AT_producer` in the `-dbgsym` package shows.
- The build runs the C unit tests (`make test`) and nothing else: the
  integration suite needs a reflink filesystem, which a build machine does not
  have. `DEB_BUILD_OPTIONS=nocheck` skips them.
- The package installs `oans`, its man page, the zsh completion and the
  `oans@.service`/`oans@.timer` template units, which it never enables
  (`systemd/README.md` sets one up). It has no `duperemove` name, so
  Ubuntu's `duperemove` installs beside it; `rules` deletes the links
  `make install` of 1.15.0 and older still adds.
- `xxhash` (used with `XXH_INLINE_ALL`) and `libbsd` (only `<bsd/sys/queue.h>`)
  are build dependencies only; `${shlibs:Depends}` finds the runtime ones.

## Versions

The top entry of [`changelog`](changelog) is the release: `oans (X.Y.Z-R)`.
`scripts/release.sh prepare` adds it next to the man-page version bump. The
upload script sets that entry's version and distribution per series, e.g.
`1.15.0-1~ubuntu24.04.1` for `noble`; its header says why that form. Launchpad
reads the series from the changelog's distribution and refuses a version it has
seen in the PPA before, in any series, even a deleted upload.

## One-off Launchpad setup

Needs the maintainer; checked against Launchpad's documentation
([launchpad-manual](https://github.com/canonical/launchpad-manual): `create-ppa`,
`ppa-package-upload`, `import-openpgp-key`, the PPA reference) in December 2026.

1. A Launchpad account: sign in at <https://launchpad.net> with an Ubuntu One
   account (created on the sign-in page). Add `martin.ankerl@gmail.com`, the
   address in the changelog, to the account: Launchpad mails the upload's
   acceptance or rejection to it.
2. An OpenPGP key for signing uploads. RSA 4096 is the safe choice; whether
   Launchpad accepts ed25519 keys is not stated in its documentation.

   ```sh
   gpg --full-generate-key                # RSA and RSA, 4096, your name + that email
   gpg --keyserver keyserver.ubuntu.com --send-keys <FINGERPRINT>
   ```

   Launchpad looks the key up on `keyserver.ubuntu.com`; it can take up to 30
   minutes to get there.
3. Import the key at <https://launchpad.net/~/+editpgpkeys>: paste the
   fingerprint. Launchpad mails an encrypted message; decrypt it
   (`gpg --decrypt` on the `BEGIN PGP MESSAGE` block if the mail client cannot)
   and open the link in it to confirm.
4. The Ubuntu Code of Conduct: older Launchpad instructions required signing it;
   the current `create-ppa` page asks only for the PPA Terms of Use, and says
   nothing about the Code of Conduct. If the activation page asks for it, sign
   it at <https://launchpad.net/codeofconduct> (it needs the key from step 3).
5. Create the PPA: on <https://launchpad.net/~>, "Create a new PPA", name `oans`
   (the name, not the display name, is what `ppa:martin-ankerl/oans` uses), tick the
   Terms of Use, "Activate".
6. Enable arm64: Launchpad builds only amd64 by default. On the PPA's page,
   "Change details", tick `arm64` under Processors, save.

Not verified: whether the Code of Conduct is still enforced (step 4) and which
key types Launchpad accepts (step 2). The upload host (`ppa.launchpad.net`, ftp,
anonymous login, signed uploads required) is what `dput` and the Ubuntu
`/etc/dput.cf` already know; nothing to configure.

## Per release

After `scripts/release.sh publish X.Y.Z`, from a checkout of `main` with the
GPG key in your agent:

```sh
scripts/ppa-upload.sh --no-sign --check   # binary build, lintian, install, per series
scripts/ppa-upload.sh --simulate          # signs; dput checks, uploads nothing
scripts/ppa-upload.sh                     # signs and uploads every series
```

- `--check` never uploads, signed or not: Launchpad never takes a version back,
  so a check that failed after an upload would cost a `--rev`. It fails on a
  lintian error, a failed build or install, or a wrong `--version`.
- An upload refuses uncommitted changes under `packaging/debian`, prints the
  commit it builds from and warns when that commit is not on `origin/main`.

- The default series are every supported release except the one in development
  (`ubuntu-distro-info --supported` minus `--devel`): the supported LTS releases
  plus whichever interim releases are still in support, in December 2026
  `jammy noble resolute stonking`. Name series to override.
- The Debian tools run in a podman container when the host has none; it signs
  through the host's `gpg-agent` (its restricted extra socket), so the secret key
  stays on the host. The script points the agent's passphrase prompt at the
  terminal it runs in (`gpg-connect-agent updatestartuptty`). Only a key without
  a passphrase (a throwaway ed25519 key) was tested through the socket; the
  prompt for a protected key is untested.
- Launchpad mails acceptance per series, then builds amd64 and arm64; the
  packages are installable a few minutes after the builds finish. Watch
  <https://launchpad.net/~martin-ankerl/+archive/ubuntu/oans/+packages>.
- A packaging fix for the same release: `--rev 2` (then 3, ...) gives every
  series a new version. Launchpad refuses an `orig.tar.gz` of the same name with
  different bytes, so the script keeps the first download in
  `~/.cache/oans-ppa/X.Y.Z` and reuses it.
- An upload that stopped part way (network, a rejected series): re-run naming
  only the series that did not go up, e.g. `scripts/ppa-upload.sh resolute
  stonking`. Each run rebuilds a series' directory from scratch, which drops the
  `.upload` log dput keeps to refuse a second upload, and Launchpad rejects a
  version it already holds.

## Expected warnings and lintian tags

`--check` runs `lintian --pedantic` (with info and experimental tags) on the
`.dsc`, both `.changes` and the `.deb` of every series; `lintian.txt` in the
series' `check/` directory has the explanations. No errors. What stays:

| Tag | Series | Why it stays |
| --- | --- | --- |
| W `binary-nmu-debian-revision-in-source` | all | The check is for Debian's obsolete binary-NMU form `-1.0.1`; the per-series `~ubuntu24.04.1` suffix has three dot parts too. Launchpad's upload guide recommends `~ppa1~ubuntu24.04.1`, which ends the same way; the script drops the `~ppaN` part (its header says why). |
| W `newer-standards-version` | jammy, noble | Their lintian knows policy 4.6.0.1 and 4.6.2; the package follows 4.7.4. |
| W `elf-error ... Unable to find program interpreter name` on `oans-dbgsym` | jammy | The detached `.debug` file keeps the program headers but not the interpreter string; jammy's lintian reports that, later ones do not. |
| I `older-debian-watch-file-standard 4` | resolute, stonking | `watch` version 5 is unknown to the uscan of jammy and noble. |
| P `package-uses-old-debhelper-compat-version 13` | stonking | jammy has no debhelper compat 14. |
| P `redundant-priority-optional-field`, `redundant-rules-requires-root-no-field` | resolute, stonking | The defaults that make them redundant are new in dpkg 1.22; jammy's and noble's dpkg still need both fields. |
| P `very-long-line-length-in-source-file` | all | Upstream Markdown (README, agent rule files) with long paragraphs on one line, not generated code. |
| X `debian-watch-does-not-check-openpgp-signature` (`-gpg-signature` in jammy) | all | GitHub tag archives are not signed. |

Build-time warnings: `dpkg-source` notes that a version containing `ubuntu`
suggests Ubuntu vendor changes without an Ubuntu maintainer address; that check
is for uploads to the Ubuntu archive, not a PPA. `dput` notes that the upload
carries the `orig.tar.gz` although the Debian revision is not `1`: the script
always includes it (`-sa`) so that any series can go first.
