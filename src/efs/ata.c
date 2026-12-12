#include "efs/efs.h"

#define ATA_DATA        0x1F0u
#define ATA_SECTOR_COUNT 0x1F2u
#define ATA_LBA_LOW     0x1F3u
#define ATA_LBA_MID     0x1F4u
#define ATA_LBA_HIGH    0x1F5u
#define ATA_DRIVE       0x1F6u
#define ATA_STATUS      0x1F7u
#define ATA_COMMAND     0x1F7u
#define ATA_ALT_STATUS  0x3F6u
#define ATA_CONTROL     0x3F6u

#define ATA_STATUS_ERR  0x01u
#define ATA_STATUS_DRQ  0x08u
#define ATA_STATUS_DF   0x20u
#define ATA_STATUS_BSY  0x80u
#define ATA_LBA28_LIMIT 0x10000000u
#define ATA_POLL_LIMIT  1000000u

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outw(uint16_t port, uint16_t value)
{
    __asm__ volatile ("outw %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t value;
    __asm__ volatile ("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void ata_delay_400ns(void)
{
    (void)inb(ATA_ALT_STATUS);
    (void)inb(ATA_ALT_STATUS);
    (void)inb(ATA_ALT_STATUS);
    (void)inb(ATA_ALT_STATUS);
}

static int ata_wait_status(int require_drq)
{
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; ++i) {
        uint8_t status = inb(ATA_STATUS);

        if (status == 0xFFu || (status & (ATA_STATUS_ERR | ATA_STATUS_DF))) {
            return -1;
        }
        if (!(status & ATA_STATUS_BSY) &&
            (!require_drq || (status & ATA_STATUS_DRQ))) {
            return 0;
        }
    }
    return -1;
}

static int ata_begin_lba28(uint32_t lba, uint8_t command)
{
    if (lba >= ATA_LBA28_LIMIT || ata_wait_status(0) < 0) {
        return -1;
    }

    outb(ATA_CONTROL, 0x02u);
    outb(ATA_DRIVE, (uint8_t)(0xE0u | ((lba >> 24) & 0x0Fu)));
    ata_delay_400ns();
    outb(ATA_SECTOR_COUNT, 1u);
    outb(ATA_LBA_LOW, (uint8_t)lba);
    outb(ATA_LBA_MID, (uint8_t)(lba >> 8));
    outb(ATA_LBA_HIGH, (uint8_t)(lba >> 16));
    outb(ATA_COMMAND, command);
    return ata_wait_status(1);
}

int ata_read_sector(uint32_t lba, uint8_t *buffer)
{
    if (!buffer || ata_begin_lba28(lba, 0x20u) < 0) {
        return -1;
    }

    for (uint32_t i = 0; i < EFS_SECTOR_SIZE / sizeof(uint16_t); ++i) {
        uint16_t word = inw(ATA_DATA);
        buffer[i * 2u] = (uint8_t)word;
        buffer[i * 2u + 1u] = (uint8_t)(word >> 8);
    }
    return ata_wait_status(0);
}

int ata_write_sector(uint32_t lba, const uint8_t *buffer)
{
    if (!buffer || ata_begin_lba28(lba, 0x30u) < 0) {
        return -1;
    }

    for (uint32_t i = 0; i < EFS_SECTOR_SIZE / sizeof(uint16_t); ++i) {
        uint16_t word = (uint16_t)buffer[i * 2u] |
                        ((uint16_t)buffer[i * 2u + 1u] << 8);
        outw(ATA_DATA, word);
    }

    if (ata_wait_status(0) < 0) {
        return -1;
    }
    outb(ATA_COMMAND, 0xE7u);
    return ata_wait_status(0);
}
