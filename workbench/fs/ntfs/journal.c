/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 *
 * Experimental redo log for a dedicated, explicitly provisioned volume.
 * The mount partition ends with five 4 KiB units beyond the NTFS backup
 * boot sector: ownership header, old and new images, descriptor and token.
 * The ownership header binds the journal to one preselected user MFT page.
 */

#include <aros/macros.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <stddef.h>
#include <string.h>

#include "ntfs_fs.h"
#include "ntfs_protos.h"
#include "journal.h"

#define JOURNAL_DESCRIPTOR "AROSTXN3"
#define JOURNAL_TOKEN 0xa5

struct JournalRecord {
    UBYTE magic[8];
    UQUAD serial;
    UQUAD partition_start;
    UQUAD volume_sectors;
    UQUAD home;
    ULONG before_crc;
    ULONG image_crc;
    ULONG header_crc;
} __packed;

_Static_assert(sizeof(struct JournalRecord) == NTFS_JOURNAL_HEADER_BYTES, "journal header size");
_Static_assert(JOURNAL_TOKEN_UNIT + 1 == NTFS_JOURNAL_UNITS, "journal token must be last");
_Static_assert(offsetof(struct JournalRecord, serial) == NTFS_JOURNAL_SERIAL_OFFSET, "journal serial offset");
_Static_assert(offsetof(struct JournalRecord, partition_start) == NTFS_JOURNAL_PARTITION_OFFSET, "journal partition_start offset");
_Static_assert(offsetof(struct JournalRecord, volume_sectors) == NTFS_JOURNAL_SECTORS_OFFSET, "journal volume_sectors offset");
_Static_assert(offsetof(struct JournalRecord, home) == NTFS_JOURNAL_HOME_OFFSET, "journal home offset");
_Static_assert(offsetof(struct JournalRecord, before_crc) == NTFS_JOURNAL_BEFORE_CRC_OFFSET, "journal before_crc offset");
_Static_assert(offsetof(struct JournalRecord, image_crc) == NTFS_JOURNAL_AFTER_CRC_OFFSET, "journal image_crc offset");
_Static_assert(offsetof(struct JournalRecord, header_crc) == NTFS_JOURNAL_HEADER_CRC_OFFSET, "journal header_crc offset");

static BOOL ValidJournalRecord(const struct JournalRecord *rec, const char *magic)
{
    return memcmp(rec->magic, magic, sizeof(rec->magic)) == 0 &&
        AROS_LE2LONG(rec->header_crc) ==
            NTFSJournalCRC(rec, sizeof(*rec) - sizeof(rec->header_crc));
}

static BOOL JournalMatchesVolume(const struct JournalRecord *rec, const struct FSData *volume)
{
    return AROS_LE2QUAD(rec->serial) == volume->journal_serial &&
        AROS_LE2QUAD(rec->volume_sectors) == volume->total_sectors;
}

static UQUAD JournalSector(const struct FSData *volume, enum JournalUnit unit)
{
    return volume->journal_sector + unit * NTFS_JOURNAL_SECTORS;
}

static BOOL WriteAndFlush(struct FSData *volume, UQUAD sector, UBYTE *image)
{
    return AccessJournalBlock(volume, TRUE, sector, image) == 0 &&
        FlushJournalDevice(volume);
}

/*
 * A token is published only after both the descriptor and image are durable.
 * Clearing it starts only after the home unit is durable. A mix of old and
 * new token bytes on either transition therefore calls for the same replay.
 */
static LONG JournalPending(const UBYTE *block)
{
    LONG pending = 0;
    ULONG i;

    for (i = 0; i < NTFS_JOURNAL_BYTES; i++) {
        if (block[i] == JOURNAL_TOKEN)
            pending = 1;
        else if (block[i] != 0)
            return -1;
    }
    return pending;
}

/*
 * Recover old/new mixtures from interrupted home writes. Unexpected bytes
 * require offline investigation, even if they are in a neighbouring record.
 * This fence is for accidental changes, not concurrent foreign writers.
 */
static BOOL MatchesImages(const UBYTE *current, const UBYTE *before, const UBYTE *after)
{
    ULONG i;

    for (i = 0; i < NTFS_JOURNAL_BYTES; i++)
        if (current[i] != before[i] && current[i] != after[i])
            return FALSE;
    return TRUE;
}

static BOOL ValidChangedRecord(struct FSData *volume, const UBYTE *before,
                               const UBYTE *after, UBYTE *scratch)
{
    ULONG bytes = volume->mft_size << SECTORSIZE_SHIFT;
    ULONG offset;
    BOOL changed = FALSE;

    for (offset = 0; offset < NTFS_JOURNAL_BYTES; offset += bytes) {
        if (memcmp(before + offset, after + offset, bytes) == 0)
            continue;
        if (changed)
            return FALSE;
        memcpy(scratch, after + offset, bytes);
        if (NTFSRestoreRecord(scratch, bytes, "FILE") != 0)
            return FALSE;
        changed = TRUE;
    }
    return changed;
}

/* Read the journal without issuing writes. Pin a clean cache page with the
 * proposed image so mount can validate the directory and volume state even
 * if the actual home page is torn. The caller releases the pin on all exits.
 */
LONG StartTimestampJournal(struct FSData *volume, UQUAD partition_sectors, UQUAD serial,
                           APTR *pin, UBYTE **cached)
{
    UBYTE *block, *before, *after, *current;
    struct JournalRecord *record;
    LONG err = ERROR_NOT_A_DOS_DISK, pending;
    BOOL owned;
    UQUAD home;

    if (partition_sectors <= NTFS_JOURNAL_UNITS * NTFS_JOURNAL_SECTORS ||
        partition_sectors - NTFS_JOURNAL_UNITS * NTFS_JOURNAL_SECTORS <= volume->total_sectors) {
        volume->timestamps = FALSE;
        return 0;
    }

    volume->journal_sector = partition_sectors - NTFS_JOURNAL_UNITS * NTFS_JOURNAL_SECTORS;
    volume->journal_serial = serial;
    block = AllocVec(4 * NTFS_JOURNAL_BYTES, MEMF_ANY);
    if (!block)
        return ERROR_NO_FREE_STORE;
    before = block + NTFS_JOURNAL_BYTES;
    after = before + NTFS_JOURNAL_BYTES;
    current = after + NTFS_JOURNAL_BYTES;
    record = (struct JournalRecord *)block;

    if (ReadJournalTail(volume, JOURNAL_OWNER_UNIT, block)) {
        err = ERROR_UNKNOWN;
        goto done;
    }
    owned = memcmp(record->magic, NTFS_JOURNAL_OWNER, sizeof(record->magic)) == 0;
    if (owned && (!ValidJournalRecord(record, NTFS_JOURNAL_OWNER) ||
                  record->before_crc || record->image_crc))
        goto done;
    if (!owned || !JournalMatchesVolume(record, volume) ||
        AROS_LE2QUAD(record->partition_start) != volume->first_device_sector) {
        /* A clean image can mount read-only when the owner is absent, stale
         * or recorded at another offset. A stale owner cannot replay a log.
         */
        err = ERROR_UNKNOWN;
        if (ReadJournalTail(volume, JOURNAL_TOKEN_UNIT, block))
            goto done;
        if (JournalPending(block) != 0) {
            if (owned || ReadJournalTail(volume, JOURNAL_DESCRIPTOR_UNIT, block) ||
                (ValidJournalRecord(record, JOURNAL_DESCRIPTOR) && JournalMatchesVolume(record, volume)))
                goto done;
        }
        volume->timestamps = FALSE;
        err = 0;
        goto done;
    }
    /* A recognized owner may need recovery, even if writes are blocked. */
    if (volume->mft_size != 2 || volume->cluster_sectors != NTFS_JOURNAL_SECTORS ||
        ((volume->first_device_sector | partition_sectors) & (NTFS_JOURNAL_SECTORS - 1)))
        goto done;
    if (!ProbeWriteMedia(volume)) {
        err = ERROR_DISK_WRITE_PROTECTED;
        goto done;
    }

    if (AccessJournalBlock(volume, FALSE, JournalSector(volume, JOURNAL_OWNER_UNIT), block) ||
        !ValidJournalRecord(record, NTFS_JOURNAL_OWNER) || !JournalMatchesVolume(record, volume) ||
        AROS_LE2QUAD(record->partition_start) != volume->first_device_sector ||
        record->before_crc || record->image_crc)
        goto done;
    home = AROS_LE2QUAD(record->home);
    if (!TimestampMFTPage(volume, home))
        goto done;
    volume->journal_home = home;

    err = ERROR_UNKNOWN;
    if (AccessJournalBlock(volume, FALSE, JournalSector(volume, JOURNAL_TOKEN_UNIT), block))
        goto done;
    pending = JournalPending(block);
    if (pending < 0)
        goto done;
    if (pending) {
        if (AccessJournalBlock(volume, FALSE, JournalSector(volume, JOURNAL_DESCRIPTOR_UNIT), block) ||
            !ValidJournalRecord(record, JOURNAL_DESCRIPTOR) || !JournalMatchesVolume(record, volume) ||
            AROS_LE2QUAD(record->partition_start) != volume->first_device_sector ||
            AROS_LE2QUAD(record->home) != home ||
            AccessJournalBlock(volume, FALSE, JournalSector(volume, JOURNAL_BEFORE_UNIT), before) ||
            AROS_LE2LONG(record->before_crc) != NTFSJournalCRC(before, NTFS_JOURNAL_BYTES) ||
            AccessJournalBlock(volume, FALSE, JournalSector(volume, JOURNAL_AFTER_UNIT), after) ||
            AROS_LE2LONG(record->image_crc) != NTFSJournalCRC(after, NTFS_JOURNAL_BYTES) ||
            !ValidChangedRecord(volume, before, after, current))
            goto done;

        *pin = Cache_GetBlock(volume->cache, home, cached);
        if (!*pin)
            goto done;
        if (!MatchesImages(*cached, before, after))
            goto done;
        memcpy(*cached, after, NTFS_JOURNAL_BYTES);
    }
    err = 0;

done:
    FreeVec(block);
    return err;
}

LONG ReplayTimestampJournal(struct FSData *volume, UBYTE *image)
{
    UBYTE *clear = AllocVec(NTFS_JOURNAL_BYTES, MEMF_ANY | MEMF_CLEAR);
    BOOL ok;

    if (!clear)
        return ERROR_NO_FREE_STORE;
    ok = WriteAndFlush(volume, volume->journal_home, image) &&
        WriteAndFlush(volume, JournalSector(volume, JOURNAL_TOKEN_UNIT), clear);
    FreeVec(clear);
    return ok ? 0 : ERROR_UNKNOWN;
}

LONG CommitTimestampJournal(struct FSData *volume, UBYTE *before, UBYTE *after)
{
    UBYTE *block = AllocVec(NTFS_JOURNAL_BYTES, MEMF_ANY | MEMF_CLEAR);
    struct JournalRecord *record = (struct JournalRecord *)block;
    UQUAD token = JournalSector(volume, JOURNAL_TOKEN_UNIT);
    LONG err = ERROR_UNKNOWN;

    if (!block)
        return ERROR_NO_FREE_STORE;

    memcpy(record->magic, JOURNAL_DESCRIPTOR, sizeof(record->magic));
    record->serial = AROS_QUAD2LE(volume->journal_serial);
    record->partition_start = AROS_QUAD2LE(volume->first_device_sector);
    record->volume_sectors = AROS_QUAD2LE(volume->total_sectors);
    record->home = AROS_QUAD2LE(volume->journal_home);
    record->before_crc = AROS_LONG2LE(NTFSJournalCRC(before, NTFS_JOURNAL_BYTES));
    record->image_crc = AROS_LONG2LE(NTFSJournalCRC(after, NTFS_JOURNAL_BYTES));
    record->header_crc = AROS_LONG2LE(NTFSJournalCRC(record, sizeof(*record) - sizeof(record->header_crc)));

    if (AccessJournalBlock(volume, TRUE, JournalSector(volume, JOURNAL_BEFORE_UNIT), before) == 0 &&
        AccessJournalBlock(volume, TRUE, JournalSector(volume, JOURNAL_AFTER_UNIT), after) == 0 &&
        WriteAndFlush(volume, JournalSector(volume, JOURNAL_DESCRIPTOR_UNIT), block)) {
        memset(block, JOURNAL_TOKEN, NTFS_JOURNAL_BYTES);
        if (WriteAndFlush(volume, token, block) &&
            WriteAndFlush(volume, volume->journal_home, after)) {
            memset(block, 0, NTFS_JOURNAL_BYTES);
            if (WriteAndFlush(volume, token, block))
                err = 0;
        }
    }
    /* An error after publication can leave a durable, replayable change. */
    if (err) {
        volume->journal_failed = TRUE;
        volume->timestamps = FALSE;
    }
    FreeVec(block);
    return err;
}
