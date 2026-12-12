# E-comOS EFS

This repository contains the EFS2 user-mode file-system service for x86_64.
The service sends block requests to the independent ATA driver over IPC and
serves filesystem requests using the shared ECLib protocol.

## Components

- `src/efs/efs.c`: EFS2 block-device core, independent of ATA.
- `src/efs/fs_server.c`: ATA IPC adapter, EFS service and SLFD request handlers.
- `src/efs/fs_server_main.c`: service entry point and startup failure report.
- `include/efs/efs.h`: on-disk structures and filesystem API.
- `include/efs/fs_server.h`: shared ECLib IPC protocol declarations.

EFS2 uses 512-byte sectors. Sector 0 is the superblock, followed by the inode
bitmap, data bitmap, inode table and data sectors; superblock fields record
their extents. Inodes have ten direct data-sector pointers, so files are
limited to 5 KiB. Directories support nested paths and up to 80 entries.

The service mounts valid EFS2 volumes. It formats a disk only when its
superblock does not contain the EFS2 magic; I/O failures and malformed EFS2
volumes are reported rather than reformatted. Existing incompatible volumes
must be backed up and reformatted before use.

## IPC

Filesystem requests use the command IDs and structures from
`<eclib/fs_protocol.h>`. Replies contain an `fs_reply_header_t` followed by
optional payload. ATA requests use `<eclib/ata_protocol.h>`; only the separate
ATA driver receives the I/O capability for its ports.

## Build and test

Build the EFS library and freestanding FS service with:

```sh
make
```

The service build expects `x86_64-elf-gcc` and `x86_64-elf-objcopy`, plus the
cross-built ECLib archive. Override `SERVICE_CC` and `SERVICE_OBJCOPY` when
using another toolchain. The mock-disk EFS test runs with:

```sh
make test
```
