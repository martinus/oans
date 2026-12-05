#!/usr/bin/env python3
"""Write an old-format hashfile fixture for tests/integration/test_hashfile_compat.py.

Lays out the fixture tree (tests/integration/hashfile_fixtures.py) on the
scratch filesystem, scans it with BINARY - an old oans or duperemove you built
yourself - and dumps the hashfile as SQL into
tests/integration/fixtures/hashfile/NAME.sql:

    scripts/make-hashfile-fixture.py --binary ~/old/v1.6.0/oans \\
        --name oans-1.6.0 --made-by "oans v1.6.0, built from tag v1.6.0" --dedupe

The scratch directory must be on btrfs or XFS ($DUPEREMOVE_TEST_DIR, as for
the integration suite): oans refuses a tmpfs like /tmp. Build an old version
from `git archive <tag>` in a directory outside the worktree.
"""

import argparse
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "tests", "integration"))

import hashfile_fixtures as hf  # noqa: E402


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--binary", required=True, help="the old oans/duperemove")
    ap.add_argument("--name", required=True, help="fixture name, e.g. oans-1.6.0")
    ap.add_argument("--made-by", required=True,
                    help="which binary, and how it was built (goes in the header)")
    ap.add_argument("--dedupe", action="store_true", help="scan with -d")
    ap.add_argument("--app-id", type=lambda s: int(s, 0),
                    help="rebrand the result (a foreign-brand fixture)")
    ap.add_argument("--note", action="append", default=[],
                    help="another header line")
    ap.add_argument("--scratch", default=os.environ.get("DUPEREMOVE_TEST_DIR"),
                    help="btrfs/XFS directory to scan in (default $DUPEREMOVE_TEST_DIR)")
    args = ap.parse_args()
    if not args.scratch:
        ap.error("no --scratch and no DUPEREMOVE_TEST_DIR")
    # Each goes on one `--` comment line; a line break would end the comment.
    for text in [args.name, args.made_by] + args.note:
        if "\n" in text or "\r" in text:
            ap.error(f"a line break in {text!r}")
    # A bare name is looked up on PATH, as a shell would.
    binary = args.binary if "/" in args.binary else shutil.which(args.binary)
    if not binary:
        ap.error(f"{args.binary} not found on PATH")
    binary = os.path.abspath(binary)

    work = os.path.realpath(tempfile.mkdtemp(prefix="fixture.", dir=args.scratch))
    try:
        root = os.path.join(work, "tree")
        hashfile = os.path.join(work, "hashfile.db")
        hf.write_tree(root)
        subprocess.run(["sync"], check=True)
        cmd = [binary, "-r"] + (["-d"] if args.dedupe else []) + \
              ["--hashfile", hashfile, root]
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True)
        sys.stdout.write(proc.stdout)
        if proc.returncode:
            sys.exit(f"{args.binary} exited {proc.returncode}")
        if args.app_id is not None:
            con = sqlite3.connect(hashfile)
            try:
                con.execute(f"pragma application_id = {args.app_id}")
                con.commit()
            finally:
                con.close()

        shown = " ".join(["<binary>", "-r"] + (["-d"] if args.dedupe else []) +
                         ["--hashfile", "<hashfile>", hf.ROOT])
        header = [f"Hashfile fixture {args.name} (test_hashfile_compat.py).",
                  "",
                  f"made_by: {args.made_by}",
                  f"command: {shown}"]
        if args.app_id is not None:
            header.append(f"rebranded: application_id set to {args.app_id:#x} "
                          "after the scan")
        header += [f"note: {n}" for n in args.note]
        header += ["", "Written by scripts/make-hashfile-fixture.py; "
                   "regenerate rather than edit."]
        os.makedirs(hf.FIXTURE_DIR, exist_ok=True)
        with open(hf.fixture_path(args.name), "w", encoding="utf-8") as f:
            f.write(hf.dump(hashfile, root, header))
        print(f"wrote {hf.fixture_path(args.name)}")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
