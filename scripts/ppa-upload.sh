#!/usr/bin/env bash
#
# ppa-upload.sh - build oans source packages for Ubuntu and upload them to the
# Launchpad PPA ppa:martin-ankerl/oans (packaging/debian/README.md has the one-off
# Launchpad setup and the per-release steps).
#
#   scripts/ppa-upload.sh [options] [SERIES...]
#
# For each Ubuntu series (default: every supported release except the one in
# development, from ubuntu-distro-info) it unpacks the release's orig tarball,
# copies packaging/debian in as debian/, sets the top changelog entry's version
# and distribution to that series and builds a signed source package; then it
# runs `dput ppa:martin-ankerl/oans`. Launchpad builds the binaries itself, for
# every architecture the PPA enables.
#
# The release comes from the top entry of packaging/debian/changelog, which
# `scripts/release.sh prepare` writes: oans (X.Y.Z-R) gives the tag vX.Y.Z,
# whose GitHub archive is the orig tarball. Run this after
# `scripts/release.sh publish`, from a checkout of main.
#
# Version per series: X.Y.Z-R~ubuntuNN.NN.N, e.g. 1.15.0-1~ubuntu24.04.1.
#   - Launchpad refuses a version a PPA already holds in any series, even a
#     deleted one, so each series needs its own suffix.
#   - The series' version number (not its name, which does not sort) keeps the
#     newer series' package newer, so a release upgrade (22.04 -> 24.04) moves
#     to the build for the new series.
#   - `~` sorts below everything, so the PPA package stays older than a later
#     X.Y.Z-R from Debian or Ubuntu proper.
#   - The last number (--rev) is for a rebuild of the same release; raise it
#     and every series' build stays above its previous one while the series
#     order is kept. Launchpad's upload guide recommends
#     X.Y.Z-R~ppaN~ubuntuNN.NN.1 and raising N for a rebuild; that breaks the
#     series order once one series is rebuilt and another is not, so this
#     drops the ~ppaN part.
#
# Options:
#   --no-upload   build (and sign) the source packages, do not dput them
#   --no-sign     build unsigned (-us -uc); implies --no-upload
#   --simulate    run `dput --simulate`: checks the signatures and the upload
#                 configuration, uploads nothing
#   --check       per series, in clean podman containers of that series: build
#                 the binary package from the source package, run lintian on
#                 the .dsc, .changes and .deb, install the .deb and run
#                 `oans --version` (must name the release), and check that
#                 the package left the duperemove name alone. The check before an upload; amd64 only. Implies
#                 --no-upload: Launchpad never takes a version back, so a
#                 failed check after an upload would cost a --rev.
#   --rev N       the trailing N of ~ubuntuNN.NN.N (default 1)
#   --key KEYID   OpenPGP key to sign with (default: the changelog's email)
#   --out DIR     working and output directory (default
#                 ~/.cache/oans-ppa/X.Y.Z). The orig tarball is kept there and
#                 reused: Launchpad rejects a second orig.tar.gz of the same
#                 name with different bytes.
#   -h, --help    this text
#
# Uploading (no --no-upload, --no-sign or --check) refuses a checkout whose
# packaging/debian has uncommitted changes, logs the commit it builds from and
# warns when that commit is not on origin/main.
#
# The Debian tools (dpkg-buildpackage, debhelper, dput, ubuntu-distro-info,
# lintian) run on the host when it has them all, else in a podman container
# (image localhost/oans-ppa-tools, built on first use from ubuntu:latest;
# `podman rmi localhost/oans-ppa-tools` refreshes its distro-info data). The
# container signs through the host's gpg-agent: its extra socket is mounted in
# and the public key imported, so the secret key never leaves the agent.
#
# Examples:
#   scripts/ppa-upload.sh --no-sign --check          # test every default series
#   scripts/ppa-upload.sh                            # sign and upload them
#   scripts/ppa-upload.sh --rev 2 noble              # a rebuild for one series
set -euo pipefail

PPA=ppa:martin-ankerl/oans
REPO_URL=https://github.com/martinus/oans
TOOLS_IMAGE=localhost/oans-ppa-tools
TOOLS_PKGS="ca-certificates curl debhelper devscripts distro-info dpkg-dev dput gnupg lintian"

die() { echo "ppa-upload: $*" >&2; exit 1; }
usage() { sed -n '3,/^set -euo/{/^set -euo/d;s/^# \{0,1\}//;p}' "$0"; }

# --- options ------------------------------------------------------------------
upload=1 sign=1 simulate=0 check=0 rev=1 key="" out="" inside=0
series=()
while [[ $# -gt 0 ]]; do
	case "$1" in
	--no-upload) upload=0 ;;
	--no-sign) sign=0 upload=0 ;;
	--simulate) simulate=1 ;;
	--check) check=1 upload=0 ;;
	--rev) rev=${2:?--rev needs a number}; shift ;;
	--key) key=${2:?--key needs a key id}; shift ;;
	--out) out=${2:?--out needs a directory}; shift ;;
	--inside) inside=1 ;;  # internal: the tools part, run in the container
	-h | --help) usage; exit 0 ;;
	-*) die "unknown option $1 (see --help)" ;;
	*) series+=("$1") ;;
	esac
	shift
done
[[ $rev =~ ^[1-9][0-9]*$ ]] || die "--rev must be a positive number (got '$rev')"

src=$(cd "$(dirname "$0")/.." && pwd)
changelog=$src/packaging/debian/changelog
[[ -f $changelog ]] || die "no $changelog"

# The release this uploads: the top changelog entry, "oans (X.Y.Z-R) ...".
debver=$(sed -n '1s/^oans (\([^)]*\)).*/\1/p' "$changelog")
[[ $debver =~ ^([0-9]+\.[0-9]+\.[0-9]+)-([0-9]+)$ ]] \
	|| die "top entry of $changelog is not 'oans (X.Y.Z-R)' (got '$debver')"
upstream=${BASH_REMATCH[1]}
# The maintainer of that entry signs the upload.
maint=$(sed -n 's/^ -- \(.*>\)  .*/\1/p' "$changelog" | head -n1)
[[ -n $maint ]] || die "no maintainer trailer in $changelog"
if [[ -z $key ]]; then key=${maint##*<}; key=${key%>}; fi
out=${out:-${XDG_CACHE_HOME:-$HOME/.cache}/oans-ppa/$upstream}
# Absolute: podman reads a relative -v source as the name of a volume.
mkdir -p "$out" && out=$(cd "$out" && pwd)

# --- the tools part: series list, source packages, dput -------------------------
# Runs on the host or, with --inside, in the tools container. Prints the series
# it built, one per line, on fd 3 for the --check part.
build_sources() {
	local s num dir ver
	if [[ ${#series[@]} -eq 0 ]]; then
		# --supported includes the release in development; leave it out.
		local devel
		devel=$(ubuntu-distro-info --devel 2>/dev/null || true)
		mapfile -t series < <(ubuntu-distro-info --supported | grep -vx "${devel:-}")
	fi
	[[ ${#series[@]} -gt 0 ]] || die "no series"

	mkdir -p "$out"
	local orig=$out/oans_$upstream.orig.tar.gz
	if [[ ! -s $orig ]]; then
		echo "==> fetching $REPO_URL/archive/refs/tags/v$upstream.tar.gz"
		curl -fsSL -o "$orig.part" "$REPO_URL/archive/refs/tags/v$upstream.tar.gz" \
			|| die "cannot download the v$upstream archive (is the release published?)"
		mv "$orig.part" "$orig"
	fi

	for s in "${series[@]}"; do
		num=$(ubuntu-distro-info --series="$s" --release 2>/dev/null | cut -d' ' -f1) \
			|| die "unknown Ubuntu series '$s'"
		[[ -n $num ]] || die "unknown Ubuntu series '$s'"
		ver=$debver~ubuntu$num.$rev
		dir=$out/$s
		echo "==> $s ($num): oans $ver"
		rm -rf "$dir" && mkdir -p "$dir"
		ln -s ../"$(basename "$orig")" "$dir/"
		tar -C "$dir" -xzf "$orig"
		[[ -d $dir/oans-$upstream ]] || die "the archive has no oans-$upstream/ directory"
		cp -r "$src/packaging/debian" "$dir/oans-$upstream/debian"
		# README.md documents the packaging; it is not part of debian/.
		rm -f "$dir/oans-$upstream/debian/README.md"
		# The top entry becomes this series' build: its version and
		# distribution (which picks the series on Launchpad) change, its text
		# stays. A new entry on top would be older than the X.Y.Z-R below it.
		sed "1s/.*/oans ($ver) $s; urgency=medium/" "$changelog" \
			> "$dir/oans-$upstream/debian/changelog"

		local signopts=(-us -uc)
		[[ $sign -eq 1 ]] && signopts=(--sign-key="$key")
		# -sa: every upload carries the orig tarball. Launchpad accepts it
		# again when its bytes match, and no series depends on which one
		# went first. -d: the build dependencies matter to the binary build,
		# not here.
		(cd "$dir/oans-$upstream" && dpkg-buildpackage -S -sa -d "${signopts[@]}") \
			> "$dir/source-build.log" 2>&1 \
			|| { tail -n 30 "$dir/source-build.log" >&2; die "$s: source build failed ($dir/source-build.log)"; }
		echo "$s" >&3
	done

	[[ $upload -eq 1 ]] || return 0
	local dputopts=()
	[[ $simulate -eq 1 ]] && dputopts=(--simulate)
	for s in "${series[@]}"; do
		echo "==> dput $PPA $s"
		dput "${dputopts[@]}" "$PPA" "$out/$s"/oans_*_source.changes
	done
}

if [[ $inside -eq 1 ]]; then
	build_sources 3>"$out/.series"
	exit 0
fi

# --- host: run the tools part here or in the container --------------------------
if [[ $upload -eq 1 ]]; then
	git -C "$src" rev-parse --git-dir >/dev/null 2>&1 || die "$src is not a git checkout"
	[[ -z $(git -C "$src" status --porcelain -- packaging/debian) ]] \
		|| die "packaging/debian has uncommitted changes; an upload builds from a commit"
	echo "==> packaging from commit $(git -C "$src" rev-parse HEAD)"
	git -C "$src" merge-base --is-ancestor HEAD origin/main 2>/dev/null \
		|| echo "ppa-upload: warning: HEAD is not on origin/main" >&2
fi
have_tools=1
for t in dpkg-buildpackage dh dput ubuntu-distro-info; do
	command -v "$t" >/dev/null 2>&1 || have_tools=0
done

if [[ $sign -eq 1 ]]; then
	gpg --list-secret-keys "$key" >/dev/null 2>&1 \
		|| die "no secret key for '$key' in gpg (pass --key, or --no-sign to test)"
	# A passphrase prompt (pinentry) goes to the agent's startup tty, which
	# may be another terminal's; point it at this one.
	GPG_TTY=$(tty 2>/dev/null || true)
	export GPG_TTY
	gpg-connect-agent updatestartuptty /bye >/dev/null 2>&1 || true
fi

if [[ $have_tools -eq 1 ]]; then
	build_sources 3>"$out/.series"
else
	command -v podman >/dev/null 2>&1 || die "neither the Debian tools nor podman are installed"
	if ! podman image exists "$TOOLS_IMAGE"; then
		echo "==> building $TOOLS_IMAGE"
		podman build -q -t "$TOOLS_IMAGE" - >/dev/null <<-EOF
			FROM docker.io/library/ubuntu:latest
			RUN apt-get update && DEBIAN_FRONTEND=noninteractive \
			    apt-get install -y --no-install-recommends $TOOLS_PKGS \
			    && rm -rf /var/lib/apt/lists/*
		EOF
	fi
	run=(podman run --rm -i --security-opt label=disable
		-v "$src:/src:ro" -v "$out:/out")
	inner=(bash /src/scripts/ppa-upload.sh --inside --out /out --rev "$rev" --key "$key")
	[[ $upload -eq 0 ]] && inner+=(--no-upload)
	[[ $sign -eq 0 ]] && inner+=(--no-sign)
	[[ $simulate -eq 1 ]] && inner+=(--simulate)
	if [[ $sign -eq 1 ]]; then
		# The agent's extra socket: it signs, but cannot export keys or change
		# the agent's setup. The container gets only the public key, trusted
		# as the host trusts its own key, or dput calls the signature invalid.
		sock=$(gpgconf --list-dirs agent-extra-socket)
		[[ -S $sock ]] || die "no gpg-agent extra socket at $sock"
		pub=$(mktemp)
		trap 'rm -f "$pub"' EXIT
		gpg --export "$key" > "$pub"
		fpr=$(gpg --with-colons --fingerprint "$key" | awk -F: '/^fpr/ { print $10; exit }')
		run+=(-v "$sock:/run/host-gpg-agent" -v "$pub:/run/pubkey.gpg:ro" -e "OWNER_FPR=$fpr")
		# gpg looks for the agent's socket in its home directory. The
		# container's shell expands $OWNER_FPR, hence the single quotes.
		# shellcheck disable=SC2016
		prep='mkdir -m 700 -p /root/.gnupg && ln -s /run/host-gpg-agent /root/.gnupg/S.gpg-agent \
			&& gpg --batch --quiet --import /run/pubkey.gpg \
			&& echo "$OWNER_FPR:6:" | gpg --quiet --import-ownertrust && '
	else
		prep=''
	fi
	"${run[@]}" "$TOOLS_IMAGE" bash -c "$prep\"\$@\"" bash "${inner[@]}" "${series[@]}"
fi
mapfile -t built < "$out/.series"

# --- --check: binary build, lintian, install, per series ------------------------
[[ $check -eq 1 ]] || { echo "source packages in $out"; exit 0; }
command -v podman >/dev/null 2>&1 || die "--check needs podman"
status=0
for s in "${built[@]}"; do
	dir=$out/$s
	image=docker.io/library/ubuntu:$s
	echo "==> $s: binary build in a clean $image"
	rm -rf "$dir/check" && mkdir -p "$dir/check"
	cp -L "$dir"/oans_*.dsc "$dir"/oans_*.debian.tar.* "$dir"/oans_*.orig.tar.gz \
		"$dir"/oans_*_source.changes "$dir/check/"
	if ! podman run --rm --security-opt label=disable -v "$dir/check:/build" -w /build \
		-e DEBIAN_FRONTEND=noninteractive \
		-e DEB_BUILD_OPTIONS="${DEB_BUILD_OPTIONS:-parallel=4}" "$image" bash -ec '
			apt-get update -qq
			apt-get install -y -qq --no-install-recommends dpkg-dev lintian >/dev/null
			apt-get build-dep -y -qq ./oans_*.dsc >/dev/null
			dpkg-source -x oans_*.dsc src >/dev/null
			(cd src && dpkg-buildpackage -b -us -uc) > binary-build.log 2>&1 \
				|| { tail -n 40 binary-build.log; exit 1; }
			dpkg -c oans_*.deb > contents.txt
			# All tags, explained, in lintian.txt; the tag lines here. Its
			# exit status also counts warnings, so the E: lines decide.
			lintian --info --display-info --display-experimental --pedantic \
				oans_*.dsc oans_*.changes oans_*.deb > lintian.txt 2>&1 || true
			sed -n "/^[EWIPX]: /p" lintian.txt | sort -u
			if grep -q "^E: " lintian.txt; then exit 3; fi
		'; then
		echo "$s: binary build or lintian FAILED (logs in $dir/check)" >&2
		status=1
		continue
	fi
	echo "==> $s: install and run in a fresh $image"
	got=$(podman run --rm --security-opt label=disable -v "$dir/check:/build:ro" \
		-e DEBIAN_FRONTEND=noninteractive "$image" bash -ec '
			apt-get update -qq
			apt-get install -y -qq /build/oans_*.deb >/dev/null
			oans --version
			if command -v duperemove >/dev/null; then
				echo "duperemove is installed by the oans package"
				exit 1
			fi
		') || { echo "$s: install FAILED" >&2; status=1; continue; }
	echo "$got"
	if [[ $(grep -c "^oans v$upstream\$" <<<"$got") -ne 1 ]]; then
		echo "$s: --version does not print 'oans v$upstream'" >&2
		status=1
	fi
done
exit $status
