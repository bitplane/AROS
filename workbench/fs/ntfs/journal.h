/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */

#ifndef NTFS_JOURNAL_H
#define NTFS_JOURNAL_H

#include "ntfs_journal_disk.h"
#define NTFS_JOURNAL_BYTES (NTFS_JOURNAL_SECTORS << SECTORSIZE_SHIFT)

struct JournalImages {
    UBYTE *before;
    UBYTE *after;
    UQUAD sector;
    ULONG kind;
};

struct JournalReplay {
    APTR pin[NTFS_JOURNAL_SLOTS];
    UBYTE *image[NTFS_JOURNAL_SLOTS];
    UQUAD sector[NTFS_JOURNAL_SLOTS];
    ULONG mask;
};

BOOL JournalPageFits(const struct FSData *, ULONG kind, UQUAD sector);
LONG StartJournal(struct FSData *, UQUAD partition_sectors, UQUAD serial,
                  struct JournalReplay *);
LONG ReplayJournal(struct FSData *, const struct JournalReplay *);
void ReleaseJournalReplay(struct FSData *, struct JournalReplay *);
LONG CommitJournal(struct FSData *, const struct JournalImages *, ULONG mask);

#endif
