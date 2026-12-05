-- Hashfile fixture duperemove-0.15 (test_hashfile_compat.py).
--
-- made_by: real binary: upstream duperemove at commit 897a222 (v0.15.1 + 2 fixes, the oans fork point; format 4.1), built on Fedora 45
-- command: <binary> -r -d --hashfile <hashfile> @ROOT@
--
-- Written by scripts/make-hashfile-fixture.py; regenerate rather than edit.
-- journal_mode: wal
PRAGMA application_id = 0;
PRAGMA user_version = 0;
BEGIN TRANSACTION;
CREATE TABLE blocks(digest BLOB KEY NOT NULL, fileid INTEGER, loff INTEGER, UNIQUE(fileid, loff) FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);
CREATE TABLE config(keyname TEXT PRIMARY KEY NOT NULL, keyval BLOB, UNIQUE(keyname));
INSERT INTO "config" VALUES('hash_type','XXHASH3 ');
INSERT INTO "config" VALUES('block_size',131072);
INSERT INTO "config" VALUES('dedupe_sequence',1);
INSERT INTO "config" VALUES('version_minor',1);
INSERT INTO "config" VALUES('fs_uuid','@FS_UUID@');
INSERT INTO "config" VALUES('version_major',4);
CREATE TABLE extents(digest BLOB KEY NOT NULL, fileid INTEGER, loff INTEGER, poff INTEGER, len INTEGER, UNIQUE(fileid, loff, len) FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);
INSERT INTO "extents" VALUES(X'6086B299363EEEAED3596FB43C950FB0',3,0,3728034525184,24576);
CREATE TABLE files(id INTEGER PRIMARY KEY NOT NULL, filename TEXT NOT NULL, ino INTEGER, subvol INTEGER, size INTEGER, mtime INTEGER, dedupe_seq INTEGER, digest BLOB, flags INTEGER, UNIQUE(ino, subvol), UNIQUE(filename));
INSERT INTO "files" VALUES(1,'@ROOT@/dup-a',233258490,256,65536,1796509332157896458,1,X'9938DF8BE5C0D711A765BF41AEA08944',0);
INSERT INTO "files" VALUES(2,'@ROOT@/dup-b',233258491,256,65536,1796509332159896460,1,X'9938DF8BE5C0D711A765BF41AEA08944',0);
INSERT INTO "files" VALUES(3,'@ROOT@/unique',233258492,256,24576,1796509332160896461,1,X'6086B299363EEEAED3596FB43C950FB0',0);
CREATE INDEX idx_blocks_digest on blocks(digest);
CREATE INDEX idx_blocks_fileid on blocks(fileid);
CREATE INDEX idx_extents_digest_len on extents(digest, len);
CREATE INDEX idx_extents_fileid on extents(fileid);
CREATE INDEX idx_files_ino_subvol on files(ino, subvol);
CREATE INDEX idx_files_dedupeseq on files(dedupe_seq);
CREATE INDEX idx_files_digest_size on files(digest, size);
COMMIT;
PRAGMA journal_mode = wal;
