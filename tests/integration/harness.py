"""Shared harness for the oans integration tests.

These tests drive the built ``oans`` binary against a scratch directory
tree and assert on the resulting hashfile (a SQLite database) and on actual
on-disk extent sharing. That is coverage the C unit tests cannot reach: the
scan/dedupe pipeline, incremental rescans, rename and hardlink handling,
excludes, sparse files, and end-to-end data integrity - including the two bugs
that motivated the suite (the batched-writer hardlink corruption and the
FIDEDUPERANGE EINVAL rejection), both of which only reproduce end to end.

Configuration via environment:
  DUPEREMOVE           path to the binary under test (default: repo ./oans)
  DUPEREMOVE_TEST_DIR  where scratch trees are created; must be on a reflink-
                       capable fs for the dedupe tests to run (default:
                       <repo>/.itest-scratch)
"""

import ctypes
import fcntl
import hashlib
import json
import os
import re
import shutil
import signal
import sqlite3
import struct
import subprocess
import tempfile
import time
import unittest

# --------------------------------------------------------------------------
# Locations
# --------------------------------------------------------------------------

_HERE = os.path.dirname(os.path.abspath(__file__))
REPO_DIR = os.path.abspath(os.path.join(_HERE, "..", ".."))
# Resolved now, while the cwd is still the repo: `make integration` passes a
# relative DUPEREMOVE=./oans, and a test that chdir()s (to exercise a relative
# --exclude, say) would otherwise fail to find the binary.
DUPEREMOVE = os.path.abspath(
    os.environ.get("DUPEREMOVE", os.path.join(REPO_DIR, "oans")))
TEST_ROOT = os.environ.get("DUPEREMOVE_TEST_DIR", os.path.join(REPO_DIR, ".itest-scratch"))

OANS_APP_ID = 0x6F616E73  # ascii "oans", a hashfile's application_id

# oans exits 0 even after per-file failures, so we scan its output for
# these signatures rather than trusting the exit code.
_ERROR_RE = re.compile(
    r"Invalid argument|constraint failed|Database error|FAILURE|unable to|Error [0-9]",
    re.IGNORECASE,
)
_NET_CHANGE_RE = re.compile(r"net change in shared extents of:\s*(\d+)")
# The -q one-liner, "Reclaimed 1.0 MiB across 1 group in 0.4s", and the
# Summary table's rows, "  Reclaimed     1.0 MiB" and "  Duplicate groups  1"
# (counts grouped by thousands: "16,547"). The size is human_size()-rendered
# ("1.0 MiB", "512 B"), so assert on the rendered string; for exact bytes use
# reclaimed_bytes() below.
_RECLAIMED_QUIET_RE = re.compile(
    r"Reclaimed ([\d.]+ [A-Za-z]+) across (\d+) group")
_RECLAIMED_ROW_RE = re.compile(r"^ +Reclaimed +([\d.]+ [A-Za-z]+)$", re.M)
_GROUPS_ROW_RE = re.compile(r"^ +Duplicate groups +([\d,]+)$", re.M)
_ALREADY_SHARED_RE = re.compile(r"Already shared +([\d,]+) +files? skipped")

# What a sanitizer build prints on a finding. ASAN and UBSAN abort (see
# SANITIZE_RUN in the Makefile), but ThreadSanitizer runs with
# halt_on_error=0 and only changes the exit status at the very end - so a
# test that never looks at the status passed with a race report in its output.
_SANITIZER_RE = re.compile(
    r"(?:ERROR|WARNING): \w*Sanitizer|^SUMMARY: \w+Sanitizer|runtime error: ",
    re.MULTILINE)


def sanitizer_findings(output):
    """The lines of `output` (str or bytes) that report a sanitizer finding."""
    if isinstance(output, bytes):
        output = output.decode("utf-8", "replace")
    return [ln for ln in output.splitlines() if _SANITIZER_RE.search(ln)]


def file_flags():
    """The FILE_* bits of src/file_flags.h, FILE_SCAN_CHECKED being the OR of
    the flags its #define names."""
    with open(os.path.join(REPO_DIR, "src", "file_flags.h")) as f:
        text = f.read().replace("\\\n", " ")
    flags = {name: int(value, 0) for name, value in
             re.findall(r"#define\s+(FILE_\w+)\s+(0x[0-9a-fA-F]+|\d+)\s*$",
                        text, re.M)}
    expr = re.search(r"#define\s+FILE_SCAN_CHECKED\s+\(([^)]*)\)", text).group(1)
    flags["FILE_SCAN_CHECKED"] = 0
    for name in expr.split("|"):
        flags["FILE_SCAN_CHECKED"] |= flags[name.strip()]
    return flags


FILE_FLAGS = file_flags()


def summary_rows(out):
    """The Summary table's rows: label -> its figures, e.g. 'Files scanned'
    -> ['4', '3.0 MiB']. A size or a time keeps its unit."""
    rows = {}
    lines = out.splitlines()
    start = lines.index("Summary") + 1
    for line in lines[start:]:
        if not line.startswith("  "):
            break
        label, _, rest = line.strip().partition("  ")
        rows[label] = re.findall(r"[\d.,]+(?: [A-Za-z]+)?", rest)
    return rows


# --------------------------------------------------------------------------
# FIEMAP - read a file's physical extents to detect reflink sharing.
#
# We ask the kernel directly (same mechanism filefrag uses) instead of parsing
# a CLI: two files "share storage" when they report a common physical extent.
# --------------------------------------------------------------------------

def _ioc(direction, typ, nr, size):
    # Linux _IOC encoding: dir(2) | size(14) | type(8) | nr(8).
    return (direction << 30) | (size << 16) | (typ << 8) | nr


_FIEMAP_HDR = struct.Struct("<QQLLLL")   # start,length,flags,mapped,count,reserved
_FIEMAP_EXT = struct.Struct("<QQQQQLLLL")  # logical,physical,length,resv64[2],flags,resv[3]
_FS_IOC_FIEMAP = _ioc(3, ord("f"), 11, _FIEMAP_HDR.size)  # _IOWR('f', 11, struct fiemap)

_FIEMAP_FLAG_SYNC = 0x0001
# Extent flags whose physical offset is not real storage we can compare.
_FIEMAP_EXTENT_UNKNOWN = 0x0002
_FIEMAP_EXTENT_DELALLOC = 0x0004
_FIEMAP_EXTENT_DATA_INLINE = 0x0200
_NO_PHYS = _FIEMAP_EXTENT_UNKNOWN | _FIEMAP_EXTENT_DELALLOC | _FIEMAP_EXTENT_DATA_INLINE


def fiemap_extents_fd(fd, sync=True):
    """Like fiemap_extents(), but on an already-open fd. Lets callers reach a
    file whose absolute path exceeds PATH_MAX (opened via a dir_fd), #117.
    `sync=False` maps the file as it is, unflushed data included."""
    req = _FIEMAP_FLAG_SYNC if sync else 0
    # extent_count=0 makes the kernel report only the total extent count
    # (it never fills more than fm_extent_count, so a single sized guess can
    # silently truncate). Count first, then fetch exactly that many.
    buf = bytearray(_FIEMAP_HDR.size)
    _FIEMAP_HDR.pack_into(buf, 0, 0, 0xFFFFFFFFFFFFFFFF, req, 0, 0, 0)
    fcntl.ioctl(fd, _FS_IOC_FIEMAP, buf, True)
    count = _FIEMAP_HDR.unpack_from(buf, 0)[3]
    if count == 0:
        return []

    buf = bytearray(_FIEMAP_HDR.size + count * _FIEMAP_EXT.size)
    _FIEMAP_HDR.pack_into(buf, 0, 0, 0xFFFFFFFFFFFFFFFF, req, 0, count, 0)
    fcntl.ioctl(fd, _FS_IOC_FIEMAP, buf, True)
    mapped = _FIEMAP_HDR.unpack_from(buf, 0)[3]

    out = []
    for i in range(mapped):
        logical, physical, length, _r0, _r1, flags, *_ = \
            _FIEMAP_EXT.unpack_from(buf, _FIEMAP_HDR.size + i * _FIEMAP_EXT.size)
        out.append((logical, physical, length, flags))
    return out


def fiemap_extents(path, dir_fd=None, sync=True):
    """Return [(logical, physical, length, flags), ...] for path's data extents.

    Holes are not returned by FIEMAP, so every entry is real data. Uses
    FIEMAP_FLAG_SYNC so results are stable right after writes. Pass dir_fd to
    reach a file whose absolute path exceeds PATH_MAX (#117) -- the test process
    cannot name those either.
    """
    fd = os.open(path, os.O_RDONLY, dir_fd=dir_fd)
    try:
        return fiemap_extents_fd(fd, sync)
    finally:
        os.close(fd)


def phys_extents(path, dir_fd=None):
    """Set of physical start offsets of path's real (allocated) data extents."""
    return {phys for _log, phys, _len, flags in fiemap_extents(path, dir_fd)
            if not (flags & _NO_PHYS)}


def block_map(path, bs=4096):
    """Physical block of each mapped logical block of path."""
    return {(lo + k) // bs: (ph + k) // bs
            for lo, ph, ln, _ in fiemap_extents(path)
            for k in range(0, ln, bs)}


def files_share(a, b, dir_fd=None):
    """True if a and b have at least one physical extent in common (reflinked)."""
    return bool(phys_extents(a, dir_fd) & phys_extents(b, dir_fd))


def physical_footprint(directory):
    """Bytes of distinct physical storage the files under `directory` reference.

    The union of [physical, physical+length) over every regular file's real
    extents, so storage that several files share is counted once. Reducing this
    number is dedupe's entire job, which makes the drop across a run the ground
    truth to check a reported "Reclaimed" against - arrived at from the kernel's
    extent maps, independently of anything oans computes.

    Only meaningful for incompressible data: on a compressed filesystem
    fe_length is the *logical* length while fe_physical is a disk address, so
    the ranges are not real disk ranges. Callers write os.urandom(), which btrfs
    detects as incompressible and stores raw even under compress=zstd.
    """
    ranges = []
    for root, _dirs, names in os.walk(directory):
        for name in names:
            p = os.path.join(root, name)
            if os.path.islink(p) or not os.path.isfile(p):
                continue
            ranges.extend((phys, phys + length)
                          for _log, phys, length, flags in fiemap_extents(p)
                          if not (flags & _NO_PHYS))

    total = 0
    start = end = None
    for lo, hi in sorted(ranges):
        if end is not None and lo <= end:
            end = max(end, hi)
            continue
        if end is not None:
            total += end - start
        start, end = lo, hi
    return total + (end - start if end is not None else 0)


# --------------------------------------------------------------------------
# Reflink support probe
# --------------------------------------------------------------------------

def reflink_supported(directory=TEST_ROOT):
    os.makedirs(directory, exist_ok=True)
    # In a directory of its own: with fixed names, two suites sharing
    # `directory` deleted each other's probe and skipped the dedupe tests.
    with tempfile.TemporaryDirectory(prefix=".reflink_probe_",
                                     dir=directory) as d:
        a, b = os.path.join(d, "a"), os.path.join(d, "b")
        with open(a, "wb") as f:
            f.write(b"probe")
        rc = subprocess.run(["cp", "--reflink=always", a, b],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode
        return rc == 0


# Evaluated once; dedupe tests are decorated with @requires_reflink.
REFLINK = reflink_supported()
requires_reflink = unittest.skipUnless(
    REFLINK, "scratch filesystem has no reflink support (needed for dedupe)")


def _is_wrapper_script(path):
    try:
        with open(path, "rb") as f:
            return f.read(2) == b"#!"
    except OSError:
        return False


# Under make integration-valgrind, DUPEREMOVE is a shell wrapper: a signal sent
# to the child reaches the script, not oans. For tests that signal oans.
UNDER_WRAPPER = _is_wrapper_script(DUPEREMOVE)
requires_real_binary = unittest.skipIf(
    UNDER_WRAPPER,
    "DUPEREMOVE is a wrapper script, not the binary")


# --------------------------------------------------------------------------
# Filesystem type probe
# --------------------------------------------------------------------------

def scratch_fstype(directory=TEST_ROOT):
    """Filesystem type of the scratch dir, per `stat -f` (e.g. 'btrfs', 'xfs')."""
    os.makedirs(directory, exist_ok=True)
    return subprocess.run(["stat", "-f", "-c", "%T", directory],
                          capture_output=True, text=True).stdout.strip()


# btrfs is copy-on-write, so an in-place overwrite of alternate blocks splits a
# file into many physical extents; xfs overwrites in place instead. So this is
# for a test that fragments a file *by rewriting part of it*, and for nothing
# else. It is not what a test needs merely to get more than one extent: writing
# around a hole does that anywhere (#242, and see make_sparse), and this comment
# claimed the opposite for long enough to keep an extent-pass test off xfs.
# (btrfs is reflink-capable, so this implies @requires_reflink.)
BTRFS = scratch_fstype() == "btrfs"
requires_btrfs = unittest.skipUnless(
    BTRFS, "test needs btrfs (copy-on-write fragmentation)")


def btrfs_ok(*args):
    """Run `btrfs <args>` quietly; True on success."""
    return subprocess.run(["btrfs", *args], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0


# --------------------------------------------------------------------------
# Base test case
# --------------------------------------------------------------------------

_libc = ctypes.CDLL("libc.so.6", use_errno=True)

# fallocate(2) mode bits - the os module exposes posix_fallocate() only.
_FALLOC_FL_KEEP_SIZE = 0x01
_FALLOC_FL_PUNCH_HOLE = 0x02

# off_t is 64-bit; without this ctypes passes the offsets as int and a hole
# past 2 GiB lands somewhere else entirely.
_libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int,
                            ctypes.c_longlong, ctypes.c_longlong]


def punch_hole(fd, offset, length):
    """Punch a real hole into fd, keeping the file size.

    Raises rather than returning a status: a fixture that silently failed to
    punch would leave a file with no hole in it, and every assertion about
    holes would then pass by not being about anything.
    """
    if _libc.fallocate(fd, _FALLOC_FL_PUNCH_HOLE | _FALLOC_FL_KEEP_SIZE,
                       offset, length):
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err),
                      f"punch_hole(offset={offset}, length={length})")


def preallocate_past_eof(fd, offset, length):
    """Preallocate [offset, offset+length) without changing the file size,
    as `fallocate -n` does. Raises on failure, like punch_hole()."""
    if _libc.fallocate(fd, _FALLOC_FL_KEEP_SIZE, offset, length):
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err),
                      f"preallocate_past_eof(offset={offset}, length={length})")


def _settle_scratch():
    """syncfs() the scratch filesystem so FIEMAP sees real extents.

    A test builds files and hands them straight to a scan that asserts on their
    extents. Under delayed allocation those extents may not exist yet when oans
    maps the file - it correctly records none, and the test reads the shortfall
    as a scanner bug. Running the suite in parallel pushes writeback far enough
    behind to lose this routinely: test_sparse_file_scans failed 4 runs in 12,
    and test_hardlink_pair_does_not_empty_hashfile saw 381 of 401 extents.

    Once per oans invocation, not once per file: fsync()ing each created file
    costs a journal commit apiece and took the suite from 5.4s to 18s, where one
    syncfs() of the whole scratch is a single syscall for the same guarantee.
    """
    fd = os.open(TEST_ROOT, os.O_RDONLY)
    try:
        _libc.syncfs(fd)
    finally:
        os.close(fd)


def _has_test_hooks():
    """Whether DUPEREMOVE was built with the test hooks (#295): a
    `make TEST_HOOKS=0` build says "without test hooks" in --version."""
    try:
        out = subprocess.run([DUPEREMOVE, "--version"], capture_output=True,
                             text=True).stdout
    except OSError:
        return True
    return "without test hooks" not in out


HAS_TEST_HOOKS = _has_test_hooks()

# OANS_TEST_HOOK_LIST in src/test_hooks.h, which scripts/lint-test-hooks.py
# checks this against. Not the two oans reads in every build:
# DUPEREMOVE_SCAN_STATS and DUPEREMOVE_NO_LAYOUT_COPY.
TEST_HOOK_VARS = frozenset((
    "DUPEREMOVE_BLOCK_BATCH", "DUPEREMOVE_CHECKPOINT_BYTES",
    "DUPEREMOVE_CHECKPOINT_PAUSE", "DUPEREMOVE_CHECKPOINT_STOP",
    "DUPEREMOVE_DEDUPE_DELAY_MS", "DUPEREMOVE_FIEMAP_UNSTABLE",
    "DUPEREMOVE_FILES_PER_PASS",
    "DUPEREMOVE_FORCE_FS_PROBE", "DUPEREMOVE_HASH_AWAIT_FRAME",
    "DUPEREMOVE_INTERRUPT_AFTER",
    "DUPEREMOVE_LISTING_REFRESH",
    "DUPEREMOVE_OLD_HOLE_DIGESTS",
    "DUPEREMOVE_INTERRUPT_AFTER_BATCHES", "DUPEREMOVE_INTERRUPT_HOLD",
    "DUPEREMOVE_INTERRUPT_SIGNAL",
    "DUPEREMOVE_POOL_SPAWN_FAIL", "DUPEREMOVE_SEARCH_DELAY_MS",
    "DUPEREMOVE_WRITE_FAIL_AT",
    "DUPEREMOVE_WRITE_FAIL_LOSES_BATCH",
))


def skip_without_hooks(env):
    """Skip the running test if `env` sets a hook the binary was built
    without: the run would silently ignore it and test something else.
    Raising SkipTest from inside a test is what skipTest() does."""
    if env and not HAS_TEST_HOOKS and TEST_HOOK_VARS & set(env):
        raise unittest.SkipTest("needs a binary built with test hooks "
                                "(TEST_HOOKS=1)")


class DuperemoveTest(unittest.TestCase):
    """Base class: a fresh scratch dir + hashfile per test, plus helpers."""

    # Set True on a class whose assertions depend on the *physical* extent
    # layout the kernel happens to produce - which extents a file ended up in,
    # or fiemap counts. Concurrent I/O perturbs btrfs writeback enough
    # that the layout the setup intends is not the one it gets, so tests/run.py
    # holds these back and runs them one at a time after the pool drains.
    # Per-test scratch isolation is *not* what this is for; that already works.
    serial = False

    @classmethod
    def setUpClass(cls):
        if not (os.path.isfile(DUPEREMOVE) and os.access(DUPEREMOVE, os.X_OK)):
            raise unittest.SkipTest(f"oans binary not found: {DUPEREMOVE}")
        os.makedirs(TEST_ROOT, exist_ok=True)

    def setUp(self):
        self.work = tempfile.mkdtemp(prefix="work.", dir=TEST_ROOT)
        self.hf = os.path.join(self.work, "hashfile.db")
        self.out = ""       # combined output of the last dm() call
        self.rc = 0         # its exit code
        self._subvols = []  # created via subvol()/snapshot(), see tearDown

    def tearDown(self):
        # Innermost first: a snapshot must go before the subvolume it lives in.
        for path in reversed(self._subvols):
            self.delete_subvol(path)
        shutil.rmtree(self.work, ignore_errors=True)

    # -- running oans ------------------------------------------------

    def dm(self, *args, hashfile=True, stdin=None, env=None, quiet=True,
           text=True, timeout=None, settle=True, preexec_fn=None):
        """Run oans; capture combined output in self.out and code in self.rc.

        Pass stdin=<str> to feed the process on standard input (e.g. a "-"
        file list), or env={...} to add environment variables for this run.
        Runs with -q by default (terse output); pass quiet=False to get the
        full human summary block (e.g. to assert on the 'Reclaimed' line).

        text=False leaves self.out as raw bytes, for the tests that assert on
        exactly which bytes reached the terminal (#202) - decoding would hide
        the thing under test.

        timeout=<seconds> kills oans and fails the test when it runs longer,
        for a test whose failure mode is a hang.

        settle=False skips the syncfs() below, for a test about what oans
        does with data that is not on disk yet.

        preexec_fn runs in the child before oans does, to set a limit, say. A
        signal it ignores stays ignored: Python would restore SIGXFSZ.
        """
        skip_without_hooks(env)
        if settle:
            _settle_scratch()   # the tree must be on disk before oans maps it
        cmd = [DUPEREMOVE, "--io-threads=4"]
        if quiet:
            cmd.insert(1, "-q")
        if hashfile:
            cmd += ["--hashfile", self.hf]
        cmd += list(args)
        run_env = None
        if env:
            run_env = dict(os.environ, **env)
        proc = subprocess.run(cmd, input=stdin, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=text, env=run_env,
                              timeout=timeout, preexec_fn=preexec_fn,
                              restore_signals=preexec_fn is None)
        self.out = proc.stdout
        self.rc = proc.returncode
        self.assertNoSanitizerReport(self.out)
        return self.out

    def dm_killed_when(self, reached, *args, env=None):
        """Run oans and SIGKILL it once reached() is true. A test that uses it
        is @requires_real_binary: the signal must reach oans, no wrapper."""
        skip_without_hooks(env)
        p = subprocess.Popen(
            [DUPEREMOVE, "-q", "--hashfile", self.hf, *args],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            env=dict(os.environ, **(env or {})))
        try:
            deadline = time.monotonic() + 60
            while not reached():
                self.assertIsNone(p.poll(), "the run ended before the kill")
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.002)
        finally:
            p.kill()
            p.wait()
        self.assertEqual(-signal.SIGKILL, p.returncode)

    def assertNoSanitizerReport(self, output):
        """Fail if `output` carries a sanitizer finding, whatever the test
        then goes on to assert about the run."""
        hits = sanitizer_findings(output)
        if hits:
            self.fail("sanitizer report:\n    " + "\n    ".join(hits[:20]))

    def scan(self, path, *extra):
        return self.dm("-r", path, *extra)

    def dedupe(self, path, *extra):
        return self.dm("-rd", path, *extra)

    def dedupe_as_recorded(self, *extra, **dm_args):
        """Dedupe the hashfile's rows as they are: the run scans only an empty
        directory, so whatever happened to the tree since goes unnoticed."""
        empty = self.path("empty")
        os.makedirs(empty, exist_ok=True)
        return self.dm("-rd", *extra, empty, **dm_args)

    def assertDmOk(self, msg=None):
        """Fail if the last run exited non-zero or printed an error signature.

        The exit code matters as much as the output: a crash (SIGABRT from an
        abort_on(), SIGSEGV) still prints everything up to the point it died, so
        an output-only check reads a fatal run as a clean one and the test only
        fails later -- on some downstream assertion, with a misleading message
        -- or not at all.
        """
        if self.rc != 0:
            how = (f"killed by signal {-self.rc}" if self.rc < 0
                   else f"exit status {self.rc}")
            tail = "\n    ".join(self.out.splitlines()[-15:])
            self.fail((msg or "oans failed") + f" ({how}):\n    " + tail)

        hits = [ln for ln in self.out.splitlines() if _ERROR_RE.search(ln)]
        if hits:
            detail = "\n    ".join(hits)
            self.fail((msg or "oans reported errors") + ":\n    " + detail)

    def net_change(self):
        """Last reported net-change value as int, or None if not printed.

        oans omits the line entirely when there was nothing to dedupe.
        """
        vals = _NET_CHANGE_RE.findall(self.out)
        return int(vals[-1]) if vals else None

    def assertNoNewSharing(self):
        """The last dedupe added no sharing (explicit 0, or no line at all)."""
        nc = self.net_change()
        self.assertIn(nc, (None, 0), f"expected no new sharing, got {nc}")

    def reclaimed_summary(self):
        """`(size_str, groups)` from the human 'Reclaimed' summary line, or None.

        size_str is the rendered human figure (e.g. '1.0 MiB') — the honest
        disk-freed amount, one physical copy kept per group. Reads both the
        -q one-liner (#148) and the full Summary table; returns None when the
        one-liner said there was nothing to dedupe (the table says '0 B' and
        0 groups instead). For exact byte assertions use reclaimed_bytes().
        """
        m = _RECLAIMED_QUIET_RE.search(self.out)
        if m:
            return (m.group(1), int(m.group(2)))
        size = _RECLAIMED_ROW_RE.search(self.out)
        groups = _GROUPS_ROW_RE.search(self.out)
        if size and groups:
            return (size.group(1), int(groups.group(1).replace(",", "")))
        return None

    def reclaimed_bytes(self):
        """Exact bytes freed, from the hashfile's --json metrics.

        The human summary rounds ('1.0 MiB'); this is the figure to assert on.
        Runs oans again, so it needs a hashfile the previous run wrote to.
        """
        return json.loads(self.dm("--json"))["reclaimed_total_bytes"]

    def assertReclaimed(self, msg=None):
        """The last run freed something."""
        summary = self.reclaimed_summary()
        self.assertTrue(summary and summary[0] != "0 B",
                        (msg or "expected something to be reclaimed") +
                        f", got {summary}")

    def assertReclaimedNothing(self, msg=None):
        """The last run freed nothing: the table's '0 B', or -q's 'Nothing to
        deduplicate (...)' line. No figure at all otherwise fails: a summary
        that went missing is not a run that freed nothing."""
        summary = self.reclaimed_summary()
        if summary is None:
            self.assertIn("Nothing to deduplicate (", self.out,
                          (msg or "expected nothing to be reclaimed") +
                          ", and the run printed no summary")
            return
        self.assertEqual("0 B", summary[0],
                         (msg or "expected nothing to be reclaimed") +
                         f", got {summary}")

    def already_shared(self):
        """Count from the 'Already shared N files skipped' summary line.

        Zero when the line is absent, which is also what oans prints when no
        destination was skipped.
        """
        m = _ALREADY_SHARED_RE.search(self.out)
        return int(m.group(1).replace(",", "")) if m else 0

    # -- hashfile (SQLite) inspection --------------------------------------

    def hf_query(self, sql, params=()):
        # NB: `with sqlite3.connect(...)` commits but does NOT close the
        # connection - a lingering reader would hold a WAL lock and block a
        # later oans run (e.g. its VACUUM). Close it explicitly.
        con = sqlite3.connect(self.hf)
        try:
            return con.execute(sql, params).fetchall()
        finally:
            con.close()

    def hf_exec(self, sql, params=()):
        """Modify the hashfile behind oans's back, to set up a state that only
        arises from an event a test cannot stage (a hash-library upgrade, a
        defragmentation between runs)."""
        con = sqlite3.connect(self.hf)
        try:
            con.execute(sql, params)
            con.commit()
        finally:
            con.close()

    def hf_count(self, table):
        return self.hf_query(f"select count(*) from {table}")[0][0]

    def hf_scalar(self, sql, params=()):
        rows = self.hf_query(sql, params)
        return rows[0][0] if rows else None

    def hf_config(self, name):
        """A value of the hashfile's config table, None when there is none."""
        return self.hf_scalar("select keyval from config where keyname = ?",
                              (name,))

    def seqs(self):
        """Each file's dedupe_seq."""
        return dict(self.hf_query("select filename, dedupe_seq from files"))

    @staticmethod
    def _wait_until_blocked_on(path, *procs, limit=20.0):
        """True once as many processes as `procs` hold `path` open and sleep in
        a retry - which is SQLite's busy handler, the lock having been met. Any
        processes: under the valgrind wrapper oans is a child of a proc, not
        the proc itself. False when one of them ends first. Bounded well inside
        oans's 30 s busy timeout."""
        def holds(pid):
            try:
                return any(os.readlink(f"/proc/{pid}/fd/{fd}") == path
                           for fd in os.listdir(f"/proc/{pid}/fd"))
            except OSError:
                return False

        def sleeping(pid):
            try:
                for tid in os.listdir(f"/proc/{pid}/task"):
                    with open(f"/proc/{pid}/task/{tid}/wchan") as f:
                        if "nanosleep" in f.read():
                            return True
            except OSError:
                pass
            return False

        deadline = time.monotonic() + limit
        while (time.monotonic() < deadline and
               all(p.poll() is None for p in procs)):
            if sum(holds(pid) and sleeping(pid) for pid in
                   filter(str.isdigit, os.listdir("/proc"))) >= len(procs):
                return True
            time.sleep(0.02)
        return False

    def files_fingerprint(self):
        """Stable digest over the files table identity columns."""
        rows = self.hf_query(
            "select filename, ino, subvol, size, quote(digest), flags "
            "from files order by filename")
        return hashlib.sha256(repr(rows).encode()).hexdigest()

    def blocks_fingerprint(self):
        rows = self.hf_query(
            "select f.filename, b.loff, quote(b.digest) from blocks b "
            "join files f on f.id = b.fileid order by f.filename, b.loff")
        return hashlib.sha256(repr(rows).encode()).hexdigest()

    def fingerprints(self):
        """Everything a scan is supposed to have produced, as three digests.

        The comparison for "this hashfile is byte-identical to one built some
        other way" - an interrupted-then-resumed scan (#159, #201), a copied
        layout (#206), a bounded queue (#208). A wrong digest is invisible
        downstream, so nothing weaker than this catches one.
        """
        return (self.files_fingerprint(), self.extents_fingerprint(),
                self.blocks_fingerprint())

    def assertLikeAFreshScan(self, *args):
        """The hashfile holds what a scan with `args` stores in a new one."""
        got = self.fingerprints()
        used, self.hf = self.hf, self.path("fresh.db")
        try:
            self.drop_hashfile()
            self.dm(*args)
            self.assertDmOk("scan into a fresh hashfile")
            self.assertEqual(self.fingerprints(), got,
                             "not what a fresh scan stores")
        finally:
            self.hf = used

    def drop_hashfile(self):
        """Delete the hashfile and its WAL sidecars, so the next run starts
        from nothing. Removing only the .db leaves a -wal SQLite will replay."""
        for suffix in ("", "-wal", "-shm"):
            try:
                os.unlink(self.hf + suffix)
            except FileNotFoundError:
                pass

    def extents_fingerprint(self):
        rows = self.hf_query(
            "select f.filename, e.loff, e.len, quote(e.digest) from extents e "
            "join files f on f.id = e.fileid order by f.filename, e.loff")
        return hashlib.sha256(repr(rows).encode()).hexdigest()

    # -- on-disk sharing ---------------------------------------------------

    def assertShared(self, a, b, msg=None, dir_fd=None):
        self.assertTrue(files_share(a, b, dir_fd),
                        msg or f"expected {a} and {b} to share storage")

    def assertNotShared(self, a, b, msg=None, dir_fd=None):
        self.assertFalse(files_share(a, b, dir_fd),
                         msg or f"expected {a} and {b} to be independent")

    # -- data integrity ----------------------------------------------------

    def tree_digest(self, directory):
        """Digest over every regular file's relative path + contents."""
        h = hashlib.sha256()
        for root, _dirs, files in os.walk(directory):
            for name in sorted(files):
                p = os.path.join(root, name)
                if not os.path.isfile(p) or os.path.islink(p):
                    continue
                h.update(os.path.relpath(p, directory).encode())
                h.update(b"\0")
                with open(p, "rb") as f:
                    while chunk := f.read(1 << 20):
                        h.update(chunk)
        return h.hexdigest()

    # -- test-data builders ------------------------------------------------

    def path(self, *parts):
        """Absolute path under the scratch dir, creating parent directories."""
        p = os.path.join(self.work, *parts)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        return p

    def sync(self):
        """Flush to disk so FIEMAP / on-disk sharing checks see settled state."""
        subprocess.run(["sync"])

    def write(self, relpath, data):
        p = self.path(relpath)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def nocow(self, relpath, data):
        """A file with the NOCOW flag, which btrfs never shares with a normal
        one; it can only be set while the file is empty. One extent, since the
        target of a group is the file with the fewest."""
        p = self.write(relpath, b"")
        if subprocess.run(["chattr", "+C", p],
                          stderr=subprocess.DEVNULL).returncode:
            self.skipTest("chattr +C is not supported here")
        return self.contiguous(relpath, data, max_extents=1)

    def mkrand(self, relpath, size):
        return self.write(relpath, os.urandom(size))

    def mkdup(self, rel_a, rel_b, size):
        """Two byte-identical but independently-stored files (dedupe fodder)."""
        data = os.urandom(size)
        a = self.write(rel_a, data)
        b = self.write(rel_b, data)   # plain write never reflinks
        return a, b

    def make_sparse(self, relpath, head, hole, tail):
        """Write head bytes, a real hole of `hole` bytes, then tail bytes.

        The hole is punched rather than merely seeked over. XFS reserves blocks
        past the end of a buffered extending write - for these sizes, about the
        size of the gap - and reports the reservation as one DELALLOC record,
        so a seeked-over gap can come back mapped and the file has no hole at
        all on half the CI matrix. Punching says what is meant; the truncate
        drops whatever the last write reserved past EOF. Same recipe, and the
        same reason, as fm_open() in tests/unit/fixtures.h.

        A punched hole is also what puts head and tail in *separate extents* on
        a filesystem that does not fragment a file by itself, which is what
        lets an extent-pass test run somewhere other than btrfs (#242).

        `hole` and len(head) should be block multiples; an unaligned edge is
        zeroed rather than punched, which costs sparseness but not content.

        head/tail are bytes objects; pass the same ones to two calls to build
        identical, independently-stored sparse twins.
        """
        p = self.path(relpath)
        with open(p, "wb") as f:
            f.write(head)
            f.seek(len(head) + hole)
            f.write(tail)
            f.flush()               # punch after the writes, not before
            punch_hole(f.fileno(), len(head), hole)
            f.truncate(len(head) + hole + len(tail))
        return p

    def make_trailing_hole(self, relpath, data, size):
        """Write `data`, then extend the file to `size` so it ends in a hole."""
        p = self.path(relpath)
        with open(p, "wb") as f:
            f.write(data)
            f.truncate(size)
        return p

    def reflink(self, src_rel, dst_rel):
        """Make dst a reflink (shared-extent) copy of src; returns dst path."""
        src, dst = self.path(src_rel), self.path(dst_rel)
        subprocess.run(["cp", "--reflink=always", src, dst], check=True)
        return dst

    def hardlink(self, rel_src, rel_dst):
        dst = self.path(rel_dst)
        os.link(self.path(rel_src), dst)
        return dst

    # -- btrfs subvolumes --------------------------------------------------
    #
    # Subvolumes cannot be removed with rmtree (a read-only one refuses even
    # to have its files unlinked), so anything created here is tracked and
    # deleted with the ioctl in tearDown, innermost first (or, where that
    # needs privileges we lack, made writable and removed like a directory).

    def subvol(self, name):
        """Create a btrfs subvolume under the scratch dir; skips if it can't."""
        p = os.path.join(self.work, name)
        if not btrfs_ok("subvolume", "create", p):
            self.skipTest("cannot create a btrfs subvolume here")
        self._subvols.append(p)
        return p

    def delete_subvol(self, path):
        """Delete what subvol() or snapshot() made; tearDown does the rest."""
        if btrfs_ok("subvolume", "delete", path):
            return
        # Unprivileged, the delete fails with EPERM unless the fs is mounted
        # user_subvol_rm_allowed, and rmtree cannot unlink inside a read-only
        # snapshot - so they piled up in the scratch dir. The owner may clear
        # the flag, and an emptied subvolume rmdir()s.
        btrfs_ok("property", "set", "-ts", path, "ro", "false")
        shutil.rmtree(path, ignore_errors=True)

    def snapshot(self, src, name, readonly=True):
        """Snapshot `src` to `name`; read-only by default."""
        args = ["subvolume", "snapshot"] + (["-r"] if readonly else [])
        dst = os.path.join(self.work, name)
        self.assertTrue(btrfs_ok(*args, src, dst),
                        f"could not snapshot {src} into {name}")
        self._subvols.append(dst)
        return dst

    def contiguous(self, relpath, content, max_extents=2):
        """Write content as (nearly) one extent, or skip the test.

        A plain write lets writeback allocate in pieces, and while other
        writers share the filesystem (a parallel suite, a sanitizer or
        valgrind leg) those pieces interleave with theirs: an 8 MiB file came
        back as 6 extents and failed a setup assertion. Preallocating
        reserves the whole range in one allocation first. If free space is
        too fragmented to give one, that is the box, not oans: skip by name.
        """
        p = relpath if os.path.isabs(relpath) else self.path(relpath)
        for _ in range(3):
            fd = os.open(p, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o644)
            try:
                os.posix_fallocate(fd, 0, len(content))
                os.pwrite(fd, content, 0)
                os.fsync(fd)
            finally:
                os.close(fd)
            if len(fiemap_extents(p)) <= max_extents:
                return p
        self.skipTest(f"free space too fragmented for a contiguous "
                      f"{len(content)}-byte file")

    def head_and_tail(self, relpath, head, tail, hole=1 << 20):
        """Write `head`, a hole, then `tail` as one extent of its own, or skip
        the test.

        For a tail that several files share and only the extent pass can match.
        The hole puts a boundary in front of the tail on any filesystem.
        Written plainly the tail itself can still be cut in two, by any sync on
        the box that lands during the write, and then no two files have a
        common extent; so preallocate it, as in contiguous().
        """
        p = relpath if os.path.isabs(relpath) else self.path(relpath)
        start = len(head) + hole
        for _ in range(3):
            fd = os.open(p, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o644)
            try:
                os.ftruncate(fd, start + len(tail))
                os.pwrite(fd, head, 0)
                os.posix_fallocate(fd, start, len(tail))
                os.pwrite(fd, tail, start)
                punch_hole(fd, len(head), hole)
                os.fsync(fd)
            finally:
                os.close(fd)
            if len(fiemap_extents(p)) == 2:
                return p
        self.skipTest(f"free space too fragmented for a {len(tail)}-byte tail "
                      "in one extent")

    def fragment(self, relpath, content):
        """Write content, then rewrite alternate 4K blocks in place.

        btrfs is copy-on-write, so the rewrites land elsewhere and the file
        ends up split across many physical extents. Needs btrfs; on xfs the
        overwrite happens in place and the file stays contiguous.

        One fsync after the rewrites is enough: each rewritten block sits
        between two old ones, so even rewrites written out side by side are
        separate extents (a 2 MiB file maps as 512). An fsync per block cost
        4.6 s of a 3 x 8 MiB test, 11 s under valgrind (#417).
        """
        p = relpath if os.path.isabs(relpath) else self.path(relpath)
        with open(p, "wb") as f:
            f.write(content)
            f.flush()
            os.fsync(f.fileno())
        fd = os.open(p, os.O_WRONLY)
        try:
            for off in range(0, len(content), 8192):
                os.pwrite(fd, content[off:off + 4096], off)
            os.fsync(fd)
        finally:
            os.close(fd)
        return p

    def scanned_files(self):
        """Set of every path recorded in the hashfile."""
        return {r[0] for r in self.hf_query("select filename from files")}
