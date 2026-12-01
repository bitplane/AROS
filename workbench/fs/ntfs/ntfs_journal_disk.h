/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */
#ifndef NTFS_JOURNAL_DISK_H
#define NTFS_JOURNAL_DISK_H

#include <stdint.h>

#define NTFS_JOURNAL_UNITS 5
#define NTFS_JOURNAL_SECTORS 8
#define NTFS_JOURNAL_OWNER "AROSNTF3"
#define NTFS_JOURNAL_HEADER_BYTES 52
#define NTFS_JOURNAL_SERIAL_OFFSET 8
#define NTFS_JOURNAL_PARTITION_OFFSET 16
#define NTFS_JOURNAL_SECTORS_OFFSET 24
#define NTFS_JOURNAL_HOME_OFFSET 32
#define NTFS_JOURNAL_BEFORE_CRC_OFFSET 40
#define NTFS_JOURNAL_AFTER_CRC_OFFSET 44
#define NTFS_JOURNAL_HEADER_CRC_OFFSET 48

enum JournalUnit {
    JOURNAL_OWNER_UNIT,
    JOURNAL_BEFORE_UNIT,
    JOURNAL_AFTER_UNIT,
    JOURNAL_DESCRIPTOR_UNIT,
    JOURNAL_TOKEN_UNIT
};

static inline uint32_t NTFSJournalCRC(const void *data, uint32_t length)
{
    const uint8_t *bytes = data;
    uint32_t crc = UINT32_MAX;
    unsigned bit;

    while (length--) {
        crc ^= *bytes++;
        for (bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return ~crc;
}

#endif
