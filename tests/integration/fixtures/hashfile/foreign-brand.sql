-- Hashfile fixture foreign-brand (test_hashfile_compat.py).
--
-- made_by: real binary: oans v1.14.1-5-g38f9 (current master), then rebranded
-- command: <binary> -r -d --hashfile <hashfile> @ROOT@
-- rebranded: application_id set to 0x12345678 after the scan
-- note: an oans-shaped file under another program's application_id: refused untouched
--
-- Written by scripts/make-hashfile-fixture.py; regenerate rather than edit.
-- journal_mode: wal
PRAGMA application_id = 305419896;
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
INSERT INTO "extents" VALUES(X'6086B299363EEEAED3596FB43C950FB0',3,0,951651176448,24576);
CREATE TABLE files(id INTEGER PRIMARY KEY NOT NULL, filename TEXT NOT NULL, path_hash INTEGER NOT NULL, ino INTEGER, subvol INTEGER, size INTEGER, mtime INTEGER, dedupe_seq INTEGER, digest BLOB, flags INTEGER, nr_extents INTEGER NOT NULL DEFAULT 0, UNIQUE(ino, subvol), UNIQUE(path_hash));
INSERT INTO "files" VALUES(1,'@ROOT@/dup-a',-7987306274286454538,233258759,256,65536,1796509344233911779,1,X'9938DF8BE5C0D711A765BF41AEA08944',28,1);
INSERT INTO "files" VALUES(2,'@ROOT@/dup-b',2716442998213381769,233258760,256,65536,1796509344244911793,1,X'9938DF8BE5C0D711A765BF41AEA08944',28,1);
INSERT INTO "files" VALUES(3,'@ROOT@/unique',-4078421713246001635,233258761,256,24576,1796509344247053277,1,X'6086B299363EEEAED3596FB43C950FB0',28,1);
CREATE TABLE run_history(ts INTEGER NOT NULL, duration_ms INTEGER NOT NULL, files_scanned INTEGER NOT NULL, reclaimed INTEGER NOT NULL, groups INTEGER NOT NULL, kernel_bytes INTEGER NOT NULL, deduped INTEGER NOT NULL, skip_permission INTEGER NOT NULL DEFAULT 0, skip_unreadable INTEGER NOT NULL DEFAULT 0, skip_path_too_long INTEGER NOT NULL DEFAULT 0, skip_unsupported_fs INTEGER NOT NULL DEFAULT 0, readonly_subvols INTEGER NOT NULL DEFAULT 0);
INSERT INTO "run_history" VALUES(1796509345,1186,3,65536,1,65536,1,0,0,0,0,0);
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
