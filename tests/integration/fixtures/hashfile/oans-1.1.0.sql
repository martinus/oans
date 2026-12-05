-- Hashfile fixture oans-1.1.0 (test_hashfile_compat.py).
--
-- made_by: real binary: oans v1.1.0 (tag v1.1.0; first branded 5.0 format, no run_history, no stored scan config), built on Fedora 45
-- command: <binary> -r --hashfile <hashfile> @ROOT@
-- note: scan only (no -d): the current binary inherits the pending dedupe work
--
-- Written by scripts/make-hashfile-fixture.py; regenerate rather than edit.
-- journal_mode: wal
PRAGMA application_id = 1868656243;
PRAGMA user_version = 0;
BEGIN TRANSACTION;
CREATE TABLE blocks(digest BLOB KEY NOT NULL, fileid INTEGER, loff INTEGER, UNIQUE(fileid, loff) FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);
CREATE TABLE config(keyname TEXT PRIMARY KEY NOT NULL, keyval BLOB, UNIQUE(keyname));
INSERT INTO "config" VALUES('hash_type','XXHASH3 ');
INSERT INTO "config" VALUES('block_size',131072);
INSERT INTO "config" VALUES('dedupe_sequence',0);
INSERT INTO "config" VALUES('version_minor',0);
INSERT INTO "config" VALUES('fs_uuid','@FS_UUID@');
INSERT INTO "config" VALUES('version_major',5);
CREATE TABLE extents(digest BLOB KEY NOT NULL, fileid INTEGER, loff INTEGER, poff INTEGER, len INTEGER, UNIQUE(fileid, loff, len) FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);
INSERT INTO "extents" VALUES(X'9938DF8BE5C0D711A765BF41AEA08944',1,0,951649554432,65536);
INSERT INTO "extents" VALUES(X'9938DF8BE5C0D711A765BF41AEA08944',2,0,951649619968,65536);
INSERT INTO "extents" VALUES(X'6086B299363EEEAED3596FB43C950FB0',3,0,951885594624,24576);
CREATE TABLE files(id INTEGER PRIMARY KEY NOT NULL, filename TEXT NOT NULL, path_hash INTEGER NOT NULL, ino INTEGER, subvol INTEGER, size INTEGER, mtime INTEGER, dedupe_seq INTEGER, digest BLOB, flags INTEGER, UNIQUE(ino, subvol), UNIQUE(path_hash));
INSERT INTO "files" VALUES(1,'@ROOT@/dup-a',5475098549452782735,233258613,256,65536,1796509335830901118,1,X'9938DF8BE5C0D711A765BF41AEA08944',0);
INSERT INTO "files" VALUES(2,'@ROOT@/dup-b',6770414272332066103,233258614,256,65536,1796509335833901122,1,X'9938DF8BE5C0D711A765BF41AEA08944',0);
INSERT INTO "files" VALUES(3,'@ROOT@/unique',-1901329767086327541,233258615,256,24576,1796509335834995924,1,X'6086B299363EEEAED3596FB43C950FB0',0);
CREATE INDEX idx_files_dedupeseq on files(dedupe_seq);
CREATE INDEX idx_blocks_digest on blocks(digest);
CREATE INDEX idx_extents_digest_len on extents(digest, len);
CREATE INDEX idx_files_digest_size on files(digest, size);
COMMIT;
PRAGMA journal_mode = wal;
