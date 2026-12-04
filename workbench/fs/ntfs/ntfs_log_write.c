/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */

#include <stdlib.h>
#include <string.h>

#include "ntfs_log_memory.h"

#include "ntfs_log_plan.h"
#include "ntfs_log_write.h"
#include "ntfs_record.h"

#define LOG_HEADER 48u
#define LOG_DATA 64u
#define LOG_RESTART_DATA 48u
#define LOG_CLIENT_DATA 64u
#define LOG_CLIENT_TX 24u
#define LOG_RECORD_END 1u
#define LOG_FILE_RECORD_BYTES 1024u
#define LOG_CHECKPOINT_BYTES 112u
#define LOG_OPEN_ATTRIBUTE_BYTES 80u
#define LOG_OPERATION_BYTES 40u

struct LogPage {
    uint8_t *page;
    uint64_t sequence_base, home;
    uint64_t last;
    unsigned next;
    unsigned body_bytes;
};

#define ALIGNED(bytes) (((bytes) + 7u) & ~7u)

_Static_assert(LOG_DATA + 4 * LOG_HEADER + LOG_CHECKPOINT_BYTES + LOG_OPEN_ATTRIBUTE_BYTES +
               ALIGNED(ALIGNED(LOG_OPERATION_BYTES + LOG_FILE_RECORD_BYTES) + LOG_FILE_RECORD_BYTES) +
               LOG_OPERATION_BYTES <= NTFS_WRITE_LOG_PAGE, "resident overwrite must fit in one log page");

static uint8_t *AppendRecord(struct LogPage *log, unsigned type, unsigned transaction,
                              unsigned bytes, unsigned flags)
{
    uint8_t *header = log->page + log->next;
    uint64_t lsn = log->sequence_base | ((log->home + log->next) / 8u);

    NTFSPut64(header, lsn);
    NTFSPut64(header + 8, transaction ? log->last : 0);
    NTFSPut32(header + 24, bytes);
    NTFSPut32(header + 32, type);
    NTFSPut32(header + 36, transaction);
    NTFSPut16(header + 40, flags);
    log->last = lsn;
    log->next += ALIGNED(LOG_HEADER + bytes);
    log->body_bytes = bytes;
    return header + LOG_HEADER;
}

static uint8_t *AppendOperation(struct LogPage *log, unsigned op, unsigned undo,
                                unsigned bytes, unsigned flags)
{
    uint8_t *body = AppendRecord(log, 1, LOG_CLIENT_TX, bytes, flags);

    NTFSPut16(body, op);
    NTFSPut16(body + 2, undo);
    NTFSPut16(body + 4, LOG_OPERATION_BYTES);
    NTFSPut16(body + 8, LOG_OPERATION_BYTES);
    NTFSPut16(body + 12, 24); /* first open-attribute slot */
    return body;
}

/* NTFS stores an image's sector trailers in its update sequence array.
 * These are new pages with sequence tag 1, so no decoded copy is needed. */
static void ProtectPage(uint8_t *page, unsigned fixups)
{
    unsigned i;

    NTFSPut16(page + 4, fixups);
    NTFSPut16(page + 6, 9);
    NTFSPut16(page + fixups, 1);
    for (i = 1; i < 9; ++i) {
        uint8_t *end = page + 512u * i - 2;

        NTFSPut16(page + fixups + 2u * i, NTFSGet16(end));
        NTFSPut16(end, 1);
    }
}

static void FinishLogPage(const struct LogPage *log)
{
    uint8_t *page = log->page;

    memcpy(page, "RCRD", 4);
    NTFSPut64(page + 8, log->last);
    NTFSPut32(page + 16, LOG_RECORD_END);
    NTFSPut16(page + 20, 1);
    NTFSPut16(page + 22, 1);
    NTFSPut16(page + 24, log->next);
    NTFSPut64(page + 32, log->last);
    ProtectPage(page, 40);
}

/* Seed the preceding page with an inactive checkpoint and a no-op that
 * consumes its remaining space. Readers walking back around the log
 * ring can resolve the record boundary at the first page. */
static void BuildPreviousPage(uint8_t *page, uint64_t home, uint64_t sequence)
{
    struct LogPage log = { .page = page, .next = LOG_DATA, .home = home, .sequence_base = sequence };
    uint8_t *record;

    memset(page, 0, NTFS_WRITE_LOG_PAGE);
    record = AppendRecord(&log, 2, 0, LOG_CHECKPOINT_BYTES, 0);
    NTFSPut32(record, 1);
    record = AppendRecord(&log, 1, LOG_CLIENT_TX, NTFS_WRITE_LOG_PAGE - log.next - LOG_HEADER, 0);
    NTFSPut64(record - LOG_HEADER + 8, 0); /* no previous record in this transaction */
    NTFSPut16(record + 4, 32);
    NTFSPut16(record + 8, 32);
    FinishLogPage(&log);
}

/* Build an LFS 1.1 page for a clean log. The NTFS client uses its 1.0
 * checkpoint and open-attribute format on this version of LFS as well. */
static int BuildResidentWrite(uint8_t *restart, uint8_t *page, uint8_t *previous, uint64_t size,
                              const struct NTFSResidentWrite *change)
{
    unsigned offset_bits = 0, undo_offset;
    uint64_t value, checkpoint, step;
    struct LogPage log = { .page = page, .next = LOG_DATA, .home = NTFS_WRITE_LOG_HOME };
    uint8_t *record, *client, *area;

    if (size < NTFS_WRITE_LOG_HOME + 2 * NTFS_WRITE_LOG_PAGE || size > UINT32_MAX || size % NTFS_WRITE_LOG_PAGE ||
        !change->bytes || change->bytes > LOG_FILE_RECORD_BYTES ||
        !change->before || !change->after)
        return 0;
    for (value = size / 8; value; value >>= 1)
        ++offset_bits;
    log.sequence_base = change->lsn_floor & ~(UINT64_MAX >> (64 - offset_bits));
    step = UINT64_C(1) << offset_bits;
    if (log.sequence_base > UINT64_MAX - 2 * step)
        return 0;
    log.sequence_base += 2 * step;
    BuildPreviousPage(previous, size - NTFS_WRITE_LOG_PAGE, log.sequence_base - step);

    memset(page, 0, NTFS_WRITE_LOG_PAGE);
    record = AppendRecord(&log, 2, 0, LOG_CHECKPOINT_BYTES, 0);
    NTFSPut32(record, 1);
    checkpoint = log.last;
    record = AppendOperation(&log, NTFS_LOG_OPEN_ATTRIBUTE, NTFS_LOG_NOOP, LOG_OPEN_ATTRIBUTE_BYTES, 4);
    NTFSPut16(record + 6, LOG_OPEN_ATTRIBUTE_BYTES - LOG_OPERATION_BYTES);
    NTFSPut16(record + 8, LOG_OPEN_ATTRIBUTE_BYTES);
    NTFSPut16(record + 20, change->sectors_per_cluster);
    NTFSPut64(record + 32, UINT64_MAX);
    NTFSPut32(record + 40, UINT32_MAX);
    NTFSPut32(record + 48, 0x80); /* $MFT's unnamed $DATA */
    NTFSPut64(record + 56, change->reference);
    NTFSPut64(record + 64, checkpoint); /* LSN preceding the open record */

    undo_offset = ALIGNED(LOG_OPERATION_BYTES + change->bytes);
    record = AppendOperation(&log, NTFS_LOG_UPDATE_RESIDENT, NTFS_LOG_UPDATE_RESIDENT,
                             ALIGNED(undo_offset + change->bytes), 0);
    NTFSPut64(record - LOG_HEADER + 16, NTFSGet64(record - LOG_HEADER + 8));
    NTFSPut16(record + 6, change->bytes);
    NTFSPut16(record + 8, undo_offset);
    NTFSPut16(record + 10, change->bytes);
    NTFSPut16(record + 14, 1);
    NTFSPut16(record + 16, change->attr_offset);
    NTFSPut16(record + 18, change->value_offset);
    NTFSPut16(record + 20, change->sector_in_cluster);
    NTFSPut16(record + 22, LOG_FILE_RECORD_BYTES / NTFS_LOG_SECTOR_BYTES);
    NTFSPut64(record + 24, change->vcn);
    NTFSPut64(record + 32, change->lcn);
    memcpy(record + LOG_OPERATION_BYTES, change->after, change->bytes);
    memcpy(record + undo_offset, change->before, change->bytes);

    record = AppendOperation(&log, NTFS_LOG_FORGET, NTFS_LOG_COMPENSATION, LOG_OPERATION_BYTES, 2);
    NTFSPut16(record + 20, change->sectors_per_cluster);
    NTFSPut64(record + 32, UINT64_MAX);
    FinishLogPage(&log);

    memset(restart, 0, NTFS_WRITE_LOG_PAGE);
    memcpy(restart, "RSTR", 4);
    NTFSPut32(restart + 16, NTFS_WRITE_LOG_PAGE);
    NTFSPut32(restart + 20, NTFS_WRITE_LOG_PAGE);
    NTFSPut16(restart + 24, LOG_RESTART_DATA);
    NTFSPut16(restart + 26, 1);
    NTFSPut16(restart + 28, 1);
    area = restart + LOG_RESTART_DATA;
    NTFSPut64(area, log.last);
    NTFSPut16(area + 8, 1);
    NTFSPut16(area + 10, UINT16_MAX); /* no free client */
    NTFSPut32(area + 16, 64 - offset_bits);
    NTFSPut16(area + 20, LOG_CLIENT_DATA + 160);
    NTFSPut16(area + 22, LOG_CLIENT_DATA);
    NTFSPut64(area + 24, size);
    NTFSPut32(area + 32, log.body_bytes);
    NTFSPut16(area + 36, LOG_HEADER);
    NTFSPut16(area + 38, LOG_DATA);
    NTFSPut32(area + 40, 1);
    client = area + LOG_CLIENT_DATA;
    NTFSPut64(client, checkpoint);
    NTFSPut64(client + 8, checkpoint);
    NTFSPut16(client + 16, UINT16_MAX);
    NTFSPut16(client + 18, UINT16_MAX);
    NTFSPut32(client + 28, 8);
    memcpy(client + 32, "N\0T\0F\0S\0", 8);
    ProtectPage(restart, 30);
    return 1;
}


/* A clean restart can still coexist with a newer log page. Do
 * not discard that history when starting a new sequence on the copy. */
static int CleanWriteLogFloor(const struct NTFSLogSource *source, const uint8_t *header,
                              uint8_t *scratch, uint32_t scratch_bytes, uint64_t *floor)
{
    struct NTFSLogRestart restart;
    const uint64_t first = 2 * NTFS_WRITE_LOG_PAGE;
    uint64_t home, at;

    if (NTFSSelectLogRestart(source, header, scratch, scratch_bytes, &restart) != 1 ||
        restart.size != source->size || restart.size % NTFS_WRITE_LOG_PAGE ||
        restart.system_page != NTFS_WRITE_LOG_PAGE || restart.record_page != NTFS_WRITE_LOG_PAGE)
        return 0;
    home = first + (restart.major == 1 ? 2u : 32u) * NTFS_WRITE_LOG_PAGE;
    for (at = first; at < source->size; at += NTFS_WRITE_LOG_PAGE) {
        unsigned pos = 0;
        uint64_t last;

        if (!source->read(source->context, at, scratch, NTFS_WRITE_LOG_PAGE))
            return 0;
        while (pos < NTFS_WRITE_LOG_PAGE && NTFSGet32(scratch + pos) == UINT32_MAX)
            pos += 4;
        if (pos == NTFS_WRITE_LOG_PAGE)
            continue;
        if (!NTFSDecodeLogPage(scratch, &restart))
            return 0;
        last = restart.major == 1 && at < home ? NTFSGet64(scratch + 32) : NTFSGet64(scratch + 8);
        if (last > restart.lsn || NTFSGet64(scratch + 32) > restart.lsn)
            return 0;
    }
    *floor = restart.lsn;
    return 1;
}

/* Author one committed transaction on a private volume image. The output
 * deliberately retains the log so the next mount can replay the change. */
int NTFSStageResidentWrite(const struct NTFSImageIO *io, uint64_t id, unsigned offset,
                           const uint8_t *data, unsigned bytes)
{
    struct NTFSLogImage *image = NTFSOpenLogImage(io);
    struct NTFSLogReplay *verify = NULL;
    const struct NTFSLogSource *source;
    struct NTFSResidentWrite change;
    uint8_t header[NTFS_LOG_SECTOR_BYTES], *scratch = NULL;
    const uint32_t work_bytes = 3 * NTFS_WRITE_LOG_PAGE + LOG_FILE_RECORD_BYTES;
    uint32_t scratch_bytes;
    uint64_t log_lsn = 0;
    int reuse, ok = 0;

    if (!image || !NTFSLogImageCanRecover(image))
        goto done;
    source = NTFSLogImageSource(image);
    if (!source->read(source->context, 0, header, sizeof(header)) ||
        !(scratch_bytes = NTFSLogScratchBytes(header)))
        goto done;
    if (scratch_bytes < work_bytes)
        scratch_bytes = work_bytes;
    scratch = malloc(scratch_bytes);
    if (!scratch || NTFSInspectLog(source, header, scratch, scratch_bytes) != NTFS_LOG_CLEAN)
        goto done;
    reuse = !memcmp(header, "RSTR", 4);
    if (reuse && !CleanWriteLogFloor(source, header, scratch, scratch_bytes, &log_lsn))
        goto done;
    if (!NTFSLogImageResidentWrite(image, &change, scratch + 3 * NTFS_WRITE_LOG_PAGE,
                                   id, offset, data, bytes) ||
        !memcmp(change.before, change.after, change.bytes) ||
        !NTFSLogImageWriteLSN(image, &change.lsn_floor))
        goto done;
    if (change.lsn_floor < log_lsn)
        change.lsn_floor = log_lsn;
    if (!BuildResidentWrite(scratch, scratch + NTFS_WRITE_LOG_PAGE, scratch + 2 * NTFS_WRITE_LOG_PAGE,
                            source->size, &change) ||
        !NTFSLogImageWriteLog(image, scratch, scratch + NTFS_WRITE_LOG_PAGE,
                              scratch + 2 * NTFS_WRITE_LOG_PAGE, reuse))
        goto done;
    verify = NTFSPrepareLogRecovery(io, 128, NULL);
    if (verify) {
        const uint8_t *original = scratch + 3 * NTFS_WRITE_LOG_PAGE;
        unsigned first = NTFSGet16(original + 20);
        unsigned start = change.attr_offset + change.value_offset, end = start + bytes;
        uint64_t at = (change.lcn * change.sectors_per_cluster + change.sector_in_cluster) *
            NTFS_LOG_SECTOR_BYTES;

        if (NTFSLogImageRead(image, at, scratch, LOG_FILE_RECORD_BYTES)) {
            NTFSOverlayLogRecovery(verify, at, scratch, LOG_FILE_RECORD_BYTES);
            ok = NTFSDecodeRecord(scratch, LOG_FILE_RECORD_BYTES, "FILE") == NTFS_RECORD_OK &&
                !memcmp(scratch + first, original + first, start - first) &&
                !memcmp(scratch + start, data, bytes) &&
                !memcmp(scratch + end, original + end, LOG_FILE_RECORD_BYTES - end);
        }
    }
done:
    NTFSFreeLogRecovery(verify);
    NTFSCloseLogImage(image);
    free(scratch);
    return ok;
}
