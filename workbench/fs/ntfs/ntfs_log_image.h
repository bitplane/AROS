/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */
#ifndef NTFS_LOG_IMAGE_H
#define NTFS_LOG_IMAGE_H

#include <stdio.h>

#include "ntfs_log.h"

struct NTFSLogImage;

struct NTFSLogImage *NTFSOpenLogImage(FILE *);
void NTFSCloseLogImage(struct NTFSLogImage *);
const struct NTFSLogSource *NTFSLogImageSource(const struct NTFSLogImage *);

#endif
