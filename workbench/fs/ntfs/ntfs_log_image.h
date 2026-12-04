/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */
#ifndef NTFS_LOG_IMAGE_H
#define NTFS_LOG_IMAGE_H

#include "ntfs_log.h"

struct NTFSImageIO {
    struct NTFSLogSource volume;
    int (*write)(void *, uint64_t, const void *, uint32_t);
};

struct NTFSLogImage;
struct NTFSLogReplay;
struct NTFSLogGeometry {
    uint64_t clusters;
    uint32_t cluster_bytes;
    uint32_t index_bytes;
};

struct NTFSLogImage *NTFSOpenLogImage(const struct NTFSImageIO *);
void NTFSCloseLogImage(struct NTFSLogImage *);
const struct NTFSLogSource *NTFSLogImageSource(const struct NTFSLogImage *);

const struct NTFSLogGeometry *NTFSLogImageGeometry(const struct NTFSLogImage *);
int NTFSLogImageRead(const struct NTFSLogImage *, uint64_t, void *, uint32_t);
int NTFSLogImageWrite(const struct NTFSLogImage *, uint64_t, const void *, uint32_t);
int NTFSLogImageTarget(const struct NTFSLogImage *, uint64_t, uint32_t, uint64_t, uint64_t, unsigned);
int NTFSLogImageRange(const struct NTFSLogImage *, uint64_t, unsigned);
int NTFSLogImageSameStream(const struct NTFSLogImage *, const struct NTFSLogImage *);
int NTFSLogImageCanRecover(const struct NTFSLogImage *);
int NTFSLogImageFinishRecovery(const struct NTFSLogImage *);

/* Returns -1 for hibernation, 0 for invalid metadata, 1 for supported data. */
int NTFSLogImageCheckRecovery(const struct NTFSLogImage *);
struct NTFSLogReplay *NTFSPrepareLogRecovery(const struct NTFSImageIO *, unsigned, int *hibernated);
void NTFSFreeLogRecovery(struct NTFSLogReplay *);
void NTFSOverlayLogRecovery(const struct NTFSLogReplay *, uint64_t, void *, uint32_t);
int NTFSRecoverLogImage(const struct NTFSImageIO *, uint64_t applied[2], int *hibernated);

#endif
