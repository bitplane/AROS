/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "ntfs_log_image.h"
#include "ntfs_log_patch.h"
#include "ntfs_record.h"

enum Kind { RAW, FILE_RECORD, INDEX_RECORD };

struct Block {
    uint64_t at;
    uint64_t vbo;
    struct NTFSLogTarget target;
    uint32_t bytes;
    enum Kind kind;
    int valid;
    int changed;
    uint8_t data[];
};

struct Replay {
    struct Block **blocks;
    unsigned blocks_count;
    unsigned blocks_capacity;
    const struct NTFSLogGeometry *geometry;
    const struct NTFSLogImage *image;
    uint64_t undo_lsn;
    uint64_t applied[2];
};

static const char *BlockMagic(enum Kind kind)
{
    return kind == FILE_RECORD ? "FILE" : "INDX";
}

static struct Block *LoadBlock(struct Replay *replay, uint64_t at, uint64_t vbo,
                               uint32_t bytes, enum Kind kind, const struct NTFSLogTarget *target)
{
    unsigned high = replay->blocks_count, low = 0;
    struct Block *block;

    while (low < high) {
        unsigned mid = low + (high - low) / 2;

        if (replay->blocks[mid]->at < at)
            low = mid + 1;
        else
            high = mid;
    }
    if (low < replay->blocks_count && replay->blocks[low]->at == at) {
        block = replay->blocks[low];
        return block->bytes == bytes && block->kind == kind && block->vbo == vbo &&
            block->target.file == target->file && block->target.attribute == target->attribute ? block : NULL;
    }
    if (!NTFSLogImageRange(replay->image, at, bytes) || (low && replay->blocks[low - 1]->at + replay->blocks[low - 1]->bytes > at) ||
        (low < replay->blocks_count && at + bytes > replay->blocks[low]->at))
        return NULL;
    if (replay->blocks_count == replay->blocks_capacity) {
        unsigned capacity = replay->blocks_capacity ? replay->blocks_capacity * 2 : 128;
        struct Block **blocks;

        if (capacity > 32768)
            return NULL;
        blocks = realloc(replay->blocks, capacity * sizeof(*blocks));
        if (!blocks)
            return NULL;
        replay->blocks = blocks;
        replay->blocks_capacity = capacity;
    }
    block = malloc(sizeof(*block) + bytes);
    if (!block)
        return NULL;
    *block = (struct Block){ .at = at, .vbo = vbo, .target = *target, .bytes = bytes, .kind = kind };
    if (!NTFSLogImageRead(replay->image, at, block->data, bytes)) {
        free(block);
        return NULL;
    }
    block->valid = kind == RAW || NTFSDecodeRecord(block->data, bytes, BlockMagic(kind)) == NTFS_RECORD_OK;
    memmove(replay->blocks + low + 1, replay->blocks + low,
            (replay->blocks_count - low) * sizeof(*replay->blocks));
    replay->blocks[low] = block;
    ++replay->blocks_count;
    return block;
}

static int OperationKind(unsigned op, const struct NTFSLogTarget *target, enum Kind *kind)
{
    int mft = (target->file & 0xffffffffffffULL) == 0 && target->attribute == 0x80;

    switch (op) {
    case NTFS_LOG_INITIALIZE_FILE:
    case NTFS_LOG_DEALLOCATE_FILE:
    case NTFS_LOG_CREATE_ATTRIBUTE:
    case NTFS_LOG_DELETE_ATTRIBUTE:
    case NTFS_LOG_UPDATE_RESIDENT:
    case NTFS_LOG_UPDATE_MAPPING:
    case NTFS_LOG_UPDATE_SIZES:
    case NTFS_LOG_INSERT_ROOT_ENTRY:
    case NTFS_LOG_DELETE_ROOT_ENTRY:
    case NTFS_LOG_SET_ROOT_CHILD:
    case NTFS_LOG_UPDATE_ROOT_NAME:
    case NTFS_LOG_UPDATE_ROOT_DATA:
    case NTFS_LOG_ZERO_RECORD_TAIL:
        *kind = FILE_RECORD;
        return mft;
    case NTFS_LOG_INSERT_INDEX_ENTRY:
    case NTFS_LOG_DELETE_INDEX_ENTRY:
    case NTFS_LOG_WRITE_INDEX_TAIL:
    case NTFS_LOG_SET_INDEX_CHILD:
    case NTFS_LOG_UPDATE_INDEX_NAME:
    case NTFS_LOG_UPDATE_INDEX_DATA:
        *kind = INDEX_RECORD;
        return target->attribute == 0xa0;
    case NTFS_LOG_UPDATE_NONRESIDENT:
        *kind = target->attribute == 0xa0 ? INDEX_RECORD : RAW;
        return !mft;
    case NTFS_LOG_SET_BITS:
    case NTFS_LOG_CLEAR_BITS:
        *kind = RAW;
        return !mft && (target->attribute == 0x80 || target->attribute == 0xb0);
    default:
        return 0;
    }
}

static int PatchRaw(struct Replay *replay, const uint8_t *lcns, unsigned count, unsigned at, uint64_t virtual_base,
                     const struct NTFSLogPatch *patch, const struct NTFSLogTarget *target)
{
    uint64_t start = at, end;
    uint64_t first = 0, bits_end = 0;
    int bitmap = patch->operation != NTFS_LOG_UPDATE_NONRESIDENT;

    if (bitmap) {
        if (patch->bytes != 8)
            return 0;
        first = NTFSGet32(patch->data);
        bits_end = first + NTFSGet32(patch->data + 4);
        start += first / 8;
        end = at + (bits_end + 7) / 8;
    } else {
        start += patch->record_offset + patch->attribute_offset;
        end = start + patch->bytes;
    }
    if (end > (uint64_t)replay->geometry->cluster_bytes * count)
        return 0;
    while (start < end) {
        unsigned within = start % replay->geometry->cluster_bytes;
        unsigned part = replay->geometry->cluster_bytes - within;
        uint64_t lcn = NTFSGet64(lcns + 8 * (start / replay->geometry->cluster_bytes));
        struct Block *block;

        if (part > end - start)
            part = end - start;
        block = LoadBlock(replay, lcn * replay->geometry->cluster_bytes, virtual_base + start - within,
                          replay->geometry->cluster_bytes, RAW, target);
        if (!block)
            return 0;
        if (bitmap) {
            uint64_t over = (start + part - at) * 8;

            if (over > bits_end)
                over = bits_end;
            while (first < over) {
                unsigned bit = first % 8;
                unsigned where = within + (at + first / 8 - start);

                if (patch->operation == NTFS_LOG_SET_BITS)
                    block->data[where] |= 1u << bit;
                else
                    block->data[where] &= ~(1u << bit);
                ++first;
            }
        } else {
            memcpy(block->data + within, patch->data + start - at - patch->record_offset -
                   patch->attribute_offset, part);
        }
        block->changed = 1;
        start += part;
    }
    return 1;
}

static int Apply(void *context, const struct NTFSLogTarget *target,
                 const struct NTFSLogRecord *record, const struct NTFSLogUpdate *update, int undo)
{
    struct Replay *replay = context;
    const uint8_t *body = record->data, *lcns = body + 32;
    unsigned at = NTFSGet16(body + 20) * 512u, count = NTFSGet16(body + 14);
    unsigned size, first, n;
    uint64_t lcn, vcn = NTFSGet64(body + 24);
    struct NTFSLogPatch patch = {
        .data = undo ? update->undo_data : update->redo_data,
        .operation = undo ? update->undo : update->redo,
        .bytes = undo ? update->undo_bytes : update->redo_bytes,
        .replaced = undo ? update->redo_bytes : update->undo_bytes,
        .record_offset = NTFSGet16(body + 16),
        .attribute_offset = NTFSGet16(body + 18)
    };
    enum Kind kind;
    struct Block *block;
    uint8_t zeroed[4096];
    int initialize;

    /* NTFSVisitLogUpdates has checked the LCN array and both payload ranges. */
    if (vcn > UINT64_MAX / replay->geometry->cluster_bytes ||
        (uint64_t)count * replay->geometry->cluster_bytes >
        UINT64_MAX - vcn * replay->geometry->cluster_bytes)
        goto fail;
    for (n = 0; n < count; ++n)
        if (!NTFSGet64(lcns + 8 * n) || NTFSGet64(lcns + 8 * n) >= replay->geometry->clusters)
            goto fail;
    if (!OperationKind(patch.operation, target, &kind))
        goto fail;
    if (!undo && update->redo_present < patch.bytes) {
        if (patch.bytes > sizeof(zeroed))
            goto fail;
        memcpy(zeroed, patch.data, update->redo_present);
        memset(zeroed + update->redo_present, 0, patch.bytes - update->redo_present);
        patch.data = zeroed;
    }
    if (kind == RAW) {
        if (!PatchRaw(replay, lcns, count, at, vcn * replay->geometry->cluster_bytes, &patch, target))
            goto fail;
        ++replay->applied[undo];
        return 1;
    }
    size = kind == FILE_RECORD ? 1024 : replay->geometry->index_bytes;
    if (NTFSGet16(body + 22) * 512u != size || at + size > (uint64_t)count * replay->geometry->cluster_bytes ||
        at % size)
        goto fail;
    first = at / replay->geometry->cluster_bytes;
    lcn = NTFSGet64(lcns + 8 * first);
    for (n = first + 1; n <= (at + size - 1) / replay->geometry->cluster_bytes; ++n)
        if (NTFSGet64(lcns + 8 * n) != lcn + n - first)
            goto fail;
    block = LoadBlock(replay, lcn * replay->geometry->cluster_bytes + at % replay->geometry->cluster_bytes,
                      vcn * replay->geometry->cluster_bytes + at, size, kind, target);
    if (!block)
        goto fail;
    if (block->valid && !undo && NTFSGet64(block->data + 8) >= record->lsn)
        return 1;
    initialize = patch.bytes >= 4 &&
        (patch.operation == NTFS_LOG_INITIALIZE_FILE ||
         (kind == INDEX_RECORD && patch.operation == NTFS_LOG_UPDATE_NONRESIDENT &&
          !patch.record_offset && !patch.attribute_offset)) &&
        !memcmp(patch.data, BlockMagic(kind), 4);
    if (!block->valid) {
        if (!initialize)
            goto fail;
        memset(block->data, 0, size);
    }
    if (kind == FILE_RECORD) {
        if (!NTFSLogPatchFile(block->data, size, &patch))
            goto fail;
    } else if (!NTFSLogPatchIndex(block->data, size, &patch)) {
        goto fail;
    }
    if (kind == FILE_RECORD && (NTFSGet16(block->data + 22) & 1) &&
        NTFSGet32(block->data + 44) != block->vbo / size)
        goto fail;
    if (patch.operation != NTFS_LOG_UPDATE_ROOT_DATA && patch.operation != NTFS_LOG_UPDATE_INDEX_DATA &&
        (undo || (patch.operation != NTFS_LOG_UPDATE_ROOT_NAME && patch.operation != NTFS_LOG_UPDATE_INDEX_NAME)))
        NTFSPut64(block->data + 8, undo ? replay->undo_lsn : record->lsn);
    block->valid = block->changed = 1;
    ++replay->applied[undo];
    return 1;
fail:
    fprintf(stderr, "Could not apply NTFS %s operation 0x%x at LSN 0x%" PRIx64 "\n",
            undo ? "undo" : "redo", patch.operation, record->lsn);
    return 0;
}

static int WriteUpdates(const struct Replay *replay)
{
    uint8_t storage[4096];
    unsigned i;

    for (i = 0; i < replay->blocks_count; ++i) {
        struct Block *block = replay->blocks[i];
        const uint8_t *data = block->data;

        if (!block->changed)
            continue;
        if (block->kind != RAW) {
            if (block->kind == INDEX_RECORD &&
                (!NTFSLogValidateIndex(block->data, block->bytes) ||
                 NTFSGet64(block->data + 16) != block->vbo / replay->geometry->cluster_bytes))
                return 0;
            if (NTFSEncodeRecord(block->data, storage, block->bytes, BlockMagic(block->kind)) != NTFS_RECORD_OK)
                return 0;
            data = storage;
        }
        if (!NTFSLogImageWrite(replay->image, block->at, data, block->bytes))
            return 0;
    }
    return 1;
}

static int VerifyTargets(const struct Replay *replay, const struct NTFSLogImage *updated)
{
    unsigned i;

    for (i = 0; i < replay->blocks_count; ++i) {
        const struct Block *block = replay->blocks[i];

        if (block->changed && !NTFSLogImageTarget(updated, block->target.file, block->target.attribute,
                                                  block->vbo, block->at, block->bytes)) {
            fprintf(stderr, "Could not verify the recovered stream at image byte 0x%" PRIx64 "\n",
                    block->at);
            return 0;
        }
    }
    return 1;
}

/* The caller owns this private copy and discards it on any failure. */
int NTFSRecoverLogImage(FILE *file)
{
    struct Replay replay = {0};
    struct NTFSLogImage *image = NTFSOpenLogImage(file), *updated = NULL;
    struct NTFSLogWalk *walk = NULL;
    struct NTFSLogAnalysis analysis;
    uint8_t header[NTFS_LOG_SECTOR_BYTES];
    const struct NTFSLogSource *source;
    uint32_t scratch_bytes;
    void *scratch;
    enum NTFSLogState state;
    unsigned i;
    int ok = 0;

    if (!image || !NTFSLogImageCanRecover(image))
        goto done;
    source = NTFSLogImageSource(image);
    if (!source->read(source->context, 0, header, sizeof(header)) ||
        !(scratch_bytes = NTFSLogScratchBytes(header)) || !(scratch = malloc(scratch_bytes)))
        goto done;
    state = NTFSInspectLog(source, header, scratch, scratch_bytes);
    free(scratch);
    if (state != NTFS_LOG_PENDING)
        goto done;
    replay.image = image;
    replay.geometry = NTFSLogImageGeometry(image);
    walk = NTFSOpenLogWalk(source);
    if (!walk || NTFSLogNewest(walk) == UINT64_MAX)
        goto done;
    replay.undo_lsn = NTFSLogNewest(walk) + 1;
    if (!NTFSVisitLogUpdates(walk, &analysis, Apply, &replay) || !WriteUpdates(&replay))
        goto done;
    updated = NTFSOpenLogImage(file);
    if (!updated || !NTFSLogImageSameStream(image, updated) ||
        !VerifyTargets(&replay, updated) || !NTFSLogImageFinishRecovery(updated))
        goto done;
    printf("Applied %" PRIu64 " redo and %" PRIu64 " undo records to the image copy\n",
           replay.applied[0], replay.applied[1]);
    ok = 1;
done:
    NTFSCloseLogWalk(walk);
    NTFSCloseLogImage(updated);
    NTFSCloseLogImage(image);
    for (i = 0; i < replay.blocks_count; ++i)
        free(replay.blocks[i]);
    free(replay.blocks);
    return ok;
}
