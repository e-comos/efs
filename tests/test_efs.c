#include "../include/efs/efs.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#define DISK_BLOCKS 96u
#define TINY_BLOCKS 18u
#define INODE_COUNT 32u

typedef struct {
    uint32_t blocks;
    uint8_t bytes[DISK_BLOCKS][EFS_SECTOR_SIZE];
    int fail_read;
    int fail_write;
} mock_disk_t;

static int mock_read(void *context, uint32_t block, uint8_t data[EFS_SECTOR_SIZE])
{
    mock_disk_t *disk = (mock_disk_t *)context;
    if (disk->fail_read || block >= disk->blocks) return -1;
    memcpy(data, disk->bytes[block], EFS_SECTOR_SIZE);
    return 0;
}

static int mock_write(void *context, uint32_t block,
                      const uint8_t data[EFS_SECTOR_SIZE])
{
    mock_disk_t *disk = (mock_disk_t *)context;
    if (disk->fail_write || block >= disk->blocks) return -1;
    memcpy(disk->bytes[block], data, EFS_SECTOR_SIZE);
    return 0;
}

static efs_block_device_t device_for(mock_disk_t *disk)
{
    efs_block_device_t device = {
        .context = disk,
        .block_count = disk->blocks,
        .read = mock_read,
        .write = mock_write
    };
    return device;
}

int ata_read_sector(uint32_t lba, uint8_t *buffer)
{
    (void)lba;
    (void)buffer;
    return -1;
}

int ata_write_sector(uint32_t lba, const uint8_t *buffer)
{
    (void)lba;
    (void)buffer;
    return -1;
}

static void setup(mock_disk_t *disk, efs_t *fs, uint32_t blocks)
{
    memset(disk, 0, sizeof(*disk));
    disk->blocks = blocks;
    efs_block_device_t device = device_for(disk);
    assert(efs_format(&device, INODE_COUNT) == EFS_OK);
    assert(efs_mount_device(fs, &device) == EFS_OK);
}

static void test_format_mount_and_corruption(void)
{
    static mock_disk_t disk;
    efs_t fs;
    memset(&disk, 0, sizeof(disk));
    disk.blocks = DISK_BLOCKS;
    efs_block_device_t device = device_for(&disk);
    assert(efs_format(&device, INODE_COUNT) == EFS_OK);
    assert(efs_mount_device(&fs, &device) == EFS_OK);
    efs_handle_t root;
    assert(efs_open_path(&fs, "/", 1, &root) == EFS_OK && root == 0u);
    assert(efs_format(&device, 1u) == EFS_ERR_INVALID);
    disk.bytes[0][0] ^= 0x20u;
    assert(efs_mount_device(&fs, &device) == EFS_ERR_CORRUPT);
    disk.bytes[0][0] ^= 0x20u;
    disk.fail_read = 1;
    assert(efs_mount_device(&fs, &device) == EFS_ERR_IO);
    disk.fail_read = 0;
}

static void test_nested_io_attrs_and_namespace(void)
{
    static mock_disk_t disk;
    efs_t fs, remounted;
    efs_handle_t dir, file, found;
    efs_stat_t info;
    efs_dirent_t entries[4];
    uint32_t count;
    char buffer[32];
    setup(&disk, &fs, DISK_BLOCKS);

    assert(efs_mkdir(&fs, "/alpha", 0x12000000u, &dir) == EFS_OK);
    assert(efs_mkdir(&fs, "/alpha/beta", 0x00110000u, 0) == EFS_OK);
    assert(efs_create(&fs, "/alpha/beta/data", EFS_TYPE_FILE,
                      0xABCD0000u, &file) == EFS_OK);
    assert(efs_open_path(&fs, "/alpha//beta/./data", 1, &found) == EFS_OK);
    assert(found == file);
    assert(efs_open_path(&fs, "/alpha/beta/../beta/data", 1, &found) ==
           EFS_OK && found == file);

    assert(efs_write_at(&fs, file, "world", 5u, 7u) == 5);
    memset(buffer, 0xCC, sizeof(buffer));
    assert(efs_read_at(&fs, file, buffer, sizeof(buffer), 0u) == 12);
    assert(memcmp(buffer, "\0\0\0\0\0\0\0world", 12u) == 0);
    assert(efs_write_at(&fs, file, "XY", 2u, 8u) == 2);
    assert(efs_read_at(&fs, file, buffer, 4u, 7u) == 4);
    assert(memcmp(buffer, "wXYl", 4u) == 0);
    assert(efs_truncate(&fs, file, 3u) == EFS_OK);
    assert(efs_truncate(&fs, file, 8u) == EFS_OK);
    memset(buffer, 0xCC, sizeof(buffer));
    assert(efs_read_at(&fs, file, buffer, sizeof(buffer), 0u) == 8);
    for (uint32_t i = 0u; i < 8u; ++i) assert(buffer[i] == 0u);

    assert(efs_set_attr(&fs, file, 0xA5C37F00u) == EFS_OK);
    assert(efs_stat(&fs, "/alpha/beta/data", 1, &info) == EFS_OK);
    assert(info.attr == ((0xA5C37F00u & ~EFS_ATTR_TYPE_MASK) |
                         EFS_ATTR_TYPE_FILE));
    assert(info.size == 8u && info.type == EFS_TYPE_FILE);

    assert(efs_list(&fs, "/alpha/beta", entries, 4u, &count) == EFS_OK);
    assert(count == 1u && entries[0].inode == file);
    assert(strcmp(entries[0].name, "data") == 0);
    assert(efs_rename(&fs, "/alpha/beta/data", "/alpha/beta/data2") ==
           EFS_OK);
    assert(efs_rename(&fs, "/alpha/beta/data2", "/alpha/data2") == EFS_OK);
    assert(efs_open_path(&fs, "/alpha/data2", 1, &found) == EFS_OK);
    assert(found == file);
    assert(efs_open_path(&fs, "/alpha/beta/data", 1, &found) ==
           EFS_ERR_NOT_FOUND);
    assert(efs_rmdir(&fs, "/alpha/beta") == EFS_OK);
    assert(efs_unlink(&fs, "/alpha/data2") == EFS_OK);
    assert(efs_rmdir(&fs, "/alpha") == EFS_OK);
    assert(efs_rmdir(&fs, "/") == EFS_ERR_INVALID);
    assert(efs_create(&fs, "/device", EFS_TYPE_DEVICE, 0xCAFEBE00u,
                      &file) == EFS_OK);
    assert(efs_stat(&fs, "/device", 1, &info) == EFS_OK);
    assert((info.attr & EFS_ATTR_TYPE_MASK) == EFS_ATTR_TYPE_DEVICE);

    efs_block_device_t device = device_for(&disk);
    assert(efs_mount_device(&remounted, &device) == EFS_OK);
    assert(efs_create(&remounted, "/persist", EFS_TYPE_FILE,
                      0x12345670u, &file) == EFS_OK);
    assert(efs_set_attr(&remounted, file, 0xD23456F0u) == EFS_OK);
    assert(efs_mount_device(&fs, &device) == EFS_OK);
    assert(efs_stat(&fs, "/persist", 1, &info) == EFS_OK);
    assert(info.attr == ((0xD23456F0u & ~EFS_ATTR_TYPE_MASK) |
                         EFS_ATTR_TYPE_FILE));
}

static void test_links(void)
{
    static mock_disk_t disk;
    efs_t fs;
    efs_handle_t file;
    char target[EFS_MAX_PATH];
    setup(&disk, &fs, DISK_BLOCKS);
    assert(efs_create(&fs, "/real", EFS_TYPE_FILE, 0u, &file) == EFS_OK);
    assert(efs_write_at(&fs, file, "ok", 2u, 0u) == 2);
    assert(efs_symlink(&fs, "relative", "/bad", 0) == EFS_ERR_INVALID);
    assert(efs_symlink(&fs, "/real", "/link", 0) == EFS_OK);
    assert(efs_open_path(&fs, "/link", 1, &file) == EFS_OK);
    assert(efs_stat(&fs, "/link", 0, (efs_stat_t *)&(efs_stat_t){0}) ==
           EFS_OK);
    assert(efs_readlink(&fs, "/link", target, 4u) == EFS_ERR_RANGE);
    assert(efs_readlink(&fs, "/link", target, sizeof(target)) == 5);
    assert(strcmp(target, "/real") == 0);
    assert(efs_readlink(&fs, "/real", target, sizeof(target)) ==
           EFS_ERR_NOT_LINK);
    assert(efs_unlink(&fs, "/link") == EFS_OK);
    assert(efs_open_path(&fs, "/real", 1, &file) == EFS_OK);

    for (uint32_t i = 1u; i <= 5u; ++i) {
        char path[16], to[16];
        path[0] = '/'; path[1] = 'l'; path[2] = (char)('0' + i);
        path[3] = '\0';
        to[0] = '/'; to[1] = 'l'; to[2] = (char)('0' + i + 1u);
        to[3] = '\0';
        if (i == 5u) strcpy(to, "/real");
        assert(efs_symlink(&fs, to, path, 0) == EFS_OK);
    }
    assert(efs_open_path(&fs, "/l1", 1, &file) == EFS_OK);
    assert(efs_symlink(&fs, "/l1", "/x0", 0) == EFS_OK);
    assert(efs_symlink(&fs, "/l2", "/x1", 0) == EFS_OK);
    assert(efs_symlink(&fs, "/l3", "/x2", 0) == EFS_OK);
    assert(efs_symlink(&fs, "/l4", "/x3", 0) == EFS_OK);
    assert(efs_symlink(&fs, "/l5", "/x4", 0) == EFS_OK);
    assert(efs_symlink(&fs, "/real", "/x5", 0) == EFS_OK);
    assert(efs_open_path(&fs, "/x0", 1, &file) == EFS_ERR_LOOP);
}

static void test_space_failure(void)
{
    static mock_disk_t disk;
    efs_t fs;
    efs_handle_t first, second;
    uint8_t payload[EFS_MAX_FILE_SIZE];
    memset(payload, 0x5A, sizeof(payload));
    setup(&disk, &fs, TINY_BLOCKS);
    assert(efs_create(&fs, "/first", EFS_TYPE_FILE, 0u, &first) == EFS_OK);
    assert(efs_create(&fs, "/second", EFS_TYPE_FILE, 0u, &second) == EFS_OK);
    assert(efs_write_at(&fs, first, payload, sizeof(payload), 0u) ==
           (int32_t)sizeof(payload));
    assert(efs_write_at(&fs, second, payload, sizeof(payload), 0u) ==
           EFS_ERR_NO_SPACE);
    efs_stat_t info;
    assert(efs_stat(&fs, "/second", 1, &info) == EFS_OK && info.size == 0u);
    assert(efs_read_at(&fs, first, payload, sizeof(payload), 0u) ==
           (int32_t)sizeof(payload));
    assert(payload[0] == 0x5Au && payload[sizeof(payload) - 1u] == 0x5Au);
}

int main(void)
{
    test_format_mount_and_corruption();
    test_nested_io_attrs_and_namespace();
    test_links();
    test_space_failure();
    return 0;
}
