#ifndef SYNTH_BLOCK_H
#define SYNTH_BLOCK_H

#include <synth/types.h>

#define BLOCK_SIZE 512

struct blockdev {
    char name[16];
    char model[41];
    uint32_t sectors;
    uint32_t offset;
    struct blockdev *parent;
    int (*read)(struct blockdev *dev, uint32_t lba, uint32_t count, void *buf);
    int (*write)(struct blockdev *dev, uint32_t lba, uint32_t count, const void *buf);
    void *priv;
    struct blockdev *next;
    bool manual; /* mounted by its owner, not by automount (the vault) */
};

void block_register(struct blockdev *dev);
struct blockdev *block_add_partition(struct blockdev *parent, const char *name, uint32_t offset, uint32_t sectors);
struct blockdev *block_find(const char *name);
struct blockdev *block_list(void);
int block_read(struct blockdev *dev, uint32_t lba, uint32_t count, void *buf);
int block_write(struct blockdev *dev, uint32_t lba, uint32_t count, const void *buf);

void block_unregister(struct blockdev *dev);
void block_set_listener(void (*listener)(struct blockdev *dev, bool added));

int sfs_format(struct blockdev *dev);
bool fat_detect(struct blockdev *dev);
#ifdef __x86_64__
bool exfat_detect(struct blockdev *dev); /* read-only exFAT and NTFS (kernel/fs/foreign.c) */
bool ntfs_detect(struct blockdev *dev);
/* an encrypted volume (kernel/fs/crypt.c) */
bool crypt_detect(struct blockdev *dev);
/* the encrypted folder /home/Vault: -1 there is none, 0 locked, 1 unlocked */
int vault_state(void);
int vault_open(const char *password); /* E_PERM: wrong password */
int vault_close(void);                /* E_BUSY: a file in it is open */
/* makes and unlocks a vault of mb megabytes; recovery gets the recovery key to show (47 characters) */
int vault_make(uint32_t mb, const char *password, char recovery[48]);
#endif
void automount_init(void);
bool sfs_detect(struct blockdev *dev);

#endif
