# oans

**Fast, safe, set-and-forget deduplication for btrfs and XFS.**

[![CI](https://github.com/martinus/oans/actions/workflows/ci.yml/badge.svg)](https://github.com/martinus/oans/actions/workflows/ci.yml)
[![License: GPL v2](https://img.shields.io/badge/License-GPL_v2-blue.svg)](LICENSE)

<!-- The demo GIF is a GitHub attachment (on PR #409), not a repository file, so
     re-recording it does not grow the history. To replace it: run
     scripts/demo/record.sh (see its header; this one used copies of ~/.rustup,
     ~/.cargo, a Linux clone with its git objects, a `git archive` of Linux v6.12,
     AFLplusplus and bitcoin: 15 GB, 422k files), drag demo.gif into any issue or
     PR comment, and put the user-attachments URL below. -->
<p align="center">
  <img src="https://github.com/user-attachments/assets/38651df7-e4e8-483f-8fbe-7dc2936a3d65" width="900"
       alt="oans scanning a large tree, deduplicating it, and reporting the space reclaimed">
</p>

<img src="assets/logo.png" align="left" width="180"
     alt="The oans logo, designed and drawn by my 8-year-old daughter">

Got the same files in several places? Backups, snapshots, copies of photos,
build trees? oans finds the identical data and lets copies share the same space
on disk. Every file stays where it is and reads exactly as before.

oans ("one" in Austrian dialect; logo by my daughter) is a fork of
[duperemove](https://github.com/markfasheh/duperemove), made for running again
and again on a big tree such as a NAS, a backup disk or a build server.

<br clear="left">

> [!NOTE]
> **Your data is safe.** The kernel compares every range byte for byte before it
> shares it. A bug in oans can waste time or miss a duplicate, but it cannot
> corrupt a file.

## Install

**Fedora** 44, 45, rawhide ([Copr](https://copr.fedorainfracloud.org/coprs/martinus/oans/)):

```sh
sudo dnf copr enable martinus/oans
sudo dnf install oans
```

**Ubuntu** 22.04, 24.04, 26.04, 26.10 ([PPA](https://launchpad.net/~martin-ankerl/+archive/ubuntu/oans)):

```sh
sudo add-apt-repository ppa:martin-ankerl/oans
sudo apt install oans
```

**Arch Linux**: not on the AUR yet, but the
[PKGBUILD](packaging/aur/oans/PKGBUILD) is in this repository:

```sh
git clone https://github.com/martinus/oans && cd oans/packaging/aur/oans
makepkg -si
```

**Anything else**: grab the x86_64 tarball from the
[releases page](https://github.com/martinus/oans/releases), or
[build from source](#build-from-source).

## Use it

```sh
# First run: hash everything under /srv/data and deduplicate it
sudo oans -dr --hashfile=/var/cache/oans/data.hash /srv/data

# Every run after that: only changed files are read again
sudo oans --hashfile=/var/cache/oans/data.hash
```

The hashfile remembers the paths and options, so a re-run needs nothing else.
You can stop a run with Ctrl+C at any time; the next one picks up where it left
off.

To run it every week on its own, at the lowest priority:

```sh
sudo systemctl enable --now oans@data.timer
```

Setting up a NAS or home server? The
**[NAS quick-start guide](docs/nas-quickstart.md)** walks through it step by
step.

## See what it did

```sh
oans --stats   --hashfile=/var/cache/oans/data.hash   # what is stored, how much is duplicated
oans --history --hashfile=/var/cache/oans/data.hash   # space freed per run, and in total
```

Both are safe to run while a dedupe is in progress. `--json` gives the same
numbers for a dashboard.

## Why oans

- **Fast re-runs.** On a 722 GiB home directory with 5.4 million files, a
  re-run takes 92 seconds instead of 11 minutes with duperemove 0.15.2, and the
  first run 6.2 minutes instead of 35.
- **Fast dedupe on trees larger than RAM**, the usual case for a NAS: about 13×
  faster than duperemove.
- **Snapshots are nearly free.** A file whose data is already hashed in another
  snapshot is not read again.
- **Honest numbers.** The summary shows the disk space that was actually freed.
- **Works beside duperemove.** The options are nearly the same, so a script
  only needs `oans` in place of `duperemove`.

All measurements and how to repeat them: [benchmarks](docs/benchmarks.md).
Everything the fork changes:
[changes from duperemove](docs/changes-from-duperemove.md).

### oans or something else?

- **[bees](https://github.com/Zygo/bees)** runs all the time as a daemon over
  the whole filesystem. oans runs when you tell it to, on the folders you pick,
  and then leaves your disks alone.
- **ZFS dedupe** works as data is written but needs a big table in RAM (about
  1 to 5 GiB per TiB of data) and is hard to turn off. oans needs neither.

## Build from source

You need Linux 3.13 or newer and a btrfs or XFS filesystem.

```sh
# Fedora
sudo dnf install gcc make libatomic pkgconf-pkg-config glib2-devel sqlite-devel \
    xxhash-devel libuuid-devel libmount-devel libblkid-devel libbsd-devel
# Debian, Ubuntu
sudo apt install build-essential pkg-config libglib2.0-dev libsqlite3-dev \
    libxxhash-dev uuid-dev libmount-dev libblkid-dev libbsd-dev

make && sudo make install
sudo make install-systemd   # optional: the weekly timer
```

## More

- [Man page](docs/man/oans.md): every option, FAQ and examples (`man 8 oans`)
- [NAS quick-start](docs/nas-quickstart.md)
- [systemd timer](systemd/README.md)
- [Benchmarks](docs/benchmarks.md)
- [Changes from duperemove](docs/changes-from-duperemove.md)
- [Architecture](docs/architecture.md), for reading the source

## Thanks and license

All of the original design and code is by **Mark Fasheh** and the
[duperemove](https://github.com/markfasheh/duperemove) contributors; oans would
not exist without them. The fork's changes were developed with the help of AI
tools, and each one was reviewed, tested and benchmarked on real btrfs data
before it landed.

[GPL-2.0](LICENSE), like duperemove.
