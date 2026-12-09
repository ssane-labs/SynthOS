#include <synth/block.h>
#include <synth/error.h>
#include <synth/heap.h>
#include <synth/parttab.h>
#include <synth/string.h>

/* Resizing a partition: the file system first (FAT32 or SynthOS), then its entry in the GPT or MBR. A file
   system grows as far as its tables reach (the FAT, the SynthOS block bitmap) and shrinks when its tail is
   free; nothing is moved, so a full tail says so instead. The partition must not be in use. 64-bit kernel
   only. */

#ifdef __x86_64__

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* FAT32: the total sector count changes; clusters past the new end must be free, and the FAT must have
   entries for every cluster of the new size */
static int fat32_resize(struct blockdev *d, uint32_t base, uint32_t count, uint32_t *max)
{
    uint8_t bs[BLOCK_SIZE];
    int err = block_read(d, base, 1, bs);
    if (err)
        return err;
    uint32_t spc = bs[13], reserved = rd16(bs + 14), fats = bs[16], fat_size = rd32(bs + 36);
    if (rd16(bs + 11) != BLOCK_SIZE || !spc || !fats || rd16(bs + 22) || !fat_size)
        return E_INVAL;
    uint32_t data = reserved + fats * fat_size, old_total = rd32(bs + 32);
    uint32_t old_clusters = (old_total - data) / spc, entries = fat_size * (BLOCK_SIZE / 4);
    *max = data + (entries - 2) * spc;
    if (count <= data + 65525u * spc)
        return E_RANGE; /* it would no longer be FAT32 */
    uint32_t clusters = (count - data) / spc;
    if (clusters + 2 > entries)
        return E_NOSPC;
    if (clusters < old_clusters) {
        uint8_t sec[BLOCK_SIZE];
        for (uint32_t c = clusters + 2; c < old_clusters + 2; c++) {
            if (c == clusters + 2 || c % (BLOCK_SIZE / 4) == 0)
                if ((err = block_read(d, base + reserved + c / (BLOCK_SIZE / 4), 1, sec)) != 0)
                    return err;
            if (rd32(sec + c % (BLOCK_SIZE / 4) * 4) & 0x0fffffffu)
                return E_BUSY;
        }
    }
    wr32(bs + 32, count);
    if ((err = block_write(d, base, 1, bs)) != 0)
        return err;
    uint32_t backup = rd16(bs + 50), info = rd16(bs + 48);
    if (backup && backup < reserved)
        block_write(d, base + backup, 1, bs);
    if (info && info < reserved && !block_read(d, base + info, 1, bs) && rd32(bs) == 0x41615252u) {
        wr32(bs + 488, 0xffffffffu); /* free count and next free unknown: worked out again on mount */
        wr32(bs + 492, 0xffffffffu);
        block_write(d, base + info, 1, bs);
    }
    return 0;
}

/* SynthOS: the bitmap marks blocks past the end as used; it has room for a few thousand blocks more than it
 * holds */
static int sfs_resize(struct blockdev *d, uint32_t base, uint32_t count, uint32_t *max)
{
    uint8_t sb[BLOCK_SIZE];
    int err = block_read(d, base, 1, sb);
    if (err)
        return err;
    uint32_t blocks = rd32(sb + 12), bitmap = rd32(sb + 20), bitmap_blocks = rd32(sb + 24),
             data = rd32(sb + 36);
    *max = bitmap_blocks * BLOCK_SIZE * 8;
    if (count > *max)
        return E_NOSPC;
    if (count < data + 64)
        return E_RANGE;
    uint32_t lo = MIN(blocks, count), hi = MAX(blocks, count);
    uint8_t sec[BLOCK_SIZE];
    for (int pass = 0; pass < 2; pass++) /* check the whole tail first, then change it */
        for (uint32_t b = lo; b < hi;) {
            uint32_t at = b / (BLOCK_SIZE * 8);
            if ((err = block_read(d, base + bitmap + at, 1, sec)) != 0)
                return err;
            for (; b < hi && b / (BLOCK_SIZE * 8) == at; b++) {
                uint8_t *byte = &sec[b % (BLOCK_SIZE * 8) / 8], bit = (uint8_t)(1u << (b % 8));
                if (count < blocks && !pass && (*byte & bit))
                    return E_BUSY;
                if (pass)
                    *byte = count < blocks ? (uint8_t)(*byte | bit) : (uint8_t)(*byte & ~bit);
            }
            if (pass && (err = block_write(d, base + bitmap + at, 1, sec)) != 0)
                return err;
            if (!pass && count > blocks)
                break;
        }
    wr32(sb + 12, count);
    return block_write(d, base, 1, sb);
}

/* the partition's entry: its end moves, nothing else */
static int table_resize(struct disk_map *map, const struct part *p, uint32_t count)
{
    struct blockdev *d = map->dev;
    static uint8_t sec[BLOCK_SIZE];
    int err;
    if (map->scheme == SCHEME_MBR) {
        if ((err = block_read(d, 0, 1, sec)) != 0)
            return err;
        wr32(sec + 446 + p->slot * 16 + 12, count);
        return block_write(d, 0, 1, sec);
    }
    if (map->scheme != SCHEME_GPT)
        return E_INVAL;
    return gpt_set_end(d, p->slot, (uint64_t)p->start + count - 1);
}

int disk_map_resize(struct disk_map *map, int index, uint32_t count, uint32_t *max, char *why, size_t cap)
{
    if (index < 0 || index >= map->count || map->parts[index].kind == PART_FREE || map->read_only)
        return E_INVAL;
    const struct part *p = &map->parts[index];
    count = count / PART_ALIGN * PART_ALIGN;
    /* room up to the next partition (or the end of the table) */
    uint32_t room = p->count;
    if (index + 1 < map->count && map->parts[index + 1].kind == PART_FREE)
        room += map->parts[index + 1].count;
    *max = room;
    if (!count || count > room) {
        str_copy(why, "there is no free space after the partition for that size", cap);
        return E_NOSPC;
    }
    uint32_t fs_max = 0;
    uint8_t first[BLOCK_SIZE];
    int err = block_read(map->dev, p->start, 1, first);
    if (err)
        return err;
    if (!memcmp(first, "SYNTHFS1", 8))
        err = sfs_resize(map->dev, p->start, count, &fs_max);
    else if (!strcmp(p->fs, "FAT32"))
        err = fat32_resize(map->dev, p->start, count, &fs_max);
    else if (p->fs[0] || count < p->count) /* an unknown file system could lose its end: only room is added */
        err = E_NOSYS;
    if (fs_max)
        *max = MIN(*max, fs_max);
    if (err == E_BUSY)
        str_copy(why, "files lie in the part that would be cut off", cap);
    else if (err == E_NOSPC)
        str_copy(why, "the file system's tables do not reach that far", cap);
    else if (err == E_NOSYS)
        str_copy(why, "only FAT32 and SynthOS volumes can be made smaller or resized", cap);
    else if (err == E_RANGE)
        str_copy(why, "that is too small for the file system", cap);
    if (err)
        return err;
    if ((err = table_resize(map, p, count)) != 0)
        return err;
    for (struct blockdev *b = block_list(); b; b = b->next) /* the partition's device takes the new size */
        if (b->parent == map->dev && b->offset == p->start)
            b->sectors = count;
    return disk_map_read(map->dev, map);
}

#endif
