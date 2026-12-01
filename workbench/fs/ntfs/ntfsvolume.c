/*
 * Copyright (C) 2026, The AROS Development Team. All rights reserved.
 * Distributed under the same terms as AROS itself.
 */

#include <string.h>

#include "volume_image.h"

int main(int argc, char **argv)
{
    FILE *image;
    int ok;

    if (argc != 3 || strcmp(argv[1], "check") != 0) {
        fputs("Usage: NTFSVolume check IMAGE\n", stderr);
        return 20;
    }
    image = fopen(argv[2], "rb");
    if (!image) {
        perror(argv[2]);
        return 20;
    }
    ok = CheckVolumeImage(image);
    if (fclose(image) != 0) {
        perror(argv[2]);
        return 20;
    }
    return ok ? 0 : 20;
}
