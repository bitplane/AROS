/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */

#define _FILE_OFFSET_BITS 64
#define _XOPEN_SOURCE 700

#include <stdlib.h>
#include <string.h>

#include "ntfs_log_image.h"
#include "ntfs_record.h"

#define BOOT_SECTOR_BYTES 512u
#define FILE_RECORD_BYTES 1024u
#define MAX_RUNS (FILE_RECORD_BYTES / 3)
#define LOG_FILE_RECORD 2u
#define ATTRIBUTE_DATA 0x80u

struct DataRun {
    uint64_t lcn;
    uint64_t clusters;
};

struct DataStream {
    uint64_t size;
    unsigned count;
    struct DataRun runs[MAX_RUNS];
};

struct NTFSLogImage {
    struct NTFSLogSource source;
    FILE *file;
    uint64_t clusters;
    uint32_t cluster_bytes;
    struct DataStream log;
};

static int ReadAt(FILE *file, uint64_t offset, void *out, uint32_t bytes)
{
#ifdef __AROS__
    if (fseeko64(file, offset, SEEK_SET) != 0)
#else
    if (fseeko(file, offset, SEEK_SET) != 0)
#endif
        return 0;
    return fread(out, 1, bytes, file) == bytes;
}

static uint64_t RunInteger(const uint8_t *p, unsigned bytes)
{
    uint64_t value = 0;

    while (bytes)
        value = (value << 8) | p[--bytes];
    return value;
}

/* Both system streams must have mapped, uncompressed base extents. */
static int DecodeStream(const uint8_t *attribute, uint32_t bytes, const struct NTFSLogImage *image,
                        struct DataStream *stream)
{
    uint64_t lcn = 0, vcn = 0, allocated;
    uint32_t offset = NTFSGet16(attribute + 32);
    const uint8_t *p, *end = attribute + bytes;

    if (offset < 64 || offset >= bytes || NTFSGet64(attribute + 16) || NTFSGet16(attribute + 12))
        return 0;
    stream->count = 0;
    stream->size = NTFSGet64(attribute + 48);
    allocated = NTFSGet64(attribute + 40);
    if (!stream->size || stream->size > allocated || NTFSGet64(attribute + 56) != stream->size)
        return 0;

    for (p = attribute + offset; p < end && *p;) {
        unsigned sizes = *p++, count_bytes = sizes & 15, lcn_bytes = sizes >> 4;
        uint64_t count, delta;

        if (!count_bytes || count_bytes > 8 || !lcn_bytes || lcn_bytes > 8 ||
            (size_t)(end - p) < count_bytes + lcn_bytes || (p[count_bytes - 1] & 0x80))
            return 0;
        count = RunInteger(p, count_bytes);
        p += count_bytes;
        delta = RunInteger(p, lcn_bytes);
        if (p[lcn_bytes - 1] & 0x80) {
            if (lcn_bytes < 8)
                delta |= UINT64_MAX << (8 * lcn_bytes);
            delta = 0 - delta;
            if (delta > lcn)
                return 0;
            lcn -= delta;
        } else {
            if (delta >= image->clusters - lcn)
                return 0;
            lcn += delta;
        }
        if (!count || count > image->clusters - vcn || !lcn || count > image->clusters - lcn ||
            stream->count == MAX_RUNS)
            return 0;
        stream->runs[stream->count++] = (struct DataRun){ lcn, count };
        vcn += count;
        p += lcn_bytes;
    }
    return p < end && vcn && NTFSGet64(attribute + 24) == vcn - 1 &&
        allocated == vcn * image->cluster_bytes;
}

static int FindData(uint8_t *record, const struct NTFSLogImage *image, struct DataStream *stream)
{
    uint32_t first = NTFSGet16(record + 20), used = NTFSGet32(record + 24), at;

    if (NTFSDecodeRecord(record, FILE_RECORD_BYTES, "FILE") != NTFS_RECORD_OK ||
        used > FILE_RECORD_BYTES || first < NTFSGet16(record + 4) + 2u * NTFSGet16(record + 6) ||
        !(NTFSGet16(record + 22) & 1) || NTFSGet64(record + 32) ||
        NTFSGet32(record + 28) != FILE_RECORD_BYTES)
        return 0;

    for (at = first; at <= used && used - at >= 24;) {
        const uint8_t *attr = record + at;
        uint32_t type = NTFSGet32(attr), bytes = NTFSGet32(attr + 4);

        if (type == UINT32_MAX || bytes < 24 || bytes > used - at || (bytes & 7))
            return 0;
        if (type == ATTRIBUTE_DATA && !attr[9])
            return attr[8] == 1 && bytes >= 64 && DecodeStream(attr, bytes, image, stream);
        at += bytes;
    }
    return 0;
}

static int ReadStream(const struct NTFSLogImage *image, const struct DataStream *stream,
                      uint64_t offset, void *buffer, uint32_t bytes)
{
    uint8_t *out = buffer;
    unsigned i;

    if (offset > stream->size || bytes > stream->size - offset)
        return 0;
    for (i = 0; bytes && i < stream->count; ++i) {
        const struct DataRun *run = &stream->runs[i];
        uint64_t extent = run->clusters * image->cluster_bytes;
        uint32_t part;

        if (offset >= extent) {
            offset -= extent;
            continue;
        }
        part = extent - offset < bytes ? extent - offset : bytes;
        if (!ReadAt(image->file, run->lcn * image->cluster_bytes + offset, out, part))
            return 0;
        out += part;
        bytes -= part;
        offset = 0;
    }
    return !bytes;
}

static int ReadLog(void *context, uint64_t offset, void *out, uint32_t bytes)
{
    const struct NTFSLogImage *image = context;

    return ReadStream(image, &image->log, offset, out, bytes);
}

struct NTFSLogImage *NTFSOpenLogImage(FILE *file)
{
    uint8_t boot[BOOT_SECTOR_BYTES], record[FILE_RECORD_BYTES];
    struct NTFSLogImage *image;
    uint64_t sectors, mft;
    unsigned sectors_per_cluster;
    int64_t bytes;

#ifdef __AROS__
    if (fseeko64(file, 0, SEEK_END) != 0 || (bytes = ftello64(file)) < 0)
#else
    if (fseeko(file, 0, SEEK_END) != 0 || (bytes = ftello(file)) < 0)
#endif
        return NULL;
    if (!ReadAt(file, 0, boot, sizeof(boot)) || memcmp(boot + 3, "NTFS    ", 8) ||
        NTFSGet16(boot + 11) != BOOT_SECTOR_BYTES || NTFSGet16(boot + 510) != 0xaa55)
        return NULL;
    sectors = NTFSGet64(boot + 40);
    mft = NTFSGet64(boot + 48);
    sectors_per_cluster = boot[13];
    if (!sectors_per_cluster || sectors_per_cluster > 8 || (sectors_per_cluster & (sectors_per_cluster - 1)) ||
        !sectors || sectors > (uint64_t)bytes / BOOT_SECTOR_BYTES ||
        (boot[64] != 246 && (boot[64] > 2 || boot[64] * sectors_per_cluster != 2)))
        return NULL;

    image = malloc(sizeof(*image));
    if (!image)
        return NULL;
    image->file = file;
    image->cluster_bytes = sectors_per_cluster * BOOT_SECTOR_BYTES;
    image->clusters = sectors / sectors_per_cluster;

    /* Reuse the run buffer. $MFT is only needed to find record 2. */
    if (!mft || mft >= image->clusters ||
        !ReadAt(file, mft * image->cluster_bytes, record, sizeof(record)) ||
        !FindData(record, image, &image->log) || image->log.runs[0].lcn != mft ||
        !ReadStream(image, &image->log, LOG_FILE_RECORD * FILE_RECORD_BYTES, record, sizeof(record)) ||
        !FindData(record, image, &image->log))
        goto fail;
    image->source = (struct NTFSLogSource){ image, image->log.size, ReadLog };
    return image;

fail:
    free(image);
    return NULL;
}

void NTFSCloseLogImage(struct NTFSLogImage *image)
{
    free(image);
}

const struct NTFSLogSource *NTFSLogImageSource(const struct NTFSLogImage *image)
{
    return &image->source;
}
