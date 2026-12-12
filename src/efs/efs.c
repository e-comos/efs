#include "efs/efs.h"

#define EFS_BITS_PER_BLOCK (EFS_SECTOR_SIZE * 8u)
#define EFS_INODES_PER_BLOCK (EFS_SECTOR_SIZE / sizeof(efs_inode_t))
#define EFS_DIRENTS_PER_BLOCK (EFS_SECTOR_SIZE / sizeof(efs_dirent_t))
#define EFS_INVALID_INODE 0xFFFFFFFFu

_Static_assert(sizeof(efs_superblock_t) == EFS_SECTOR_SIZE,
               "EFS2 superblock must occupy one block");
_Static_assert(sizeof(efs_inode_t) == 64u, "EFS2 inode layout changed");
_Static_assert(sizeof(efs_dirent_t) == 64u, "EFS2 dirent layout changed");

static void mem_copy(void *dst, const void *src, uint32_t size)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < size; ++i) d[i] = s[i];
}

static void mem_set(void *dst, uint8_t value, uint32_t size)
{
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < size; ++i) d[i] = value;
}

static int mem_equal(const void *a, const void *b, uint32_t size)
{
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (uint32_t i = 0; i < size; ++i)
        if (x[i] != y[i]) return 0;
    return 1;
}

static uint32_t blocks_for(uint32_t count, uint32_t per_block)
{
    return count / per_block + (count % per_block != 0u);
}

static int mounted(const efs_t *fs)
{
    return fs && fs->mounted && fs->device.read && fs->device.write;
}

static int read_block(efs_t *fs, uint32_t block, uint8_t data[EFS_SECTOR_SIZE])
{
    if (block >= fs->superblock.total_blocks ||
        fs->device.read(fs->device.context, block, data) != 0)
        return EFS_ERR_IO;
    return EFS_OK;
}

static int write_block(efs_t *fs, uint32_t block,
                       const uint8_t data[EFS_SECTOR_SIZE])
{
    if (block >= fs->superblock.total_blocks ||
        fs->device.write(fs->device.context, block, data) != 0)
        return EFS_ERR_IO;
    return EFS_OK;
}

static int bit_get(efs_t *fs, uint32_t map, uint32_t bit, int *value)
{
    uint8_t sector[EFS_SECTOR_SIZE];
    uint32_t block = map + bit / EFS_BITS_PER_BLOCK;
    uint32_t in_block = bit % EFS_BITS_PER_BLOCK;
    int result = read_block(fs, block, sector);
    if (result < 0) return result;
    *value = (sector[in_block / 8u] >> (in_block % 8u)) & 1u;
    return EFS_OK;
}

static int bit_set(efs_t *fs, uint32_t map, uint32_t bit, int value)
{
    uint8_t sector[EFS_SECTOR_SIZE];
    uint32_t block = map + bit / EFS_BITS_PER_BLOCK;
    uint32_t in_block = bit % EFS_BITS_PER_BLOCK;
    uint8_t mask = (uint8_t)(1u << (in_block % 8u));
    int result = read_block(fs, block, sector);
    if (result < 0) return result;
    if (value) sector[in_block / 8u] |= mask;
    else sector[in_block / 8u] &= (uint8_t)~mask;
    return write_block(fs, block, sector);
}

static int inode_allocated(efs_t *fs, uint32_t number, int *allocated)
{
    if (number >= fs->superblock.inode_count) return EFS_ERR_CORRUPT;
    return bit_get(fs, fs->superblock.inode_bitmap_block, number, allocated);
}

static int read_inode(efs_t *fs, uint32_t number, efs_inode_t *inode)
{
    uint8_t sector[EFS_SECTOR_SIZE];
    uint32_t block, offset, needed;
    int allocated, result;
    if (!mounted(fs)) return EFS_ERR_NOT_MOUNTED;
    if (!inode || number >= fs->superblock.inode_count)
        return EFS_ERR_INVALID;
    result = inode_allocated(fs, number, &allocated);
    if (result < 0) return result;
    if (!allocated) return EFS_ERR_NOT_FOUND;
    block = fs->superblock.inode_table_block +
            number / EFS_INODES_PER_BLOCK;
    offset = (number % EFS_INODES_PER_BLOCK) * (uint32_t)sizeof(*inode);
    if ((result = read_block(fs, block, sector)) < 0) return result;
    mem_copy(inode, sector + offset, sizeof(*inode));
    if (inode->type < EFS_TYPE_FILE || inode->type > EFS_TYPE_DEVICE ||
        inode->parent >= fs->superblock.inode_count ||
        inode->size > EFS_MAX_FILE_SIZE)
        return EFS_ERR_CORRUPT;
    needed = blocks_for((uint32_t)inode->size, EFS_SECTOR_SIZE);
    if (inode->type == EFS_TYPE_DIRECTORY) {
        if (inode->size % sizeof(efs_dirent_t) != 0u)
            return EFS_ERR_CORRUPT;
        needed = blocks_for((uint32_t)(inode->size / sizeof(efs_dirent_t)),
                            EFS_DIRENTS_PER_BLOCK);
    }
    for (uint32_t i = 0; i < needed; ++i) {
        if (inode->direct_blocks[i] < fs->superblock.data_start_block ||
            inode->direct_blocks[i] >= fs->superblock.total_blocks)
            return EFS_ERR_CORRUPT;
    }
    for (uint32_t i = needed; i < EFS_DIRECT_BLOCKS; ++i) {
        if (inode->direct_blocks[i] != 0u) return EFS_ERR_CORRUPT;
    }
    return EFS_OK;
}

static int write_inode(efs_t *fs, uint32_t number, const efs_inode_t *inode)
{
    uint8_t sector[EFS_SECTOR_SIZE];
    uint32_t block = fs->superblock.inode_table_block +
                     number / EFS_INODES_PER_BLOCK;
    uint32_t offset = (number % EFS_INODES_PER_BLOCK) *
                      (uint32_t)sizeof(*inode);
    int result = read_block(fs, block, sector);
    if (result < 0) return result;
    mem_copy(sector + offset, inode, sizeof(*inode));
    return write_block(fs, block, sector);
}

static int alloc_inode(efs_t *fs, uint32_t *number)
{
    for (uint32_t i = 1u; i < fs->superblock.inode_count; ++i) {
        int used, result = inode_allocated(fs, i, &used);
        if (result < 0) return result;
        if (!used) {
            result = bit_set(fs, fs->superblock.inode_bitmap_block, i, 1);
            if (result < 0) return result;
            *number = i;
            return EFS_OK;
        }
    }
    return EFS_ERR_NO_SPACE;
}

static int free_inode(efs_t *fs, uint32_t number)
{
    return bit_set(fs, fs->superblock.inode_bitmap_block, number, 0);
}

static int alloc_data_block(efs_t *fs, uint32_t *number)
{
    uint8_t sector[EFS_SECTOR_SIZE];
    uint32_t start = fs->superblock.data_start_block;
    uint32_t end = fs->superblock.total_blocks;
    uint32_t first_map = fs->superblock.data_bitmap_block;
    for (uint32_t map_index = 0;
         map_index < fs->superblock.data_bitmap_blocks; ++map_index) {
        uint32_t map_block = first_map + map_index;
        uint32_t first_bit = map_index * EFS_BITS_PER_BLOCK;
        uint32_t limit = end - first_bit;
        if (limit > EFS_BITS_PER_BLOCK) limit = EFS_BITS_PER_BLOCK;
        if (read_block(fs, map_block, sector) < 0) return EFS_ERR_IO;
        for (uint32_t bit = 0; bit < limit; ++bit) {
            uint32_t candidate = first_bit + bit;
            uint8_t mask = (uint8_t)(1u << (bit % 8u));
            if (candidate < start || (sector[bit / 8u] & mask)) continue;
            sector[bit / 8u] |= mask;
            if (write_block(fs, map_block, sector) < 0) return EFS_ERR_IO;
            *number = candidate;
            return EFS_OK;
        }
    }
    return EFS_ERR_NO_SPACE;
}

static int free_data_block(efs_t *fs, uint32_t block)
{
    if (block < fs->superblock.data_start_block ||
        block >= fs->superblock.total_blocks)
        return EFS_ERR_CORRUPT;
    return bit_set(fs, fs->superblock.data_bitmap_block, block, 0);
}

static int free_inode_data(efs_t *fs, efs_inode_t *inode)
{
    uint32_t count;
    if (inode->type == EFS_TYPE_DIRECTORY)
        count = blocks_for((uint32_t)(inode->size / sizeof(efs_dirent_t)),
                           EFS_DIRENTS_PER_BLOCK);
    else
        count = blocks_for((uint32_t)inode->size, EFS_SECTOR_SIZE);
    for (uint32_t i = 0; i < count; ++i) {
        int result = free_data_block(fs, inode->direct_blocks[i]);
        if (result < 0) return result;
        inode->direct_blocks[i] = 0u;
    }
    return EFS_OK;
}

static uint32_t attr_type(uint32_t type)
{
    switch (type) {
    case EFS_TYPE_FILE: return EFS_ATTR_TYPE_FILE;
    case EFS_TYPE_DIRECTORY: return EFS_ATTR_TYPE_DIRECTORY;
    case EFS_TYPE_LINK: return EFS_ATTR_TYPE_LINK;
    default: return EFS_ATTR_TYPE_DEVICE;
    }
}

int32_t efs_format(const efs_block_device_t *device, uint32_t inode_count)
{
    efs_superblock_t sb;
    uint8_t sector[EFS_SECTOR_SIZE];
    uint64_t cursor;
    if (!device || !device->read || !device->write ||
        device->block_count < 16u || inode_count < 2u ||
        inode_count > EFS_MAX_INODES)
        return EFS_ERR_INVALID;
    mem_set(&sb, 0, sizeof(sb));
    mem_copy(sb.magic, EFS_MAGIC, 4u);
    sb.version = EFS_VERSION;
    sb.total_blocks = device->block_count;
    sb.root_inode = 0u;
    sb.inode_count = inode_count;
    sb.inode_bitmap_block = 1u;
    sb.inode_bitmap_blocks = blocks_for(inode_count, EFS_BITS_PER_BLOCK);
    cursor = (uint64_t)sb.inode_bitmap_block + sb.inode_bitmap_blocks;
    sb.data_bitmap_block = (uint32_t)cursor;
    sb.data_bitmap_blocks = blocks_for(device->block_count, EFS_BITS_PER_BLOCK);
    cursor += sb.data_bitmap_blocks;
    sb.inode_table_block = (uint32_t)cursor;
    sb.inode_table_blocks = blocks_for(inode_count, EFS_INODES_PER_BLOCK);
    cursor += sb.inode_table_blocks;
    if (cursor >= device->block_count || cursor > UINT32_MAX)
        return EFS_ERR_NO_SPACE;
    sb.data_start_block = (uint32_t)cursor;

    mem_set(sector, 0, sizeof(sector));
    for (uint32_t block = 0; block < sb.data_start_block; ++block) {
        if (device->write(device->context, block, sector) != 0)
            return EFS_ERR_IO;
    }
    if (device->write(device->context, 0u, (const uint8_t *)&sb) != 0)
        return EFS_ERR_IO;

    for (uint32_t i = 0; i < inode_count; ++i) {
        uint32_t map_block = sb.inode_bitmap_block + i / EFS_BITS_PER_BLOCK;
        uint32_t bit = i % EFS_BITS_PER_BLOCK;
        if (device->read(device->context, map_block, sector) != 0)
            return EFS_ERR_IO;
        if (i == 0u) sector[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
        if (device->write(device->context, map_block, sector) != 0)
            return EFS_ERR_IO;
    }
    for (uint32_t block = 0; block < sb.data_start_block; ++block) {
        uint32_t map_block = sb.data_bitmap_block + block / EFS_BITS_PER_BLOCK;
        uint32_t bit = block % EFS_BITS_PER_BLOCK;
        if (device->read(device->context, map_block, sector) != 0)
            return EFS_ERR_IO;
        sector[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
        if (device->write(device->context, map_block, sector) != 0)
            return EFS_ERR_IO;
    }
    efs_inode_t root;
    mem_set(&root, 0, sizeof(root));
    root.type = EFS_TYPE_DIRECTORY;
    root.attr = EFS_ATTR_TYPE_DIRECTORY;
    root.parent = 0u;
    uint32_t inode_block = sb.inode_table_block;
    if (device->read(device->context, inode_block, sector) != 0)
        return EFS_ERR_IO;
    mem_copy(sector, &root, sizeof(root));
    if (device->write(device->context, inode_block, sector) != 0)
        return EFS_ERR_IO;
    return EFS_OK;
}

int32_t efs_mount_device(efs_t *fs, const efs_block_device_t *device)
{
    efs_superblock_t sb;
    uint8_t sector[EFS_SECTOR_SIZE];
    uint64_t expected_inode_map, expected_data_map, expected_table;
    int allocated, result;
    if (!fs || !device || !device->read || !device->write ||
        device->block_count == 0u)
        return EFS_ERR_INVALID;
    fs->mounted = 0u;
    if (device->read(device->context, 0u, sector) != 0) return EFS_ERR_IO;
    mem_copy(&sb, sector, sizeof(sb));
    expected_inode_map = blocks_for(sb.inode_count, EFS_BITS_PER_BLOCK);
    expected_data_map = blocks_for(sb.total_blocks, EFS_BITS_PER_BLOCK);
    expected_table = blocks_for(sb.inode_count, EFS_INODES_PER_BLOCK);
    if (!mem_equal(sb.magic, EFS_MAGIC, 4u) || sb.version != EFS_VERSION ||
        sb.total_blocks > device->block_count || sb.total_blocks < 16u ||
        sb.inode_count < 2u || sb.inode_count > EFS_MAX_INODES ||
        sb.root_inode != 0u || sb.inode_bitmap_block != 1u ||
        sb.inode_bitmap_blocks != expected_inode_map ||
        sb.data_bitmap_block != sb.inode_bitmap_block +
                                    sb.inode_bitmap_blocks ||
        sb.data_bitmap_blocks != expected_data_map ||
        sb.inode_table_block != sb.data_bitmap_block +
                                    sb.data_bitmap_blocks ||
        sb.inode_table_blocks != expected_table ||
        sb.data_start_block != sb.inode_table_block +
                                   sb.inode_table_blocks ||
        sb.data_start_block >= sb.total_blocks)
        return EFS_ERR_CORRUPT;
    fs->device = *device;
    fs->superblock = sb;
    fs->mounted = 1u;
    result = inode_allocated(fs, sb.root_inode, &allocated);
    if (result < 0 || !allocated) {
        fs->mounted = 0u;
        return result < 0 ? result : EFS_ERR_CORRUPT;
    }
    efs_inode_t root;
    result = read_inode(fs, sb.root_inode, &root);
    if (result < 0 || root.type != EFS_TYPE_DIRECTORY) {
        fs->mounted = 0u;
        return result < 0 ? result : EFS_ERR_CORRUPT;
    }
    return EFS_OK;
}

static int path_copy(const char *path, char out[EFS_MAX_PATH])
{
    uint32_t n = 0u;
    if (!path) return EFS_ERR_INVALID;
    while (n < EFS_MAX_PATH && path[n]) ++n;
    if (n == EFS_MAX_PATH) return EFS_ERR_NAME_TOO_LONG;
    if (n >= 5u && mem_equal(path, "root>", 5u)) {
        for (uint32_t i = 5u; i <= n; ++i) out[i - 5u] = path[i];
        n -= 5u;
    } else {
        for (uint32_t i = 0u; i <= n; ++i) out[i] = path[i];
    }
    if (n == 0u) {
        out[0] = '/';
        out[1] = '\0';
    } else if (out[0] != '/') {
        if (n + 1u >= EFS_MAX_PATH) return EFS_ERR_NAME_TOO_LONG;
        for (uint32_t i = n + 1u; i > 0u; --i) out[i] = out[i - 1u];
        out[0] = '/';
    }
    return EFS_OK;
}

static int dir_get(efs_t *fs, const efs_inode_t *dir, uint32_t index,
                   efs_dirent_t *entry)
{
    uint8_t sector[EFS_SECTOR_SIZE];
    uint32_t block_index = index / EFS_DIRENTS_PER_BLOCK;
    uint32_t slot = index % EFS_DIRENTS_PER_BLOCK;
    int result;
    if (dir->type != EFS_TYPE_DIRECTORY) return EFS_ERR_NOT_DIR;
    if ((uint64_t)(index + 1u) * sizeof(*entry) > dir->size)
        return EFS_ERR_NOT_FOUND;
    result = read_block(fs, dir->direct_blocks[block_index], sector);
    if (result < 0) return result;
    mem_copy(entry, sector + slot * sizeof(*entry), sizeof(*entry));
    if (entry->inode >= fs->superblock.inode_count)
        return EFS_ERR_CORRUPT;
    return EFS_OK;
}

static int dir_put(efs_t *fs, const efs_inode_t *dir, uint32_t index,
                   const efs_dirent_t *entry)
{
    uint8_t sector[EFS_SECTOR_SIZE];
    uint32_t block_index = index / EFS_DIRENTS_PER_BLOCK;
    uint32_t slot = index % EFS_DIRENTS_PER_BLOCK;
    int result = read_block(fs, dir->direct_blocks[block_index], sector);
    if (result < 0) return result;
    mem_copy(sector + slot * sizeof(*entry), entry, sizeof(*entry));
    return write_block(fs, dir->direct_blocks[block_index], sector);
}

static int dir_find(efs_t *fs, const efs_inode_t *dir, const char *name,
                    efs_dirent_t *found, uint32_t *found_index)
{
    uint32_t count;
    if (dir->type != EFS_TYPE_DIRECTORY) return EFS_ERR_NOT_DIR;
    count = (uint32_t)(dir->size / sizeof(efs_dirent_t));
    for (uint32_t i = 0; i < count; ++i) {
        efs_dirent_t entry;
        uint32_t length = 0u;
        int result = dir_get(fs, dir, i, &entry);
        if (result < 0) return result;
        while (length < sizeof(entry.name) && entry.name[length]) ++length;
        if (length == sizeof(entry.name)) return EFS_ERR_CORRUPT;
        if (mem_equal(entry.name, name, length) && name[length] == '\0') {
            if (found) *found = entry;
            if (found_index) *found_index = i;
            return EFS_OK;
        }
    }
    return EFS_ERR_NOT_FOUND;
}

static int dir_append(efs_t *fs, uint32_t dir_number, efs_inode_t *dir,
                      const char *name, uint32_t child)
{
    uint32_t count = (uint32_t)(dir->size / sizeof(efs_dirent_t));
    uint32_t block_index = count / EFS_DIRENTS_PER_BLOCK;
    efs_dirent_t entry;
    uint8_t sector[EFS_SECTOR_SIZE];
    int result;
    if (dir->type != EFS_TYPE_DIRECTORY) return EFS_ERR_NOT_DIR;
    if (dir->size % sizeof(efs_dirent_t) != 0u ||
        block_index >= EFS_DIRECT_BLOCKS)
        return EFS_ERR_NO_SPACE;
    result = dir_find(fs, dir, name, 0, 0);
    if (result == EFS_OK) return EFS_ERR_EXISTS;
    if (result != EFS_ERR_NOT_FOUND) return result;
    if (count % EFS_DIRENTS_PER_BLOCK == 0u) {
        result = alloc_data_block(fs, &dir->direct_blocks[block_index]);
        if (result < 0) return result;
        mem_set(sector, 0, sizeof(sector));
        result = write_block(fs, dir->direct_blocks[block_index], sector);
        if (result < 0) {
            (void)free_data_block(fs, dir->direct_blocks[block_index]);
            dir->direct_blocks[block_index] = 0u;
            return result;
        }
    }
    mem_set(&entry, 0, sizeof(entry));
    entry.inode = child;
    uint32_t n = 0u;
    while (name[n] && n < EFS_MAX_NAME) {
        entry.name[n] = name[n];
        ++n;
    }
    if (name[n] != '\0') return EFS_ERR_NAME_TOO_LONG;
    result = dir_put(fs, dir, count, &entry);
    if (result < 0) return result;
    dir->size += sizeof(entry);
    return write_inode(fs, dir_number, dir);
}

static int dir_remove(efs_t *fs, uint32_t dir_number, efs_inode_t *dir,
                      uint32_t index)
{
    uint32_t count = (uint32_t)(dir->size / sizeof(efs_dirent_t));
    uint32_t released[EFS_DIRECT_BLOCKS];
    uint32_t release_count = 0u;
    if (index >= count) return EFS_ERR_NOT_FOUND;
    for (uint32_t i = index; i + 1u < count; ++i) {
        efs_dirent_t next;
        int result = dir_get(fs, dir, i + 1u, &next);
        if (result < 0) return result;
        result = dir_put(fs, dir, i, &next);
        if (result < 0) return result;
    }
    dir->size -= sizeof(efs_dirent_t);
    uint32_t needed = blocks_for((uint32_t)(dir->size / sizeof(efs_dirent_t)),
                                 EFS_DIRENTS_PER_BLOCK);
    for (uint32_t i = needed; i < EFS_DIRECT_BLOCKS; ++i) {
        if (dir->direct_blocks[i]) {
            released[release_count++] = dir->direct_blocks[i];
            dir->direct_blocks[i] = 0u;
        }
    }
    int result = write_inode(fs, dir_number, dir);
    if (result < 0) return result;
    for (uint32_t i = 0; i < release_count; ++i) {
        result = free_data_block(fs, released[i]);
        if (result < 0) return result;
    }
    return EFS_OK;
}

static int resolve(efs_t *fs, const char *path, int follow_final,
                   uint32_t *result_inode)
{
    char work[EFS_MAX_PATH];
    uint32_t links = 0u;
    int result = path_copy(path, work);
    if (result < 0) return result;
    for (;;) {
        uint32_t current = fs->superblock.root_inode;
        char *p = work;
        int restarted = 0;
        while (*p == '/') ++p;
        if (!*p) {
            *result_inode = current;
            return EFS_OK;
        }
        while (*p) {
            char component[EFS_MAX_NAME + 1u];
            uint32_t length = 0u;
            char *after;
            while (*p == '/') ++p;
            if (!*p) break;
            after = p;
            while (*after && *after != '/') {
                if (length < EFS_MAX_NAME) component[length] = *after;
                ++length;
                ++after;
            }
            if (length > EFS_MAX_NAME) return EFS_ERR_NAME_TOO_LONG;
            component[length] = '\0';
            while (*after == '/') ++after;
            p = after;
            if (length == 1u && component[0] == '.') continue;
            efs_inode_t directory;
            result = read_inode(fs, current, &directory);
            if (result < 0) return result;
            if (directory.type != EFS_TYPE_DIRECTORY) return EFS_ERR_NOT_DIR;
            if (length == 2u && component[0] == '.' && component[1] == '.') {
                current = directory.parent;
                continue;
            }
            efs_dirent_t entry;
            result = dir_find(fs, &directory, component, &entry, 0);
            if (result < 0) return result;
            current = entry.inode;
            efs_inode_t child;
            result = read_inode(fs, current, &child);
            if (result < 0) return result;
            if (child.type == EFS_TYPE_LINK && (follow_final || *p)) {
                char target[EFS_MAX_PATH];
                uint32_t target_size = (uint32_t)child.size;
                if (++links > EFS_MAX_SYMLINKS) return EFS_ERR_LOOP;
                if (target_size < 2u || target_size > EFS_MAX_PATH ||
                    read_inode(fs, current, &child) < 0)
                    return EFS_ERR_CORRUPT;
                uint32_t copied = 0u;
                while (copied < target_size) {
                    uint32_t bi = copied / EFS_SECTOR_SIZE;
                    uint32_t off = copied % EFS_SECTOR_SIZE;
                    uint32_t amount = EFS_SECTOR_SIZE - off;
                    uint8_t block[EFS_SECTOR_SIZE];
                    if (amount > target_size - copied)
                        amount = target_size - copied;
                    if (read_block(fs, child.direct_blocks[bi], block) < 0)
                        return EFS_ERR_IO;
                    mem_copy(target + copied, block + off, amount);
                    copied += amount;
                }
                if (target[0] != '/' || target[target_size - 1u] != '\0')
                    return EFS_ERR_CORRUPT;
                uint32_t target_len = target_size - 1u;
                uint32_t suffix_len = 0u;
                while (p[suffix_len]) ++suffix_len;
                if (target_len + suffix_len + 2u > EFS_MAX_PATH)
                    return EFS_ERR_NAME_TOO_LONG;
                char next[EFS_MAX_PATH];
                mem_copy(next, target, target_len);
                uint32_t used = target_len;
                if (suffix_len) {
                    if (used == 0u || next[used - 1u] != '/')
                        next[used++] = '/';
                    mem_copy(next + used, p, suffix_len);
                    used += suffix_len;
                }
                next[used] = '\0';
                mem_copy(work, next, used + 1u);
                restarted = 1;
                break;
            }
        }
        if (restarted) continue;
        *result_inode = current;
        return EFS_OK;
    }
}

static int split_parent(efs_t *fs, const char *path, uint32_t *parent,
                        char name[EFS_MAX_NAME + 1u])
{
    char normalized[EFS_MAX_PATH];
    mem_set(name, 0, EFS_MAX_NAME + 1u);
    int result = path_copy(path, normalized);
    if (result < 0) return result;
    uint32_t length = 0u;
    while (normalized[length]) ++length;
    while (length > 1u && normalized[length - 1u] == '/') normalized[--length] = 0;
    if (length <= 1u) return EFS_ERR_INVALID;
    uint32_t slash = length;
    while (slash > 0u && normalized[slash - 1u] != '/') --slash;
    uint32_t name_length = length - slash;
    if (name_length == 0u || name_length > EFS_MAX_NAME)
        return name_length > EFS_MAX_NAME ? EFS_ERR_NAME_TOO_LONG
                                          : EFS_ERR_INVALID;
    for (uint32_t i = 0; i < name_length; ++i) name[i] = normalized[slash + i];
    name[name_length] = '\0';
    if ((name_length == 1u && name[0] == '.') ||
        (name_length == 2u && name[0] == '.' && name[1] == '.'))
        return EFS_ERR_INVALID;
    if (slash == 1u) normalized[1] = '\0';
    else normalized[slash - 1u] = '\0';
    result = resolve(fs, normalized, 1, parent);
    if (result < 0) return result;
    efs_inode_t inode;
    result = read_inode(fs, *parent, &inode);
    if (result < 0) return result;
    return inode.type == EFS_TYPE_DIRECTORY ? EFS_OK : EFS_ERR_NOT_DIR;
}

static int create_inode(efs_t *fs, const char *path, uint32_t type,
                        uint32_t attr, efs_handle_t *handle)
{
    uint32_t parent_number, inode_number;
    char name[EFS_MAX_NAME + 1u];
    efs_inode_t parent, child;
    int result;
    if (!mounted(fs)) return EFS_ERR_NOT_MOUNTED;
    if (type != EFS_TYPE_FILE && type != EFS_TYPE_DIRECTORY &&
        type != EFS_TYPE_LINK && type != EFS_TYPE_DEVICE)
        return EFS_ERR_INVALID;
    if ((result = split_parent(fs, path, &parent_number, name)) < 0)
        return result;
    if ((result = read_inode(fs, parent_number, &parent)) < 0) return result;
    result = dir_find(fs, &parent, name, 0, 0);
    if (result == EFS_OK) return EFS_ERR_EXISTS;
    if (result != EFS_ERR_NOT_FOUND) return result;
    if ((result = alloc_inode(fs, &inode_number)) < 0) return result;
    mem_set(&child, 0, sizeof(child));
    child.type = type;
    child.attr = (attr & ~EFS_ATTR_TYPE_MASK) | attr_type(type);
    child.parent = parent_number;
    result = write_inode(fs, inode_number, &child);
    if (result < 0) {
        (void)free_inode(fs, inode_number);
        return result;
    }
    result = dir_append(fs, parent_number, &parent, name, inode_number);
    if (result < 0) {
        (void)free_inode(fs, inode_number);
        return result;
    }
    if (handle) *handle = inode_number;
    return EFS_OK;
}

int32_t efs_create(efs_t *fs, const char *path, uint32_t type,
                   uint32_t attr, efs_handle_t *handle)
{
    if (type == EFS_TYPE_DIRECTORY) return EFS_ERR_INVALID;
    return create_inode(fs, path, type, attr, handle);
}

int32_t efs_mkdir(efs_t *fs, const char *path, uint32_t attr,
                  efs_handle_t *handle)
{
    return create_inode(fs, path, EFS_TYPE_DIRECTORY, attr, handle);
}

int32_t efs_open_path(efs_t *fs, const char *path, int follow_final_link,
                      efs_handle_t *handle)
{
    if (!mounted(fs)) return EFS_ERR_NOT_MOUNTED;
    if (!handle) return EFS_ERR_INVALID;
    return resolve(fs, path, follow_final_link, handle);
}

int32_t efs_stat(efs_t *fs, const char *path, int follow_final_link,
                 efs_stat_t *info)
{
    uint32_t number;
    efs_inode_t inode;
    int result;
    if (!info) return EFS_ERR_INVALID;
    result = efs_open_path(fs, path, follow_final_link, &number);
    if (result < 0) return result;
    result = read_inode(fs, number, &inode);
    if (result < 0) return result;
    info->inode = number;
    info->type = inode.type;
    info->attr = inode.attr;
    info->parent = inode.parent;
    info->size = inode.size;
    return EFS_OK;
}

int32_t efs_list(efs_t *fs, const char *path, efs_dirent_t *entries,
                 uint32_t capacity, uint32_t *count)
{
    uint32_t number, total;
    efs_inode_t dir;
    int result;
    if (!count || (!entries && capacity)) return EFS_ERR_INVALID;
    *count = 0u;
    result = efs_open_path(fs, path, 1, &number);
    if (result < 0) return result;
    if ((result = read_inode(fs, number, &dir)) < 0) return result;
    if (dir.type != EFS_TYPE_DIRECTORY) return EFS_ERR_NOT_DIR;
    total = (uint32_t)(dir.size / sizeof(efs_dirent_t));
    for (uint32_t i = 0; i < total && i < capacity; ++i) {
        result = dir_get(fs, &dir, i, &entries[i]);
        if (result < 0) return result;
    }
    *count = total;
    return total > capacity ? EFS_ERR_RANGE : EFS_OK;
}

int32_t efs_set_attr(efs_t *fs, efs_handle_t handle, uint32_t attr)
{
    efs_inode_t inode;
    int result = read_inode(fs, handle, &inode);
    if (result < 0) return result;
    inode.attr = (attr & ~EFS_ATTR_TYPE_MASK) | attr_type(inode.type);
    return write_inode(fs, handle, &inode);
}

static int zero_file_range(efs_t *fs, efs_inode_t *inode,
                           uint64_t start, uint64_t end)
{
    while (start < end) {
        uint32_t index = (uint32_t)(start / EFS_SECTOR_SIZE);
        uint32_t offset = (uint32_t)(start % EFS_SECTOR_SIZE);
        uint32_t amount = EFS_SECTOR_SIZE - offset;
        uint8_t sector[EFS_SECTOR_SIZE];
        int result;
        if (amount > end - start) amount = (uint32_t)(end - start);
        if (inode->direct_blocks[index] == 0u) {
            result = alloc_data_block(fs, &inode->direct_blocks[index]);
            if (result < 0) return result;
            mem_set(sector, 0, sizeof(sector));
        } else {
            result = read_block(fs, inode->direct_blocks[index], sector);
            if (result < 0) return result;
        }
        mem_set(sector + offset, 0, amount);
        result = write_block(fs, inode->direct_blocks[index], sector);
        if (result < 0) return result;
        start += amount;
    }
    return EFS_OK;
}

int32_t efs_truncate(efs_t *fs, efs_handle_t handle, uint64_t size)
{
    efs_inode_t inode;
    uint64_t old_size;
    uint32_t old_blocks, new_blocks;
    uint32_t released[EFS_DIRECT_BLOCKS];
    uint32_t release_count = 0u;
    int result = read_inode(fs, handle, &inode);
    if (result < 0) return result;
    if (inode.type != EFS_TYPE_FILE) return EFS_ERR_IS_DIR;
    if (size > EFS_MAX_FILE_SIZE) return EFS_ERR_TOO_LARGE;
    old_size = inode.size;
    old_blocks = blocks_for((uint32_t)old_size, EFS_SECTOR_SIZE);
    new_blocks = blocks_for((uint32_t)size, EFS_SECTOR_SIZE);
    if (size > old_size) {
        for (uint32_t i = old_blocks; i < new_blocks; ++i) {
            result = alloc_data_block(fs, &inode.direct_blocks[i]);
            if (result < 0) {
                for (uint32_t j = old_blocks; j < i; ++j)
                    (void)free_data_block(fs, inode.direct_blocks[j]);
                return result;
            }
            uint8_t zero[EFS_SECTOR_SIZE];
            mem_set(zero, 0, sizeof(zero));
            if (write_block(fs, inode.direct_blocks[i], zero) < 0) {
                (void)free_data_block(fs, inode.direct_blocks[i]);
                for (uint32_t j = old_blocks; j < i; ++j)
                    (void)free_data_block(fs, inode.direct_blocks[j]);
                return EFS_ERR_IO;
            }
        }
        result = zero_file_range(fs, &inode, old_size, size);
        if (result < 0) {
            for (uint32_t j = old_blocks; j < new_blocks; ++j)
                (void)free_data_block(fs, inode.direct_blocks[j]);
            return result;
        }
    }
    inode.size = size;
    for (uint32_t i = new_blocks; i < EFS_DIRECT_BLOCKS; ++i) {
        if (inode.direct_blocks[i]) {
            released[release_count++] = inode.direct_blocks[i];
            inode.direct_blocks[i] = 0u;
        }
    }
    result = write_inode(fs, handle, &inode);
    if (result < 0) return result;
    for (uint32_t i = 0; i < release_count; ++i) {
        result = free_data_block(fs, released[i]);
        if (result < 0) return result;
    }
    return EFS_OK;
}

int32_t efs_read_at(efs_t *fs, efs_handle_t handle, void *buffer,
                    uint32_t size, uint64_t offset)
{
    efs_inode_t inode;
    uint32_t done = 0u;
    int result = read_inode(fs, handle, &inode);
    if (result < 0) return result;
    if (inode.type != EFS_TYPE_FILE) return EFS_ERR_IS_DIR;
    if ((!buffer && size) || size > INT32_MAX) return EFS_ERR_INVALID;
    if (offset >= inode.size) return 0;
    if ((uint64_t)size > inode.size - offset)
        size = (uint32_t)(inode.size - offset);
    while (done < size) {
        uint64_t position = offset + done;
        uint32_t index = (uint32_t)(position / EFS_SECTOR_SIZE);
        uint32_t in_block = (uint32_t)(position % EFS_SECTOR_SIZE);
        uint32_t amount = EFS_SECTOR_SIZE - in_block;
        uint8_t sector[EFS_SECTOR_SIZE];
        if (amount > size - done) amount = size - done;
        result = read_block(fs, inode.direct_blocks[index], sector);
        if (result < 0) return result;
        mem_copy((uint8_t *)buffer + done, sector + in_block, amount);
        done += amount;
    }
    return (int32_t)done;
}

int32_t efs_write_at(efs_t *fs, efs_handle_t handle, const void *buffer,
                     uint32_t size, uint64_t offset)
{
    efs_inode_t inode;
    uint64_t end;
    uint32_t done = 0u;
    int result = read_inode(fs, handle, &inode);
    if (result < 0) return result;
    if (inode.type != EFS_TYPE_FILE) return EFS_ERR_IS_DIR;
    if ((!buffer && size) || size > INT32_MAX) return EFS_ERR_INVALID;
    if (size == 0u) return 0;
    if (offset > EFS_MAX_FILE_SIZE ||
        (uint64_t)size > EFS_MAX_FILE_SIZE - offset)
        return EFS_ERR_TOO_LARGE;
    end = offset + size;
    if (end > inode.size) {
        result = efs_truncate(fs, handle, end);
        if (result < 0) return result;
    }
    result = read_inode(fs, handle, &inode);
    if (result < 0) return result;
    while (done < size) {
        uint64_t position = offset + done;
        uint32_t index = (uint32_t)(position / EFS_SECTOR_SIZE);
        uint32_t in_block = (uint32_t)(position % EFS_SECTOR_SIZE);
        uint32_t amount = EFS_SECTOR_SIZE - in_block;
        uint8_t sector[EFS_SECTOR_SIZE];
        if (amount > size - done) amount = size - done;
        result = read_block(fs, inode.direct_blocks[index], sector);
        if (result < 0) return result;
        mem_copy(sector + in_block, (const uint8_t *)buffer + done, amount);
        result = write_block(fs, inode.direct_blocks[index], sector);
        if (result < 0) return result;
        done += amount;
    }
    return (int32_t)done;
}

int32_t efs_symlink(efs_t *fs, const char *target, const char *linkpath,
                    efs_handle_t *handle)
{
    uint32_t length = 0u, inode, allocated = 0u;
    efs_inode_t node;
    if (!target || target[0] != '/') return EFS_ERR_INVALID;
    while (length < EFS_MAX_PATH && target[length]) ++length;
    if (length == 0u || length + 1u > EFS_MAX_FILE_SIZE)
        return EFS_ERR_NAME_TOO_LONG;
    int result = create_inode(fs, linkpath, EFS_TYPE_LINK, 0u, &inode);
    if (result < 0) return result;
    result = read_inode(fs, inode, &node);
    if (result < 0) return result;
    node.size = length + 1u;
    uint32_t bytes = length + 1u;
    uint32_t pos = 0u;
    while (pos < bytes) {
        uint32_t amount = bytes - pos;
        uint8_t sector[EFS_SECTOR_SIZE];
        if (amount > EFS_SECTOR_SIZE) amount = EFS_SECTOR_SIZE;
        result = alloc_data_block(fs, &node.direct_blocks[pos / EFS_SECTOR_SIZE]);
        if (result < 0) goto rollback;
        ++allocated;
        mem_set(sector, 0, sizeof(sector));
        for (uint32_t i = 0; i < amount; ++i)
            sector[i] = pos + i < length ? (uint8_t)target[pos + i] : 0u;
        result = write_block(fs, node.direct_blocks[pos / EFS_SECTOR_SIZE],
                             sector);
        if (result < 0) goto rollback;
        pos += amount;
    }
    result = write_inode(fs, inode, &node);
    if (result < 0) goto rollback;
    if (handle) *handle = inode;
    return EFS_OK;

rollback:
    for (uint32_t i = 0; i < allocated; ++i)
        (void)free_data_block(fs, node.direct_blocks[i]);
    (void)efs_unlink(fs, linkpath);
    return result;
}

int32_t efs_readlink(efs_t *fs, const char *path, char *buffer,
                     uint32_t buffer_size)
{
    uint32_t number, done = 0u;
    efs_inode_t inode;
    int result;
    if (!buffer || buffer_size == 0u) return EFS_ERR_INVALID;
    result = efs_open_path(fs, path, 0, &number);
    if (result < 0) return result;
    result = read_inode(fs, number, &inode);
    if (result < 0) return result;
    if (inode.type != EFS_TYPE_LINK) return EFS_ERR_NOT_LINK;
    if (inode.size > buffer_size) return EFS_ERR_RANGE;
    while (done < inode.size) {
        uint32_t index = done / EFS_SECTOR_SIZE;
        uint32_t offset = done % EFS_SECTOR_SIZE;
        uint32_t amount = EFS_SECTOR_SIZE - offset;
        uint8_t sector[EFS_SECTOR_SIZE];
        if (amount > inode.size - done) amount = (uint32_t)inode.size - done;
        result = read_block(fs, inode.direct_blocks[index], sector);
        if (result < 0) return result;
        mem_copy(buffer + done, sector + offset, amount);
        done += amount;
    }
    if (done == 0u || buffer[done - 1u] != '\0' || buffer[0] != '/')
        return EFS_ERR_CORRUPT;
    return (int32_t)(done - 1u);
}

static int remove_entry(efs_t *fs, const char *path, int directories_only)
{
    uint32_t parent_number, index;
    char name[EFS_MAX_NAME + 1u];
    efs_dirent_t entry;
    efs_inode_t parent, node;
    int result = split_parent(fs, path, &parent_number, name);
    if (result < 0) return result;
    if ((result = read_inode(fs, parent_number, &parent)) < 0) return result;
    if ((result = dir_find(fs, &parent, name, &entry, &index)) < 0)
        return result;
    if ((result = read_inode(fs, entry.inode, &node)) < 0) return result;
    if (directories_only) {
        if (node.type != EFS_TYPE_DIRECTORY) return EFS_ERR_NOT_DIR;
        if (node.size != 0u) return EFS_ERR_NOT_EMPTY;
        if (entry.inode == fs->superblock.root_inode) return EFS_ERR_BUSY;
    } else if (node.type == EFS_TYPE_DIRECTORY) {
        return EFS_ERR_IS_DIR;
    }
    result = dir_remove(fs, parent_number, &parent, index);
    if (result < 0) return result;
    result = free_inode_data(fs, &node);
    if (result < 0) return result;
    mem_set(&node, 0, sizeof(node));
    result = write_inode(fs, entry.inode, &node);
    if (result < 0) return result;
    return free_inode(fs, entry.inode);
}

int32_t efs_unlink(efs_t *fs, const char *path)
{
    if (!mounted(fs)) return EFS_ERR_NOT_MOUNTED;
    return remove_entry(fs, path, 0);
}

int32_t efs_rmdir(efs_t *fs, const char *path)
{
    if (!mounted(fs)) return EFS_ERR_NOT_MOUNTED;
    return remove_entry(fs, path, 1);
}

int32_t efs_rename(efs_t *fs, const char *old_path, const char *new_path)
{
    uint32_t old_parent_number, new_parent_number, old_index;
    char old_name[EFS_MAX_NAME + 1u], new_name[EFS_MAX_NAME + 1u];
    efs_inode_t old_parent, new_parent, node;
    efs_dirent_t entry;
    int result;
    if (!mounted(fs)) return EFS_ERR_NOT_MOUNTED;
    result = split_parent(fs, old_path, &old_parent_number, old_name);
    if (result < 0) return result;
    result = split_parent(fs, new_path, &new_parent_number, new_name);
    if (result < 0) return result;
    if ((result = read_inode(fs, old_parent_number, &old_parent)) < 0)
        return result;
    if ((result = dir_find(fs, &old_parent, old_name, &entry, &old_index)) < 0)
        return result;
    if (old_parent_number == new_parent_number &&
        mem_equal(old_name, new_name, EFS_MAX_NAME + 1u))
        return EFS_OK;
    if ((result = read_inode(fs, entry.inode, &node)) < 0) return result;
    if ((result = read_inode(fs, new_parent_number, &new_parent)) < 0)
        return result;
    result = dir_find(fs, &new_parent, new_name, 0, 0);
    if (result == EFS_OK) return EFS_ERR_EXISTS;
    if (result != EFS_ERR_NOT_FOUND) return result;
    if (old_parent_number == new_parent_number) {
        efs_dirent_t replacement;
        mem_set(&replacement, 0, sizeof(replacement));
        replacement.inode = entry.inode;
        uint32_t n = 0u;
        while (new_name[n]) {
            replacement.name[n] = new_name[n];
            ++n;
        }
        return dir_put(fs, &old_parent, old_index, &replacement);
    }
    if (node.type == EFS_TYPE_DIRECTORY) {
        uint32_t ancestor = new_parent_number;
        for (uint32_t i = 0; i <= fs->superblock.inode_count; ++i) {
            if (ancestor == entry.inode) return EFS_ERR_INVALID;
            efs_inode_t parent;
            if ((result = read_inode(fs, ancestor, &parent)) < 0) return result;
            if (ancestor == fs->superblock.root_inode) break;
            ancestor = parent.parent;
        }
    }
    result = dir_append(fs, new_parent_number, &new_parent, new_name,
                        entry.inode);
    if (result < 0) return result;
    result = dir_remove(fs, old_parent_number, &old_parent, old_index);
    if (result < 0) return result;
    if (node.type == EFS_TYPE_DIRECTORY) {
        node.parent = new_parent_number;
        result = write_inode(fs, entry.inode, &node);
    }
    return result;
}
