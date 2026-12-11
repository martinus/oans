# Source RPM for Copr's "make srpm" SCM method (packaging/fedora/README.md).
# Copr clones the repository, checks out the committish (the tag, for a
# webhook build of a release) and runs, as root in a Fedora mock chroot with
# network access:
#
#   make -f <clone>/.copr/Makefile srpm outdir=<dir> spec=<clone>/<spec path>
#
# Locally: make -f .copr/Makefile srpm outdir=/some/dir
#
# Source0 is built from the checked-out commit with git archive, not
# downloaded: a build of a tag then builds exactly that commit, and a build of
# any other commit builds that commit too. The archive holds the committed
# tree only; uncommitted changes are not in it.
#
# A tagged HEAD must carry v<Version>: Copr builds any tag whose creation
# reaches the webhook, so a tag `foo`, or a release tag pushed before the
# spec's bump, would otherwise ship that commit as the spec's version. An
# untagged HEAD builds (a test build of main, a fix branch off a tag).

top := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))..)
outdir ?= $(CURDIR)
# Copr passes the Spec File field, or the clone directory when it is empty.
override spec := $(if $(filter %.spec,$(spec)),$(spec),$(top)/packaging/fedora/oans.spec)

.PHONY: srpm
srpm:
	@# The chroot has rpm-build (rpmspec, rpmbuild) and make, but not git.
	command -v git >/dev/null || dnf -y install git-core
	command -v rpmbuild >/dev/null || dnf -y install rpm-build
	set -eu; \
	nv=$$(rpmspec -q --srpm --qf '%{name}-%{version}' '$(spec)'); \
	ver=$$(rpmspec -q --srpm --qf '%{version}' '$(spec)'); \
	src=$$(rpmspec -P '$(spec)' | sed -n 's|^Source0:.*/||p'); \
	test -n "$$src" || { echo "no Source0 in $(spec)" >&2; exit 1; }; \
	tags=$$(git -C '$(top)' tag --points-at HEAD); \
	if [ -n "$$tags" ] && ! printf '%s\n' "$$tags" | grep -qxF "v$$ver"; then \
		echo "HEAD is tagged" $$tags "but not v$$ver, the spec's Version:" >&2; exit 1; \
	fi; \
	work=$$(mktemp -d); trap 'rm -rf "$$work"' EXIT; \
	git -C '$(top)' archive --format=tar.gz --prefix="$$nv/" -o "$$work/$$src" HEAD; \
	mkdir -p '$(outdir)'; \
	rpmbuild -bs --define "_sourcedir $$work" --define "_srcrpmdir $(outdir)" '$(spec)'
