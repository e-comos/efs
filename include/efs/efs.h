#ifndef EFS_H
#define EFS_H

#include <stdint.h>

#define EFS_SECTOR_SIZE 512u
#define EFS_MAGIC "EFS2"
#define EFS_VERSION 2u
#define EFS_DIRECT_BLOCKS 10u
#define EFS_MAX_FILE_SIZE (EFS_SECTOR_SIZE * EFS_DIRECT_BLOCKS)
#define EFS_MAX_PATH 256u
#define EFS_MAX_NAME 59u
#define EFS_MAX_INODES 4096u
#define EFS_MAX_SYMLINKS 5u

/* SLFD-facing negative errno results. */
enum {
    EFS_OK = 0,
    EFS_ERR_INVALID = -22,
    EFS_ERR_NOT_FOUND = -2,
    EFS_ERR_IO = -5,
    EFS_ERR_NOT_MOUNTED = -19,
    EFS_ERR_NO_SPACE = -28,
    EFS_ERR_CORRUPT = -117,
    EFS_ERR_TOO_LARGE = -27,
    EFS_ERR_NOT_FILE = -21,
    EFS_ERR_IS_DIR = -21,
    EFS_ERR_NOT_DIR = -20,
    EFS_ERR_NOT_EMPTY = -39,
    EFS_ERR_READ_ONLY = -30,
    EFS_ERR_NAME_TOO_LONG = -36,
    EFS_ERR_LOOP = -40,
    EFS_ERR_EXISTS = -17,
    EFS_ERR_NOT_LINK = -22,
    EFS_ERR_RANGE = -34,
    EFS_ERR_BUSY = -16
};

enum {
    EFS_TYPE_FILE = 1,
    EFS_TYPE_DIRECTORY = 2,
    EFS_TYPE_LINK = 3,
    EFS_TYPE_DEVICE = 4
};

#define EFS_ATTR_TYPE_MASK 0x000000F0u
#define EFS_ATTR_TYPE_FILE 0x00000010u
#define EFS_ATTR_TYPE_DIRECTORY 0x00000020u
#define EFS_ATTR_TYPE_LINK 0x00000030u
#define EFS_ATTR_TYPE_DEVICE 0x00000040u

typedef int (*efs_block_read_fn)(void *context, uint32_t block,
                                 uint8_t data[EFS_SECTOR_SIZE]);
typedef int (*efs_block_write_fn)(void *context, uint32_t block,
                                  const uint8_t data[EFS_SECTOR_SIZE]);

typedef struct {
    void *context;
    uint32_t block_count;
    efs_block_read_fn read;
    efs_block_write_fn write;
} efs_block_device_t;

typedef struct {
    uint8_t magic[4];
    uint32_t version;
    uint32_t total_blocks;
    uint32_t root_inode;
    uint32_t inode_count;
    uint32_t inode_bitmap_block;
    uint32_t inode_bitmap_blocks;
    uint32_t data_bitmap_block;
    uint32_t data_bitmap_blocks;
    uint32_t inode_table_block;
    uint32_t inode_table_blocks;
    uint32_t data_start_block;
    uint8_t reserved[464];
} efs_superblock_t;

typedef struct {
    uint64_t size;
    uint32_t direct_blocks[EFS_DIRECT_BLOCKS];
    uint32_t type;
    uint32_t attr;
    uint32_t parent;
    uint32_t reserved;
} efs_inode_t;

typedef struct {
    uint32_t inode;
    char name[60];
} efs_dirent_t;

typedef uint32_t efs_handle_t;

typedef struct {
    uint32_t inode;
    uint32_t type;
    uint32_t attr;
    uint32_t parent;
    uint64_t size;
} efs_stat_t;

typedef struct {
    efs_block_device_t device;
    efs_superblock_t superblock;
    uint32_t mounted;
} efs_t;

int32_t efs_format(const efs_block_device_t *device, uint32_t inode_count);
int32_t efs_mount_device(efs_t *fs, const efs_block_device_t *device);

int32_t efs_create(efs_t *fs, const char *path, uint32_t type,
                   uint32_t attr, efs_handle_t *handle);
int32_t efs_mkdir(efs_t *fs, const char *path, uint32_t attr,
                  efs_handle_t *handle);
int32_t efs_open_path(efs_t *fs, const char *path, int follow_final_link,
                      efs_handle_t *handle);
int32_t efs_stat(efs_t *fs, const char *path, int follow_final_link,
                 efs_stat_t *info);
int32_t efs_list(efs_t *fs, const char *path, efs_dirent_t *entries,
                 uint32_t capacity, uint32_t *count);
int32_t efs_set_attr(efs_t *fs, efs_handle_t handle, uint32_t attr);
int32_t efs_truncate(efs_t *fs, efs_handle_t handle, uint64_t size);
int32_t efs_read_at(efs_t *fs, efs_handle_t handle, void *buffer,
                    uint32_t size, uint64_t offset);
int32_t efs_write_at(efs_t *fs, efs_handle_t handle, const void *buffer,
                     uint32_t size, uint64_t offset);
int32_t efs_symlink(efs_t *fs, const char *target, const char *linkpath,
                    efs_handle_t *handle);
int32_t efs_readlink(efs_t *fs, const char *path, char *buffer,
                     uint32_t buffer_size);
int32_t efs_unlink(efs_t *fs, const char *path);
int32_t efs_rmdir(efs_t *fs, const char *path);
int32_t efs_rename(efs_t *fs, const char *old_path, const char *new_path);

#endif
