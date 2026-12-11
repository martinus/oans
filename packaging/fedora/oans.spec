Name:           oans
Version:        1.15.0
Release:        1%{?dist}
Summary:        Fast, safe file system deduplication for Btrfs and XFS

# GPL-2.0-only: the program. GPL-2.0-or-later: src/rbtree.c and its headers,
# from the Linux kernel. Compiled in from headers: BSD-2-Clause, xxhash
# (src/csum.c, XXH_INLINE_ALL); BSD-3-Clause, libbsd's <bsd/sys/queue.h>
# macros. src/minunit.h (MIT) is only in the unit tests.
License:        GPL-2.0-only AND GPL-2.0-or-later AND BSD-2-Clause AND BSD-3-Clause
URL:            https://github.com/martinus/oans
# .copr/Makefile builds a tarball of this name from the git checkout instead
# of downloading it, so a webhook build of a tag builds exactly that commit.
Source0:        %{url}/archive/refs/tags/v%{version}/%{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  systemd-rpm-macros
BuildRequires:  pkgconfig(glib-2.0)
BuildRequires:  pkgconfig(sqlite3)
BuildRequires:  pkgconfig(blkid)
BuildRequires:  pkgconfig(mount)
BuildRequires:  pkgconfig(uuid)
# Header-only use: xxhash with XXH_INLINE_ALL, libbsd for <bsd/sys/queue.h>.
# Neither is linked, so neither is a runtime dependency. xxhash-static, which
# xxhash-devel provides, is how Fedora tracks header-only library users.
BuildRequires:  xxhash-static
BuildRequires:  libbsd-devel
# No pandoc: docs/man/oans.8 is committed.

# oans installs /usr/bin/duperemove and duperemove.8 as links to itself, and
# its command line is a superset of duperemove's, so it stands in for it. The
# two packages own the same paths and cannot be installed together.
Provides:       duperemove = %{version}-%{release}
Conflicts:      duperemove

# The tarball has no .git and no version file, so the Makefile would report
# "oans unknown". VERSION goes to every make call: the Makefile rebuilds when
# the version string changes, so one call without it would rebuild the binary
# back to "unknown" (packaging/aur/README.md).
#
# OPT= HARDENING= stop the Makefile from appending its own -O2 and
# -D_FORTIFY_SOURCE=2 after Fedora's flags; %%{optflags} brings -O2 and
# _FORTIFY_SOURCE=3 itself.
%global oans_make VERSION=v%{version} CC="%{__cc}" CFLAGS="%{optflags}" LDFLAGS="%{build_ldflags}" OPT= HARDENING= PREFIX=%{_prefix} UNITDIR=%{_unitdir}

%description
oans finds duplicate extents on Btrfs and XFS file systems and deduplicates
them with the FIDEDUPERANGE ioctl: the kernel compares the bytes itself and
shares the extents atomically, so a crash or Ctrl-C never corrupts data. Block
hashes are kept in a SQLite database, so a re-run only reads files that
changed. oans is a fork of duperemove and installs a duperemove compatibility
link.

Optional timer units (oans@.service, oans@.timer) rerun a stored
deduplication job on a schedule; the package enables none of them.

%prep
%autosetup
# Both READMEs would land as %%{_docdir}/oans/README.md.
cp -p systemd/README.md README.systemd.md

%build
%make_build %{oans_make}

%install
%make_install %{oans_make} install-systemd

%check
# Unit tests only: the integration suite needs a reflink filesystem and the
# build chroot has none.
%make_build %{oans_make} test

%post
%systemd_post oans@.service oans@.timer

%preun
%systemd_preun oans@.service oans@.timer

%postun
# No restart on upgrade: these are templates, and systemd refuses to mark
# oans@.timer for restart ("missing the instance name"). A running job
# finishes with the old binary; the next one starts the new.
%systemd_postun oans@.service oans@.timer

%files
%license LICENSE
%doc README.md README.systemd.md
%{_bindir}/oans
%{_bindir}/duperemove
%{_mandir}/man8/oans.8*
%{_mandir}/man8/duperemove.8*
%{_datadir}/zsh/site-functions/_oans
%{_unitdir}/oans@.service
%{_unitdir}/oans@.timer

%changelog
* Fri Dec 11 2026 Martin Leitner-Ankerl <martin.ankerl@gmail.com> - 1.15.0-1
- First Fedora package, built in Copr
