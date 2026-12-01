/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */

#ifndef NTFS_JOURNAL_H
#define NTFS_JOURNAL_H

#define NTFS_JOURNAL_UNITS 5
#define NTFS_JOURNAL_SECTORS 8
#define NTFS_JOURNAL_BYTES (NTFS_JOURNAL_SECTORS << SECTORSIZE_SHIFT)

LONG StartTimestampJournal(struct FSData *, UQUAD partition_sectors, UQUAD serial,
                           APTR *pin, UBYTE **image);
LONG ReplayTimestampJournal(struct FSData *, UBYTE *image);
LONG CommitTimestampJournal(struct FSData *, UBYTE *before, UBYTE *after);

#endif
