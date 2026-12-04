/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */
#ifndef NTFS_LOG_WRITE_H
#define NTFS_LOG_WRITE_H

#include "ntfs_log_image.h"

#define NTFS_WRITE_LOG_PAGE 4096u
#define NTFS_WRITE_LOG_HOME (4u * NTFS_WRITE_LOG_PAGE)
#define NTFS_STAGE_MAX_WRITES 256u

struct NTFSStagedWrite {
    uint64_t record;
    unsigned offset, bytes;
    uint8_t data[1024];
};

struct NTFSResidentWrite {
    uint64_t reference, vcn, lcn;
    uint16_t sector_in_cluster, sectors_per_cluster, attr_offset, value_offset, bytes;
    const uint8_t *before, *after;
};

int NTFSStageResidentWrites(const struct NTFSImageIO *, const struct NTFSStagedWrite *, unsigned);
int NTFSLogImageResidentWrite(const struct NTFSLogImage *, struct NTFSResidentWrite *,
                             uint8_t *, uint64_t, unsigned, const uint8_t *, unsigned);
int NTFSLogImageWriteLSN(const struct NTFSLogImage *, uint64_t *);
int NTFSLogImageWriteLog(const struct NTFSLogImage *, const uint8_t *, uint8_t *, unsigned, const uint8_t *, int);

#endif
