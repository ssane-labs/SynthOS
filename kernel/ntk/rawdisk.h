#ifndef NTK_RAWDISK_H
#define NTK_RAWDISK_H

#include <synth/types.h>

struct blockdev;

/* a disk or volume a Windows program opened as \\.\PhysicalDriveN or \\.\C: */
struct rawdisk {
    struct blockdev *dev;
    int number;  /* the N of PhysicalDriveN it is on */
    bool volume; /* opened as a drive letter */
};

bool rawdisk_find(const char *name, struct rawdisk *out);
int rawdisk_read(struct rawdisk *r, uint64_t *pos, void *buf, uint32_t len, uint32_t *done);
int rawdisk_ioctl(struct rawdisk *r, uint32_t code, const void *in, uint32_t in_len, void *out,
                  uint32_t out_len, uint32_t *done);

#endif
