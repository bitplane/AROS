/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */
#ifndef NTFS_LOG_H
#define NTFS_LOG_H

#include <stdint.h>

#define NTFS_LOG_SECTOR_BYTES 512u

/* Offsets refer to the unnamed $DATA stream of $LogFile. */
struct NTFSLogSource {
    void *context;
    uint64_t size;
    int (*read)(void *, uint64_t, void *, uint32_t);
};

enum NTFSLogState {
    NTFS_LOG_UNKNOWN,
    NTFS_LOG_CLEAN,
    NTFS_LOG_PENDING
};

uint32_t NTFSLogScratchBytes(const uint8_t *);
enum NTFSLogState NTFSInspectLog(const struct NTFSLogSource *, const uint8_t *, void *, uint32_t);

#endif
