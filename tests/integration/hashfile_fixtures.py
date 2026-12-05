"""Hashfiles written by older binaries, kept as SQL text.

Each fixture in fixtures/hashfile/ is a `.dump` of a hashfile that an old oans
(or upstream duperemove) wrote when it scanned TREE. The file's own header says
which binary, and whether it was a real build or a reconstruction.

`scripts/make-hashfile-fixture.py` writes them; test_hashfile_compat.py reads
them. Both go through this module, so the tree a fixture describes and the tree
a test lays out next to it are the same bytes.

Paths are stored under the ROOT placeholder, which a test replaces with its own
scratch tree, and the filesystem UUID as FS_UUID. What else ties a row to one
machine (inode, subvolume, the path hash of the new path, mtime) is patched or
reproduced by materialise().
"""

import hashlib
import os
import re
import sqlite3

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURE_DIR = os.path.join(HERE, "fixtures", "hashfile")

ROOT = "@ROOT@"
# The filesystem a hashfile is locked to (config fs_uuid): the machine's own,
# so neither kept in a fixture nor valid on another machine.
FS_UUID = "@FS_UUID@"

# name -> (seed, size). dup-a and dup-b share a seed: a whole-file pair. The
# sizes stay well above btrfs's inline limit, so each file has a real extent.
TREE = {
    "dup-a": ("dup", 65536),
    "dup-b": ("dup", 65536),
    "unique": ("unique", 24576),
}


def content(seed, size):
    """Deterministic bytes: SHA-256 in counter mode, stable across Pythons."""
    out = bytearray()
    i = 0
    while len(out) < size:
        out += hashlib.sha256(f"{seed}:{i}".encode()).digest()
        i += 1
    return bytes(out[:size])


def write_tree(root):
    os.makedirs(root, exist_ok=True)
    for name, (seed, size) in TREE.items():
        with open(os.path.join(root, name), "wb") as f:
            f.write(content(seed, size))


def fixture_path(name):
    return os.path.join(FIXTURE_DIR, name + ".sql")


def read_fixture(name):
    with open(fixture_path(name), encoding="utf-8") as f:
        return f.read()


def header(sql):
    """The `-- key: value` lines at the top of a fixture, as a dict."""
    out = {}
    for line in sql.splitlines():
        m = re.match(r"-- ([a-z_]+): (.*)$", line)
        if m:
            out.setdefault(m.group(1), m.group(2))
        elif not line.startswith("--"):
            break
    return out


def dump(hashfile, root, header_lines):
    """SQL text that rebuilds `hashfile`, with `root` as the placeholder.

    The pragmas iterdump() leaves out are put back by hand: the brand decides
    how oans treats the file, and an oans hashfile is in WAL mode.
    """
    con = sqlite3.connect(hashfile)
    try:
        app_id = con.execute("pragma application_id").fetchone()[0]
        user_version = con.execute("pragma user_version").fetchone()[0]
        journal = con.execute("pragma journal_mode").fetchone()[0]
        uuid = con.execute("select keyval from config "
                           "where keyname = 'fs_uuid'").fetchone()
        body = "\n".join(con.iterdump())
    finally:
        con.close()
    if ROOT in body or FS_UUID in body:
        raise ValueError("the hashfile already holds a placeholder")
    body = body.replace(root, ROOT)
    if uuid and uuid[0]:
        body = body.replace(f"'{uuid[0]}'", f"'{FS_UUID}'")
    lines = [f"-- {line}" if line else "--" for line in header_lines]
    lines += [f"-- journal_mode: {journal}",
              f"PRAGMA application_id = {app_id};",
              f"PRAGMA user_version = {user_version};",
              body,
              f"PRAGMA journal_mode = {journal};"]
    return "\n".join(lines) + "\n"


def columns(con, table):
    return [r[1] for r in con.execute(f"pragma table_info({table})")]


def materialise(sql, hashfile, root, reference):
    """Turn fixture `sql` into `hashfile`, describing the files under `root`.

    `root` must already hold TREE. `reference` is a hashfile the current oans
    wrote by scanning `root`: it knows each file's inode and subvolume on this
    machine, the path hash of its new name (the hash function is the same in
    every version that has the column) and the filesystem's UUID. The fixture's mtimes go onto the
    files, so an unchanged file reads as unchanged.
    """
    ref = sqlite3.connect(reference)
    try:
        ident = {name: (ino, subvol, path_hash) for name, ino, subvol, path_hash in
                 ref.execute("select filename, ino, subvol, path_hash from files")}
        uuid = ref.execute("select keyval from config "
                           "where keyname = 'fs_uuid'").fetchone()[0]
    finally:
        ref.close()

    con = sqlite3.connect(hashfile, isolation_level=None)
    try:
        con.executescript(sql.replace(ROOT, root).replace(FS_UUID, uuid))
        cols = columns(con, "files")
        rows = con.execute("select id, filename, mtime from files").fetchall()
        con.execute("begin")
        # Out of the way first: a file's new inode may be another row's old
        # one, and (ino, subvol) is UNIQUE.
        con.execute("update files set ino = -id")
        for fid, name, mtime in rows:
            if name not in ident:
                raise ValueError(f"fixture names {name}, not in the tree")
            ino, subvol, path_hash = ident[name]
            con.execute("update files set ino = ?, subvol = ? where id = ?",
                        (ino, subvol, fid))
            if "path_hash" in cols:
                con.execute("update files set path_hash = ? where id = ?",
                            (path_hash, fid))
            os.utime(name, ns=(mtime, mtime))
        con.execute("commit")
    finally:
        con.close()
