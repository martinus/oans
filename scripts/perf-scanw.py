#!/usr/bin/env python3
"""Where the scan writer's hold of the write lock goes, from a perf profile.

Attributes every sample under scanw_units() (the scan writer, dbfile_scan.c)
by thread (consumer = the main thread, `oans`; worker = the csum workers,
`csum`), by the oans function that ran the SQL (dbfile_store_file_info,
dbfile_update_scanned_file, sp_exec, ...) and by what SQLite did in it
(B-tree seeks, sub-journal, balance, malloc, page faults, ...): the first
known frame from the leaf up names the category.

    # a frame-pointer build, so -g stacks reach scanw_units() through oans
    make OPT="-O2 -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer" oans
    # cold run, 32 hashers
    sync; echo 3 | sudo tee /proc/sys/vm/drop_caches
    DUPEREMOVE_SCAN_STATS=1 perf record -F 4999 -g -o scanw.data -- \\
        ./oans -rq --hash-threads=32 --hashfile=$HOME/prof.db TREE
    # Fedora's libsqlite3 is stripped: its debuginfo comes from debuginfod
    DEBUGINFOD_URLS=https://debuginfod.fedoraproject.org/ \\
        scripts/perf-scanw.py scanw.data

The argument is a perf.data file (perf script is run on it) or the saved
output of `perf script -F comm,tid,ip,sym`. Prints, per thread kind, each
oans function's share of that kind's samples and its categories over 0.5%.
"""
import collections
import subprocess
import sys

OPS = ['dbfile_store_file_info', 'dbfile_remove_hashes', 'dbfile_rename_file',
       'dbfile_store_extent_hashes', 'dbfile_store_block_hashes',
       'dbfile_update_scanned_file', 'dbfile_remove_checkpoint',
       'batch_commit', 'unit_begin', 'unit_end', 'unit_abort', 'sp_exec',
       'writer_lock', 'writer_unlock', 'file_done_locked',
       'scanw_fault_point']

# Searched from the leaf up; the first frame that matches names the sample.
CATS = [
    ('subjournal', ('subjournalPage', 'subjournalPageIfRequired', 'memjrnl',
                    'sqlite3JournalOpen')),
    ('savepoint-mgmt', ('pagerOpenSavepoint', 'sqlite3PagerOpenSavepoint',
                        'sqlite3PagerSavepoint', 'sqlite3BtreeSavepoint',
                        'releaseAllSavepoints', 'sqlite3BitvecSet',
                        'sqlite3BitvecTest', 'sqlite3BitvecCreate',
                        'sqlite3BitvecDestroy')),
    ('balance', ('balance_nonroot', 'balance_deeper', 'balance_quick',
                 'balance')),
    ('wal/commit', ('sqlite3WalFrames', 'pagerWalFrames',
                    'sqlite3PagerCommitPhaseOne', 'walCheckpoint',
                    'sqlite3WalCheckpoint', 'vdbeCommit')),
    ('pager-write', ('sqlite3PagerWrite', 'pager_write')),
    ('page-fetch', ('getPageNormal', 'getPageMMap', 'sqlite3PagerGet',
                    'btreeGetPage', 'getAndInitPage', 'sqlite3PcacheFetch',
                    'pcache1Fetch', 'btreeInitPage', 'sqlite3PcacheRelease',
                    'sqlite3PagerUnref', 'releasePage',
                    'releasePageNotNull')),
    ('seek', ('sqlite3BtreeIndexMoveto', 'sqlite3BtreeTableMoveto',
              'moveToChild', 'moveToRoot', 'moveToLeftmost',
              'sqlite3VdbeRecordCompare', 'sqlite3VdbeRecordCompareWithSkip',
              'vdbeRecordCompareInt', 'sqlite3BtreeNext', 'sqlite3BtreeFirst',
              'sqlite3BtreeLast', 'sqlite3BtreePrevious',
              'sqlite3VdbeFinishMoveto', 'handleMovedCursor',
              'sqlite3BtreeCursorRestore', 'btreeRestoreCursorPosition',
              'saveAllCursors', 'saveCursorsOnList', 'saveCursorPosition')),
    ('btree-insert', ('sqlite3BtreeInsert', 'insertCell', 'fillInCell',
                      'insertCellFast', 'dropCell', 'clearCell',
                      'sqlite3BtreeDelete', 'defragmentPage', 'allocateSpace',
                      'freeSpace')),
    ('record', ('sqlite3VdbeSerialGet', 'sqlite3VdbeRecordUnpack',
                'sqlite3VdbeSerialPut', 'sqlite3VdbeMemGrow',
                'sqlite3VdbeMemRelease', 'vdbeMemClear',
                'sqlite3VdbeMemSetStr', 'sqlite3VdbeMemCopy')),
    ('halt/reset', ('sqlite3VdbeHalt', 'sqlite3VdbeReset', 'sqlite3_reset',
                    'closeAllCursors', 'releaseMemArray',
                    'sqlite3VdbeFreeCursor', 'sqlite3VdbeFreeCursorNN',
                    'sqlite3VdbeMakeReady', 'sqlite3VdbeRewind')),
    ('cursor-open', ('sqlite3BtreeCursor', 'btreeCursor', 'allocateCursor',
                     'sqlite3VdbeAllocCursor')),
    ('bind', ('sqlite3_bind',)),
    ('alloc', ('malloc', 'free', 'sqlite3Malloc', 'sqlite3_free',
               'sqlite3DbFree', 'sqlite3DbMallocRaw', 'sqlite3_malloc',
               'cfree', '_int_malloc', '_int_free', 'sqlite3DbMallocRawNN',
               'sqlite3MemFree', 'sqlite3MemMalloc', 'pthreadMutex',
               'sqlite3_mutex')),
    ('vdbe-exec', ('sqlite3VdbeExec',)),
    ('step', ('sqlite3_step', 'sqlite3Step')),
]
PREFIX_KEYS = ('sqlite3_bind', 'memjrnl', 'pthreadMutex', 'sqlite3_mutex')


def category(frames):
    for ip, name in frames:
        if ip >= 0xffffffff00000000:
            return 'kernel'
        for cat, keys in CATS:
            for k in keys:
                if name == k or (k in PREFIX_KEYS and name.startswith(k)):
                    return cat
    return 'other:' + frames[0][1]


def clean(sym):
    sym = sym.replace(' (inlined)', '')
    for cut in ('.lto_priv', '.isra', '.part', '.constprop'):
        sym = sym.split(cut)[0]
    return sym


def samples(lines):
    comm, frames = None, []
    for line in lines:
        if not line.strip():
            if comm is not None:
                yield comm, frames
            comm, frames = None, []
        elif not line[0].isspace():
            comm, frames = line.split()[0], []
        else:
            parts = line.split(None, 1)
            frames.append((int(parts[0], 16),
                           clean(parts[1].strip()) if len(parts) > 1 else '?'))
    if comm is not None:
        yield comm, frames


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = sys.argv[1]
    with open(path, 'rb') as f:
        is_data = f.read(8) == b'PERFILE2'
    if is_data:
        out = subprocess.run(['perf', 'script', '-i', path, '-F',
                              'comm,tid,ip,sym'], capture_output=True,
                             text=True, errors='replace', check=True).stdout
        lines = out.splitlines()
    else:
        with open(path, errors='replace') as f:
            lines = f.read().splitlines()

    by_cat, by_op, total = (collections.Counter() for _ in range(3))
    for comm, frames in samples(lines):
        names = [n for _, n in frames]
        if 'scanw_units' not in names:
            continue
        i = names.index('scanw_units')
        kind = {'oans': 'consumer', 'csum': 'worker'}.get(comm, comm)
        op = next((n for n in names[:i] if n in OPS), 'scanw_units')
        cat = category(frames[:i]) if i else 'self'
        by_cat[kind, op, cat] += 1
        by_op[kind, op] += 1
        total[kind] += 1

    for kind, n in total.most_common():
        print(f'== {kind}: {n} samples under scanw_units()')
        for (k, op), m in by_op.most_common():
            if k != kind:
                continue
            print(f'  {op:32} {m:7} {100 * m / n:5.1f}%')
            for (k2, op2, cat), c in by_cat.most_common():
                if (k2, op2) == (kind, op) and c * 200 >= n:
                    print(f'      {cat:28} {c:7} {100 * c / n:5.1f}%')


if __name__ == '__main__':
    main()
