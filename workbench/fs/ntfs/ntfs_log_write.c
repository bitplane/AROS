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

struct LogWriter {
    struct LogPage page;
    unsigned count, capacity;
    uint64_t undo_head;
};

_Static_assert(LOG_DATA + 5 * LOG_HEADER + LOG_CHECKPOINT_BYTES + LOG_OPEN_ATTRIBUTE_BYTES +
               LOG_OPERATION_BYTES + 2 * LOG_FILE_RECORD_BYTES +
               2 * LOG_OPERATION_BYTES <= NTFS_WRITE_LOG_PAGE, "resident transaction must fit in one log page");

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

/* Never leave room for a record header without room for a no-op body.
 * The padding keeps the backwards walk able to find the next boundary. */
static uint8_t *NextRecord(struct LogWriter *writer, unsigned type, unsigned transaction,
                            unsigned bytes, unsigned flags)
{
    struct LogPage *page = &writer->page;
    unsigned needed = ALIGNED(LOG_HEADER + bytes);
    unsigned space = NTFS_WRITE_LOG_PAGE - page->next;
    const unsigned min_padding = LOG_HEADER + LOG_OPERATION_BYTES;

    if (needed > NTFS_WRITE_LOG_PAGE - LOG_DATA - min_padding)
        return NULL;
    if (needed > space || (space - needed >= LOG_HEADER && space - needed < min_padding)) {
        if (writer->count == writer->capacity)
            return NULL;
        if (space >= min_padding) {
            uint8_t *noop = AppendRecord(page, 1, LOG_CLIENT_TX, space - LOG_HEADER, 0);

            NTFSPut64(noop - LOG_HEADER + 16, writer->undo_head);
            NTFSPut16(noop + 4, LOG_OPERATION_BYTES);
            NTFSPut16(noop + 8, LOG_OPERATION_BYTES);
        }
        FinishLogPage(page);
        ++writer->count;
        page->home += NTFS_WRITE_LOG_PAGE;
        page->page += NTFS_WRITE_LOG_PAGE;
        page->next = LOG_DATA;
    }
    return AppendRecord(page, type, transaction, bytes, flags);
}

static uint8_t *AppendOperation(struct LogWriter *writer, unsigned op, unsigned undo,
                                unsigned bytes, unsigned flags)
{
    uint8_t *body = NextRecord(writer, 1, LOG_CLIENT_TX, bytes, flags);

    if (!body)
        return NULL;
    NTFSPut16(body, op);
    NTFSPut16(body + 2, undo);
    NTFSPut16(body + 4, LOG_OPERATION_BYTES);
    NTFSPut16(body + 8, LOG_OPERATION_BYTES);
    NTFSPut16(body + 12, 24); /* first open-attribute slot */
    return body;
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

static int AppendResidentUpdate(struct LogWriter *writer, const struct NTFSResidentWrite *change)
{
    unsigned undo_offset = LOG_OPERATION_BYTES + LOG_FILE_RECORD_BYTES;
    uint8_t *record = AppendOperation(writer, NTFS_LOG_INITIALIZE_FILE, NTFS_LOG_INITIALIZE_FILE,
                                       undo_offset + LOG_FILE_RECORD_BYTES, 0);

    if (!record)
        return 0;
    NTFSPut64(record - LOG_HEADER + 16, writer->undo_head);
    writer->undo_head = writer->page.last;
    NTFSPut16(record + 6, LOG_FILE_RECORD_BYTES);
    NTFSPut16(record + 8, undo_offset);
    NTFSPut16(record + 10, LOG_FILE_RECORD_BYTES);
    NTFSPut16(record + 14, 1);
    NTFSPut16(record + 20, change->sector_in_cluster);
    NTFSPut16(record + 22, LOG_FILE_RECORD_BYTES / NTFS_LOG_SECTOR_BYTES);
    NTFSPut64(record + 24, change->vcn);
    NTFSPut64(record + 32, change->lcn);
    /* Replay can replace the entire FILE record even if the home write
     * interrupted its update sequence. Keep the full preimage for undo. */
    memcpy(record + LOG_OPERATION_BYTES, change->before_record, LOG_FILE_RECORD_BYTES);
    memcpy(record + LOG_OPERATION_BYTES + change->value_offset,
           change->after, change->bytes);
    memcpy(record + undo_offset, change->before_record, LOG_FILE_RECORD_BYTES);
    return 1;
}

/* The NTFS client uses its 1.0 checkpoint and open-attribute format
 * under LFS 1.1. Keep one transaction across all record pages. */
static int BuildResidentWrites(struct LogWriter *writer, uint8_t *restart, uint8_t *previous,
                               uint64_t size, uint64_t floor,
                               const struct NTFSResidentWrite *changes, unsigned count)
{
    unsigned offset_bits = 0, i;
    uint64_t value, checkpoint, step;
    struct LogPage *page = &writer->page;
    uint8_t *record, *client, *area;

    for (value = size / 8; value; value >>= 1)
        ++offset_bits;
    page->sequence_base = floor & ~(UINT64_MAX >> (64 - offset_bits));
    step = UINT64_C(1) << offset_bits;
    if (page->sequence_base > UINT64_MAX - 2 * step)
        return 0;
    page->sequence_base += 2 * step;
    BuildPreviousPage(previous, size - NTFS_WRITE_LOG_PAGE, page->sequence_base - step);

    record = NextRecord(writer, 2, 0, LOG_CHECKPOINT_BYTES, 0);
    if (!record)
        return 0;
    NTFSPut32(record, 1);
    checkpoint = page->last;
    record = AppendOperation(writer, NTFS_LOG_OPEN_ATTRIBUTE, NTFS_LOG_NOOP, LOG_OPEN_ATTRIBUTE_BYTES, 4);
    if (!record)
        return 0;
    NTFSPut16(record + 6, LOG_OPEN_ATTRIBUTE_BYTES - LOG_OPERATION_BYTES);
    NTFSPut16(record + 8, LOG_OPEN_ATTRIBUTE_BYTES);
    NTFSPut16(record + 20, changes[0].sectors_per_cluster);
    NTFSPut64(record + 32, UINT64_MAX);
    NTFSPut32(record + 40, UINT32_MAX);
    /* All staged updates use the same open-attribute slot for $MFT::$DATA. */
    NTFSPut32(record + 48, 0x80);
    NTFSPut64(record + 56, changes[0].reference);
    NTFSPut64(record + 64, checkpoint); /* LSN preceding the open record */
    writer->undo_head = page->last;

    for (i = 0; i < count; ++i)
        if (!AppendResidentUpdate(writer, &changes[i]))
            return 0;

    record = AppendOperation(writer, NTFS_LOG_FORGET, NTFS_LOG_COMPENSATION, LOG_OPERATION_BYTES, 2);
    if (!record)
        return 0;
    NTFSPut16(record + 20, changes[0].sectors_per_cluster);
    NTFSPut64(record + 32, UINT64_MAX);
    FinishLogPage(page);

    memset(restart, 0, NTFS_WRITE_LOG_PAGE);
    memcpy(restart, "RSTR", 4);
    NTFSPut32(restart + 16, NTFS_WRITE_LOG_PAGE);
    NTFSPut32(restart + 20, NTFS_WRITE_LOG_PAGE);
    NTFSPut16(restart + 24, LOG_RESTART_DATA);
    NTFSPut16(restart + 26, 1);
    NTFSPut16(restart + 28, 1);
    area = restart + LOG_RESTART_DATA;
    NTFSPut64(area, page->last);
    NTFSPut16(area + 8, 1);
    NTFSPut16(area + 10, UINT16_MAX); /* no free client */
    NTFSPut32(area + 16, 64 - offset_bits);
    NTFSPut16(area + 20, LOG_CLIENT_DATA + 160);
    NTFSPut16(area + 22, LOG_CLIENT_DATA);
    NTFSPut64(area + 24, size);
    NTFSPut32(area + 32, page->body_bytes);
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

static int VerifyOverwrite(const struct NTFSLogImage *image, const struct NTFSLogReplay *verify,
                            const struct NTFSResidentWrite *change, const uint8_t *original,
                            uint8_t *record)
{
    unsigned first = NTFSGet16(original + 20);
    unsigned start = change->value_offset, end = start + change->bytes;
    uint64_t at = (change->lcn * change->sectors_per_cluster + change->sector_in_cluster) *
        NTFS_LOG_SECTOR_BYTES;

    if (first > start || end > LOG_FILE_RECORD_BYTES ||
        !NTFSLogImageRead(image, at, record, LOG_FILE_RECORD_BYTES))
        return 0;
    NTFSOverlayLogRecovery(verify, at, record, LOG_FILE_RECORD_BYTES);
    return NTFSDecodeRecord(record, LOG_FILE_RECORD_BYTES, "FILE") == NTFS_RECORD_OK &&
        !memcmp(record + first, original + first, start - first) &&
        !memcmp(record + start, change->after, change->bytes) &&
        !memcmp(record + end, original + end, LOG_FILE_RECORD_BYTES - end);
}

/* The caller publishes its private image only after replay proves every
 * staged update. The home records on the image are still unchanged. */
int NTFSStageResidentWrites(const struct NTFSImageIO *io, const struct NTFSStagedWrite *writes, unsigned count)
{
    struct NTFSLogImage *image = NTFSOpenLogImage(io);
    struct NTFSLogReplay *verify = NULL;
    const struct NTFSLogSource *source;
    struct NTFSResidentWrite *changes = NULL;
    struct LogWriter writer = {
        .page = { .home = NTFS_WRITE_LOG_HOME, .next = LOG_DATA },
        .count = 1
    };
    uint8_t header[NTFS_LOG_SECTOR_BYTES], *scratch = NULL, *pages = NULL, *originals = NULL;
    const uint32_t work_bytes = 2 * NTFS_WRITE_LOG_PAGE;
    uint32_t scratch_bytes;
    uint64_t log_lsn = 0, floor, available_pages;
    unsigned i, j;
    int reuse, ok = 0;

    if (!count || count > NTFS_STAGE_MAX_WRITES || !image || !NTFSLogImageCanRecover(image))
        goto done;
    source = NTFSLogImageSource(image);
    if (source->size < NTFS_WRITE_LOG_HOME + 2 * NTFS_WRITE_LOG_PAGE ||
        source->size > UINT32_MAX || source->size % NTFS_WRITE_LOG_PAGE ||
        !source->read(source->context, 0, header, sizeof(header)) ||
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

    available_pages = (source->size - NTFS_WRITE_LOG_HOME) / NTFS_WRITE_LOG_PAGE - 1;
    writer.capacity = available_pages < count + 1 ? available_pages : count + 1;
    pages = calloc(writer.capacity, NTFS_WRITE_LOG_PAGE);
    originals = malloc(count * LOG_FILE_RECORD_BYTES);
    changes = malloc(count * sizeof(*changes));
    if (!pages || !originals || !changes || !NTFSLogImageWriteLSN(image, &floor))
        goto done;
    if (floor < log_lsn)
        floor = log_lsn;
    writer.page.page = pages;

    for (i = 0; i < count; ++i) {
        uint8_t *original = originals + i * LOG_FILE_RECORD_BYTES;

        for (j = 0; j < i; ++j)
            if (writes[i].record == writes[j].record)
                goto done;
        if (!NTFSLogImageResidentWrite(image, &changes[i], original, writes[i].record,
                                       writes[i].offset, writes[i].data, writes[i].bytes) ||
            !memcmp(original + changes[i].value_offset,
                    changes[i].after, changes[i].bytes))
            goto done;
    }
    if (!BuildResidentWrites(&writer, scratch, scratch + NTFS_WRITE_LOG_PAGE, source->size, floor, changes, count) ||
        !NTFSLogImageWriteLog(image, scratch, pages, writer.count, scratch + NTFS_WRITE_LOG_PAGE, reuse))
        goto done;
    /* The batch contains exactly one overlay block per record. */
    verify = NTFSPrepareLogRecovery(io, NTFS_STAGE_MAX_WRITES, NULL);
    if (!verify)
        goto done;
    for (i = 0; i < count; ++i)
        if (!VerifyOverwrite(image, verify, &changes[i], originals + i * LOG_FILE_RECORD_BYTES, scratch))
            goto done;
    ok = 1;
done:
    NTFSFreeLogRecovery(verify);
    NTFSCloseLogImage(image);
    free(changes);
    free(originals);
    free(pages);
    free(scratch);
    return ok;
}
