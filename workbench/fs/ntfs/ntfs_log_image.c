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
#define ATTRIBUTE_NAME 0x30u
#define ATTRIBUTE_VOLUME_INFO 0x70u
#define ATTRIBUTE_DATA 0x80u
#define NTFS_REFERENCE_RECORD 0xffffffffffffULL
#define NTFS_RECORD_IN_USE 0x01u
#define NTFS_FLAG_ALLOWED 0x0081u
#define CHECK_BUFFER_BYTES 32768u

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
    struct NTFSLogGeometry geometry;
    uint64_t mirror;
    struct DataStream mft;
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

static int WriteAt(FILE *file, uint64_t offset, const void *data, uint32_t bytes)
{
#ifdef __AROS__
    if (fseeko64(file, offset, SEEK_SET) != 0)
#else
    if (fseeko(file, offset, SEEK_SET) != 0)
#endif
        return 0;
    return fwrite(data, 1, bytes, file) == bytes;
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
            if (delta >= image->geometry.clusters - lcn)
                return 0;
            lcn += delta;
        }
        if (!count || count > image->geometry.clusters - vcn || !lcn || count > image->geometry.clusters - lcn ||
            stream->count == MAX_RUNS)
            return 0;
        stream->runs[stream->count++] = (struct DataRun){ lcn, count };
        vcn += count;
        p += lcn_bytes;
    }
    return p < end && vcn && NTFSGet64(attribute + 24) == vcn - 1 &&
        allocated == vcn * image->geometry.cluster_bytes;
}

static int FileBounds(const uint8_t *record, unsigned *first, unsigned *used)
{
    *first = NTFSGet16(record + 20);
    *used = NTFSGet32(record + 24);
    return !memcmp(record, "FILE", 4) && *used <= FILE_RECORD_BYTES &&
        *first >= 48 && *first >= NTFSGet16(record + 4) + 2u * NTFSGet16(record + 6) &&
        !(*first & 7) && *first <= *used && NTFSGet32(record + 28) == FILE_RECORD_BYTES;
}

static unsigned AttributeSize(const uint8_t *attr, unsigned remaining)
{
    unsigned size;

    if (remaining < 24 || NTFSGet32(attr) == UINT32_MAX || attr[8] > 1)
        return 0;
    size = NTFSGet32(attr + 4);
    return size >= (attr[8] ? 64u : 24u) && size <= remaining && !(size & 7) ? size : 0;
}

static int FindData(uint8_t *record, const struct NTFSLogImage *image, struct DataStream *stream)
{
    unsigned first, used, at, bytes;

    if (NTFSDecodeRecord(record, FILE_RECORD_BYTES, "FILE") != NTFS_RECORD_OK ||
        !FileBounds(record, &first, &used) || !(NTFSGet16(record + 22) & 1) || NTFSGet64(record + 32))
        return 0;
    for (at = first; (bytes = AttributeSize(record + at, used - at)) != 0; at += bytes) {
        const uint8_t *attr = record + at;

        if (NTFSGet32(attr) == ATTRIBUTE_DATA && !attr[9])
            return attr[8] && DecodeStream(attr, bytes, image, stream);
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
        uint64_t extent = run->clusters * image->geometry.cluster_bytes;
        uint32_t part;

        if (offset >= extent) {
            offset -= extent;
            continue;
        }
        part = extent - offset < bytes ? extent - offset : bytes;
        if (!ReadAt(image->file, run->lcn * image->geometry.cluster_bytes + offset, out, part))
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
    image->geometry.cluster_bytes = sectors_per_cluster * BOOT_SECTOR_BYTES;
    image->geometry.clusters = sectors / sectors_per_cluster;
    image->geometry.index_bytes = boot[68] <= 8 ? boot[68] * image->geometry.cluster_bytes :
        boot[68] == 244 ? 4096 : 0;
    image->mirror = NTFSGet64(boot + 56);

    if (!mft || mft >= image->geometry.clusters ||
        !ReadAt(file, mft * image->geometry.cluster_bytes, record, sizeof(record)) ||
        !FindData(record, image, &image->mft) || image->mft.runs[0].lcn != mft ||
        !ReadStream(image, &image->mft, LOG_FILE_RECORD * FILE_RECORD_BYTES, record, sizeof(record)) ||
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


const struct NTFSLogGeometry *NTFSLogImageGeometry(const struct NTFSLogImage *image)
{
    return &image->geometry;
}

static int ImageBounds(const struct NTFSLogImage *image, uint64_t at, uint32_t bytes)
{
    uint64_t end = image->geometry.clusters * image->geometry.cluster_bytes;

    return at <= end && bytes <= end - at;
}

int NTFSLogImageRead(const struct NTFSLogImage *image, uint64_t at, void *data, uint32_t bytes)
{
    return ImageBounds(image, at, bytes) && ReadAt(image->file, at, data, bytes);
}

int NTFSLogImageWrite(const struct NTFSLogImage *image, uint64_t at, const void *data, uint32_t bytes)
{
    return ImageBounds(image, at, bytes) && WriteAt(image->file, at, data, bytes);
}

static int OverlapsStream(const struct NTFSLogImage *image, const struct DataStream *stream,
                          uint64_t at, uint64_t bytes)
{
    uint64_t cluster_bytes = image->geometry.cluster_bytes;
    unsigned i;

    for (i = 0; i < stream->count; ++i) {
        const struct DataRun *run = &stream->runs[i];

        if (at < (run->lcn + run->clusters) * cluster_bytes && run->lcn * cluster_bytes < at + bytes)
            return 1;
    }
    return 0;
}

static int StreamPlacement(const struct NTFSLogImage *image, const struct DataStream *stream,
                           uint64_t at, uint64_t physical, unsigned bytes)
{
    unsigned i;

    for (i = 0; i < stream->count; ++i) {
        const struct DataRun *run = &stream->runs[i];
        uint64_t extent = run->clusters * image->geometry.cluster_bytes;
        uint64_t start = run->lcn * image->geometry.cluster_bytes;

        if (at < extent)
            return physical == start + at && bytes <= extent - at;
        at -= extent;
    }
    return 0;
}

/* Match the logged VCN and physical address against the recovered file's
 * run list before clearing the log. A type can have more than one name. */
int NTFSLogImageTarget(const struct NTFSLogImage *image, uint64_t reference, uint32_t type,
                       uint64_t at, uint64_t physical, unsigned bytes)
{
    uint8_t record[FILE_RECORD_BYTES];
    uint64_t id = reference & NTFS_REFERENCE_RECORD;
    unsigned first, used, size, pos;
    struct DataStream *stream;
    int matched = 0;

    if (!id && type == ATTRIBUTE_DATA)
        return StreamPlacement(image, &image->mft, at, physical, bytes);
    if (!ReadStream(image, &image->mft, id * FILE_RECORD_BYTES, record, sizeof(record)) ||
        NTFSDecodeRecord(record, FILE_RECORD_BYTES, "FILE") != NTFS_RECORD_OK ||
        !FileBounds(record, &first, &used) || !(NTFSGet16(record + 22) & 1) ||
        NTFSGet16(record + 16) != (reference >> 48))
        return 0;
    stream = malloc(sizeof(*stream));
    if (!stream)
        return 0;
    for (pos = first; (size = AttributeSize(record + pos, used - pos)) != 0; pos += size) {
        const uint8_t *attr = record + pos;

        if (NTFSGet32(attr) == type && attr[8] && DecodeStream(attr, size, image, stream) &&
            StreamPlacement(image, stream, at, physical, bytes)) {
            matched = 1;
            break;
        }
    }
    free(stream);
    return matched;
}

int NTFSLogImageRange(const struct NTFSLogImage *image, uint64_t at, unsigned bytes)
{
    uint64_t cluster_bytes = image->geometry.cluster_bytes;
    uint64_t mirror = image->mirror * cluster_bytes;

    return at >= cluster_bytes && ImageBounds(image, at, bytes) &&
        (at >= mirror + 4 * FILE_RECORD_BYTES || mirror >= at + bytes) &&
        !OverlapsStream(image, &image->log, at, bytes);
}

int NTFSLogImageSameStream(const struct NTFSLogImage *a, const struct NTFSLogImage *b)
{
    unsigned i;

    if (a->log.size != b->log.size || a->log.count != b->log.count)
        return 0;
    for (i = 0; i < a->log.count; ++i)
        if (a->log.runs[i].lcn != b->log.runs[i].lcn || a->log.runs[i].clusters != b->log.runs[i].clusters)
            return 0;
    return 1;
}

static const uint8_t *ResidentValue(const uint8_t *attr, unsigned bytes, unsigned *size)
{
    unsigned value = NTFSGet16(attr + 20);

    *size = NTFSGet32(attr + 16);
    if (attr[8] || value < 24 || value > bytes || *size > bytes - value)
        return NULL;
    return attr + value;
}

static int HibernationFile(const uint8_t *name, unsigned size)
{
    static const char hiber[] = "hiberfil.sys";
    unsigned i;

    if (size < 66 || (NTFSGet64(name) & NTFS_REFERENCE_RECORD) != 5 ||
        name[64] != sizeof(hiber) - 1 || size < 66 + 2 * (sizeof(hiber) - 1))
        return 0;
    for (i = 0; i < sizeof(hiber) - 1; ++i) {
        unsigned c = NTFSGet16(name + 66 + i * 2);

        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != (unsigned char)hiber[i])
            return 0;
    }
    return 1;
}

static int CheckRecoveredRecords(const struct NTFSLogImage *image, uint8_t *buffer)
{
    uint64_t at = 0;
    int version = 0;

    if (image->mft.size % FILE_RECORD_BYTES)
        return 0;
    /* Walk the initialized records, including extension records. Require
     * readable file names before ruling out a Windows hibernation file. */
    while (at < image->mft.size) {
        unsigned part = image->mft.size - at < CHECK_BUFFER_BYTES ?
            image->mft.size - at : CHECK_BUFFER_BYTES;
        unsigned i;

        if (!ReadStream(image, &image->mft, at, buffer, part))
            return 0;
        for (i = 0; i < part; i += FILE_RECORD_BYTES) {
            uint8_t *record = buffer + i;
            unsigned first, used, size, pos;
            int volume = at + i == 3 * FILE_RECORD_BYTES;

            if (!(NTFSGet16(record + 22) & NTFS_RECORD_IN_USE) && !volume)
                continue;
            if (NTFSDecodeRecord(record, FILE_RECORD_BYTES, "FILE") != NTFS_RECORD_OK ||
                !FileBounds(record, &first, &used))
                return 0;
            for (pos = first; (size = AttributeSize(record + pos, used - pos)) != 0; pos += size) {
                const uint8_t *attr = record + pos, *value;
                unsigned bytes, type = NTFSGet32(attr);

                if (type != ATTRIBUTE_NAME && !(volume && type == ATTRIBUTE_VOLUME_INFO))
                    continue;
                value = ResidentValue(attr, size, &bytes);
                if (!value)
                    return 0;
                if (type == ATTRIBUTE_NAME) {
                    if (bytes < 66 || bytes < 66u + 2u * value[64])
                        return 0;
                    if (HibernationFile(value, bytes)) {
                        fputs("Recovery is unavailable for images containing hiberfil.sys\n", stderr);
                        return 0;
                    }
                }
                if (type == ATTRIBUTE_VOLUME_INFO) {
                    if (bytes < 12 || value[8] != 3 || value[9] != 1 ||
                        (NTFSGet16(value + 10) & ~NTFS_FLAG_ALLOWED))
                        return 0;
                    version = 1;
                }
            }
            if (used - pos < 4 || NTFSGet32(record + pos) != UINT32_MAX)
                return 0;
        }
        at += part;
    }
    return version;
}

int NTFSLogImageCanRecover(const struct NTFSLogImage *image)
{
    uint64_t sectors;
    uint8_t boot[BOOT_SECTOR_BYTES], backup[BOOT_SECTOR_BYTES];
    int64_t bytes;

    if (!image->mirror || image->mirror >= image->geometry.clusters ||
        image->geometry.index_bytes != 4096 || !ReadAt(image->file, 0, boot, sizeof(boot)))
        return 0;
#ifdef __AROS__
    if (fseeko64(image->file, 0, SEEK_END) != 0 || (bytes = ftello64(image->file)) < 0)
#else
    if (fseeko(image->file, 0, SEEK_END) != 0 || (bytes = ftello(image->file)) < 0)
#endif
        return 0;
    sectors = NTFSGet64(boot + 40);
    /* A native volume image ends with its backup boot sector and has no
     * AROS journal tail. Recovery never clears the AROS journal. */
    return (uint64_t)bytes / BOOT_SECTOR_BYTES == sectors + 1 &&
        !(bytes % BOOT_SECTOR_BYTES) && ReadAt(image->file, sectors * BOOT_SECTOR_BYTES, backup, sizeof(backup)) &&
        !memcmp(boot, backup, sizeof(boot));
}

int NTFSLogImageFinishRecovery(const struct NTFSLogImage *image)
{
    uint8_t *buffer = malloc(CHECK_BUFFER_BYTES);
    uint64_t cluster_bytes = image->geometry.cluster_bytes;
    uint64_t mirror = image->mirror * cluster_bytes;
    struct DataStream *mirror_stream = malloc(sizeof(*mirror_stream));
    unsigned i;
    int ok = 0;

    if (!buffer || !mirror_stream || !CheckRecoveredRecords(image, buffer) ||
        !ReadStream(image, &image->mft, FILE_RECORD_BYTES, buffer, FILE_RECORD_BYTES) ||
        !FindData(buffer, image, mirror_stream) ||
        !StreamPlacement(image, mirror_stream, 0, mirror, 4 * FILE_RECORD_BYTES) ||
        OverlapsStream(image, &image->mft, mirror, 4 * FILE_RECORD_BYTES) ||
        OverlapsStream(image, &image->log, mirror, 4 * FILE_RECORD_BYTES) ||
        !ReadStream(image, &image->mft, 0, buffer, 4 * FILE_RECORD_BYTES) ||
        !NTFSLogImageWrite(image, mirror, buffer, 4 * FILE_RECORD_BYTES))
        goto done;

    memset(buffer, 0xff, CHECK_BUFFER_BYTES);
    for (i = 0; i < image->log.count; ++i) {
        uint64_t at = image->log.runs[i].lcn * cluster_bytes;
        uint64_t left = image->log.runs[i].clusters * cluster_bytes;

        if (OverlapsStream(image, &image->mft, at, left))
            goto done;
        while (left) {
            unsigned part = left < CHECK_BUFFER_BYTES ? left : CHECK_BUFFER_BYTES;

            if (!NTFSLogImageWrite(image, at, buffer, part))
                goto done;
            at += part;
            left -= part;
        }
    }
    ok = fflush(image->file) == 0;
done:
    free(mirror_stream);
    free(buffer);
    return ok;
}
