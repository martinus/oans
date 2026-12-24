-- Hashfile fixture oans-1.16.1 (test_hashfile_compat.py).
--
-- made_by: real binary: oans v1.16.1 (tag v1.16.1; scan_checkpoints without has_blocks), built on Fedora 45
-- command: <binary> -r -d --hashfile <hashfile> @ROOT@
--
-- Written by scripts/make-hashfile-fixture.py; regenerate rather than edit.
-- journal_mode: wal
PRAGMA application_id = 1868656243;
PRAGMA user_version = 0;
BEGIN TRANSACTION;
CREATE TABLE blocks(digest BLOB KEY NOT NULL, fileid INTEGER, loff INTEGER, UNIQUE(fileid, loff) FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);
CREATE TABLE config(keyname TEXT PRIMARY KEY NOT NULL, keyval BLOB, UNIQUE(keyname));
INSERT INTO "config" VALUES('scan_config',1);
INSERT INTO "config" VALUES('opt_run_dedupe',1);
INSERT INTO "config" VALUES('opt_recurse',1);
INSERT INTO "config" VALUES('opt_skip_zeroes',0);
INSERT INTO "config" VALUES('opt_skip_readonly_subvols',0);
INSERT INTO "config" VALUES('opt_only_whole_files',0);
INSERT INTO "config" VALUES('opt_do_block_hash',0);
INSERT INTO "config" VALUES('opt_dedupe_same_file',1);
INSERT INTO "config" VALUES('opt_min_filesize',1);
INSERT INTO "config" VALUES('opt_max_filesize',0);
INSERT INTO "config" VALUES('hash_type','XXHASH3 ');
INSERT INTO "config" VALUES('block_size',131072);
INSERT INTO "config" VALUES('dedupe_sequence',1);
INSERT INTO "config" VALUES('version_minor',0);
INSERT INTO "config" VALUES('fs_uuid','@FS_UUID@');
INSERT INTO "config" VALUES('version_major',5);
CREATE TABLE extents(digest BLOB KEY NOT NULL, fileid INTEGER, loff INTEGER, poff INTEGER, len INTEGER, UNIQUE(fileid, loff, len) FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);
INSERT INTO "extents" VALUES(X'6086B299363EEEAED3596FB43C950FB0',3,0,8573718306816,24576);
CREATE TABLE files(id INTEGER PRIMARY KEY NOT NULL, filename TEXT NOT NULL, path_hash INTEGER NOT NULL, ino INTEGER, subvol INTEGER, size INTEGER, mtime INTEGER, dedupe_seq INTEGER, digest BLOB, flags INTEGER, nr_extents INTEGER NOT NULL DEFAULT 0, UNIQUE(ino, subvol), UNIQUE(path_hash));
INSERT INTO "files" VALUES(1,'@ROOT@/dup-a',-1560071638153450509,348742035,256,65536,1798112820162586720,1,X'9938DF8BE5C0D711A765BF41AEA08944',28,1);
INSERT INTO "files" VALUES(2,'@ROOT@/dup-b',-510010148577845727,348742049,256,65536,1798112820166442587,1,X'9938DF8BE5C0D711A765BF41AEA08944',28,1);
INSERT INTO "files" VALUES(3,'@ROOT@/unique',4057433328302358948,348742068,256,24576,1798112820167586713,1,X'6086B299363EEEAED3596FB43C950FB0',28,1);
CREATE TABLE run_history(ts INTEGER NOT NULL, duration_ms INTEGER NOT NULL, files_scanned INTEGER NOT NULL, reclaimed INTEGER NOT NULL, groups INTEGER NOT NULL, kernel_bytes INTEGER NOT NULL, deduped INTEGER NOT NULL, skip_permission INTEGER NOT NULL DEFAULT 0, skip_unreadable INTEGER NOT NULL DEFAULT 0, skip_path_too_long INTEGER NOT NULL DEFAULT 0, skip_unsupported_fs INTEGER NOT NULL DEFAULT 0, readonly_subvols INTEGER NOT NULL DEFAULT 0);
INSERT INTO "run_history" VALUES(1798112820,60,3,65536,1,65536,1,0,0,0,0,0);
CREATE TABLE scan_checkpoints(fileid INTEGER PRIMARY KEY NOT NULL, loff INTEGER NOT NULL, size INTEGER NOT NULL, mtime INTEGER NOT NULL, state BLOB NOT NULL, ext_loff INTEGER NOT NULL, ext_len INTEGER NOT NULL, ext_state BLOB, FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);
CREATE TABLE scan_excludes(pattern TEXT NOT NULL);
CREATE TABLE scan_roots(path TEXT NOT NULL);
INSERT INTO "scan_roots" VALUES('@ROOT@');
CREATE INDEX idx_files_dedupeseq on files(dedupe_seq);
CREATE INDEX idx_blocks_digest on blocks(digest);
CREATE INDEX idx_extents_digest_len on extents(digest, len);
CREATE INDEX idx_files_digest_size on files(digest, size);
COMMIT;
PRAGMA journal_mode = wal;
