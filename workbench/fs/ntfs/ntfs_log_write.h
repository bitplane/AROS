/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */
#ifndef NTFS_LOG_WRITE_H
#define NTFS_LOG_WRITE_H

#include "ntfs_log_image.h"

/* Native commit/repair validates log pages without building a replay overlay. */
#define NTFS_NATIVE_LOG_BYTES (64u * 1024 * 1024)
#define NTFS_WRITE_LOG_PAGE 4096u
#define NTFS_WRITE_LOG_HOME (4u * NTFS_WRITE_LOG_PAGE)
#define NTFS_STAGE_MAX_WRITES 256u
#define NTFS_NATIVE_FILE_BYTES 1024u
#define NTFS_RESIZE_RECORDS 2u

struct NTFSStagedWrite {
    uint64_t record;
    unsigned offset, bytes;
    uint8_t data[1024];
};

struct NTFSResidentWrite {
    uint64_t reference, vcn, lcn;
    uint16_t sector_in_cluster, sectors_per_cluster, value_offset, bytes;
    const uint8_t *before_record, *after, *after_record;
};

struct NTFSResidentResize {
    struct NTFSResidentWrite changes[NTFS_RESIZE_RECORDS];
    uint8_t before[NTFS_RESIZE_RECORDS][NTFS_NATIVE_FILE_BYTES];
    uint8_t after[NTFS_RESIZE_RECORDS][NTFS_NATIVE_FILE_BYTES];
};

struct NTFSNativeIO {
    struct NTFSImageIO image;
    int (*read_log)(void *, uint64_t, void *, uint32_t);
};

struct NTFSLogImage *NTFSOpenNativeLogImage(const struct NTFSNativeIO *);
int NTFSCommitResidentResize(const struct NTFSNativeIO *, uint64_t, uint16_t,
                              unsigned, unsigned, const uint8_t *, uint8_t *);
int NTFSLogImageLoadResize(const struct NTFSLogImage *, struct NTFSResidentResize *, uint64_t);
int NTFSLogImagePlanResize(const struct NTFSLogImage *, struct NTFSResidentResize *, unsigned);
int NTFSCommitResidentWrite(const struct NTFSNativeIO *, uint64_t, uint16_t,
                             unsigned, const uint8_t *, unsigned, uint8_t *);
int NTFSStageResidentWrites(const struct NTFSImageIO *, const struct NTFSStagedWrite *, unsigned);
enum NTFSResidentRecovery {
    NTFS_RESIDENT_RECOVERY_NONE,
    NTFS_RESIDENT_RECOVERY_COMPLETE,
    NTFS_RESIDENT_RECOVERY_IO_ERROR
};
enum NTFSResidentRecovery NTFSRecoverResidentWrite(const struct NTFSNativeIO *);
int NTFSLogImageDescribeResident(const struct NTFSLogImage *, struct NTFSResidentWrite *,
                                 const uint8_t *, uint64_t);
int NTFSLogImageResidentWrite(const struct NTFSLogImage *, struct NTFSResidentWrite *,
                             uint8_t *, uint64_t, unsigned, const uint8_t *, unsigned);
int NTFSLogImageWriteLSN(const struct NTFSLogImage *, uint64_t *);
int NTFSLogImageWriteLog(const struct NTFSLogImage *, const uint8_t *, uint8_t *, unsigned, const uint8_t *, int);
int NTFSLogImageNativePlacement(const struct NTFSLogImage *);
int NTFSLogImageWriteLogSectors(const struct NTFSLogImage *, uint64_t, const uint8_t *, unsigned);
int NTFSLogImagePublishRestart(const struct NTFSLogImage *, unsigned, const uint8_t *);
int NTFSLogImagePublishRestarts(const struct NTFSLogImage *, const uint8_t *);
int NTFSLogImageFlush(const struct NTFSLogImage *);

#endif
