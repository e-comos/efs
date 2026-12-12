CC ?= clang
CFLAGS ?= -Wall -Wextra -O2 -Iinclude
PIO_CC ?= clang
PIO_CFLAGS ?= -target x86_64-unknown-none-elf -Wall -Wextra -O2 -Iinclude -ffreestanding
PIO_AR ?= llvm-ar
SERVICE_CC ?= x86_64-elf-gcc
SERVICE_OBJCOPY ?= x86_64-elf-objcopy
ECLIB_INCLUDE ?= ../../ECLib/include
ECLIB_LIB ?= ../../ECLib/lib

EFS_SRC = src/efs/efs.c src/efs/fs_server.c
EFS_OBJ = $(EFS_SRC:.c=.o)
EFS_LIB = libefs.a
FS_SERVICE_OBJ = build/fs_server_main.o build/efs_service.o build/fs_server_service.o
ECLIB_ARCHIVE = $(ECLIB_LIB)/libeclib.a
FS_SERVICE_CFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin \
	-fno-pie -fno-stack-protector -mno-red-zone -Iinclude -I$(ECLIB_INCLUDE)
FS_SERVICE_LDFLAGS = -nostdlib -no-pie -Wl,-T,linker.ld -L$(ECLIB_LIB)

all: $(EFS_LIB) fs_server.bin

$(EFS_LIB): $(EFS_OBJ)
	$(PIO_AR) rcs $@ $^

src/efs/%.o: src/efs/%.c include/efs/efs.h include/efs/fs_server.h
	$(PIO_CC) $(PIO_CFLAGS) -I$(ECLIB_INCLUDE) -c $< -o $@

build:
	mkdir -p $@

build/fs_server_main.o: src/efs/fs_server_main.c | build
	$(SERVICE_CC) $(FS_SERVICE_CFLAGS) -c $< -o $@

build/efs_service.o: src/efs/efs.c include/efs/efs.h | build
	$(SERVICE_CC) $(FS_SERVICE_CFLAGS) -c $< -o $@

build/fs_server_service.o: src/efs/fs_server.c include/efs/efs.h \
		include/efs/fs_server.h | build
	$(SERVICE_CC) $(FS_SERVICE_CFLAGS) -c $< -o $@

fs_server.elf: $(FS_SERVICE_OBJ) linker.ld $(ECLIB_ARCHIVE)
	$(SERVICE_CC) $(FS_SERVICE_LDFLAGS) -o $@ $(FS_SERVICE_OBJ) -leclib

fs_server.bin: fs_server.elf
	$(SERVICE_OBJCOPY) -O binary $< $@

test_efs_mock: tests/test_efs.c src/efs/efs.c
	$(CC) $(CFLAGS) $^ -o $@

test: test_efs_mock
	./test_efs_mock

clean:
	rm -f $(EFS_OBJ) $(EFS_LIB) test_efs_mock fs_server.elf fs_server.bin
	rm -rf build

.PHONY: all clean test test_efs_mock
