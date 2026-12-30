#ifndef __FILE_FLAGS_H__
#define __FILE_FLAGS_H__

/* Fiemap flags that would cause us to mark the extent as undeduplicable */
#define FIEMAP_SKIP_FLAGS	(FIEMAP_EXTENT_DATA_INLINE|FIEMAP_EXTENT_UNWRITTEN)

/*
 * The following flags may be used in the hashfile.
 * Do not change the values recklessly.
 * What changes them after the scan, and what they mean together: row_state.h.
 */
/* File is inlined. We store no extents nor hashes for it.
 * We should not try to deduplicate this file, won't work anyway.
 */
#define FILE_INLINED		0x0001

/*
 * File lives in a read-only btrfs subvolume, as of the scan that recorded it.
 * Stored so the dedupe phase can prefer such a file as a group's *source*
 * without probing the filesystem: the choice has to be the same in every run,
 * and for every part of a group within one, or the group ends up on several
 * targets (#197), and a live probe is not (a subvolume can be flipped mid-run).
 */
#define FILE_RO_SUBVOL		0x0002

/*
 * The digest was computed by a binary that reads the data next to a
 * preallocated (UNWRITTEN) extent. Older ones filled a whole read buffer with
 * zeroes as soon as it touched such an extent, so two different files could
 * get one digest (#273). A row without this bit is rechecked once: rehashed if
 * the file still has an UNWRITTEN extent, and just marked otherwise.
 */
#define FILE_UNWRITTEN_CHECKED	0x0004

/*
 * The extents were stored by a binary that keeps the row of the extent holding
 * EOF when a preallocated extent follows it. Older ones allowed for that
 * extent running past the file size only when it was FIEMAP_EXTENT_LAST, so it
 * got no row and the extent pass never deduped it. Rechecked once like
 * FILE_UNWRITTEN_CHECKED, and set together with it.
 */
#define FILE_EOF_EXTENT_CHECKED	0x0008

/*
 * The extent digests were computed by a binary that leaves a hole out of the
 * extent after it. Older ones hashed the zeroes of a hole that does not fill
 * whole hash blocks into the next extent's digest, so one extent behind holes
 * of different sizes got different digests and was never extent-deduped.
 * Rechecked once like FILE_UNWRITTEN_CHECKED, and set together with it.
 */
#define FILE_HOLE_EXTENT_CHECKED	0x0010

/*
 * The kernel refused to dedupe into the file (EPERM, a NOCOW file next to a
 * normal one, a read-only mount): set with the generation that has the next run
 * try it again, cleared once it was deduped. It only makes that run ask for one
 * block before it reads the file's data for a full request, so an older oans may
 * ignore it, and a stale one costs one call.
 */
#define FILE_DEDUPE_REFUSED	0x0020

/*
 * The file digest was computed by a binary that hashes a run of blocks without
 * data as the zeroes it reads back (HASH_ZERO_MAX, hash_core.h). Older ones
 * put the offset and length of a hole into the digest instead, so equal files
 * with a hole in one and written or preallocated zeroes in the other never
 * formed a group. Rechecked once like FILE_UNWRITTEN_CHECKED
 * (hash_core_zero_runs_changed()), and set together with it.
 */
#define FILE_ZERO_RUN_CHECKED	0x0200

/*
 * Part of the file is a hole, by the map its digest was computed from (or by
 * the one that rechecked an older row). Its copies with the zeroes written out
 * have the same digest, and the election of a group's target prefers it to them
 * (FILES_TARGET_ORDER, dbfile_int.h): deduped the other way round, the holes
 * would be filled with references to zeroes on disk. Stored for the same
 * reason as FILE_RO_SUBVOL. No recheck bit: FILE_ZERO_RUN_CHECKED came with it.
 *
 * A dedupe changes it without the file being scanned again: at the end of the
 * phase a file deduped whole says what its target has (set_has_hole(),
 * dedupe_sink.h).
 */
#define FILE_HAS_HOLE		0x0400

/*
 * A member of a deduped whole-file group whose extent hashes stayed, because the
 * dedupe did not move it: the group's target, and one member that was on its
 * storage already. Set with FILE_EXTENT_HASHES. No extent pass looks at a file
 * with this bit (EXTENTS_LEFT_OUT). Once its copies are gone the scan puts it in
 * a new generation, forgets the rows' addresses, which nothing vouches for, and
 * clears this: the next pass matches its extents without the file being read
 * (rehash_lone_files()). What deletes the rows clears it; a scan of
 * the file rewrites all flags. An older oans deletes the rows and leaves the bit:
 * the file is then hashed again.
 */
#define FILE_EXTENTS_KEPT	0x0800

/* Every recheck bit: a row with all of them needs no fiemap. */
#define FILE_SCAN_CHECKED	(FILE_UNWRITTEN_CHECKED | FILE_EOF_EXTENT_CHECKED | \
				 FILE_HOLE_EXTENT_CHECKED | FILE_ZERO_RUN_CHECKED)

/*
 * Which hashes the file was hashed with, so that a run needing a kind an
 * earlier one did not compute (another --dedupe-options, or
 * --prune-block-hashes since) hashes the file again, once. A flag, because the
 * rows alone cannot tell: a file of zeroes under --skip-zeroes has no block
 * rows, one of preallocated extents no extent rows. What deletes a file's rows
 * of a kind clears its bit: whole-file dedupe does so with the extent hashes of
 * the members it moved, which need them again only once their copies are gone. On a row with a
 * checkpoint and no digest they say what the interrupted run computed.
 */
#define FILE_EXTENT_HASHES	0x0040
#define FILE_BLOCK_HASHES	0x0080

/*
 * The two bits above are set or cleared on purpose. Without it a binary that
 * did not know them wrote the row, and the stored rows are asked once
 * (dbfile_stored_hash_kinds()): a member it deduped has no extent hashes, as if
 * this one had.
 */
#define FILE_HASH_KINDS_KNOWN	0x0100

#endif
