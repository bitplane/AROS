/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */
#ifndef NTFS_LOG_IMAGE_H
#define NTFS_LOG_IMAGE_H

#include <stdio.h>

#include "ntfs_log.h"

struct NTFSLogImage;
struct NTFSLogGeometry {
    uint64_t clusters;
    uint32_t cluster_bytes;
    uint32_t index_bytes;
};

struct NTFSLogImage *NTFSOpenLogImage(FILE *);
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

int NTFSRecoverLogImage(FILE *);

#endif
