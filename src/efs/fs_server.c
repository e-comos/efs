#include "efs/efs.h"
#include "efs/fs_server.h"

#include <eclib/ata_protocol.h>
#include <eclib/service_ids.h>
#include <eclib/service_protocol.h>

#define FS_MAX_CLIENTS 32u
#define FS_MAX_FDS 64u
#define FS_MAX_PENDING 16u
#define FS_MAX_DIR_ENTRIES (EFS_DIRECT_BLOCKS * 8u)
#define FS_READ_MAX (IPC_MAX_DATA_SIZE - sizeof(fs_reply_header_t))
#define FS_WRITE_MAX (IPC_MAX_DATA_SIZE - sizeof(fs_io_request_t))

#define FS_ERR_PERMISSION (-13)
#define FS_ERR_BAD_FD (-9)
#define FS_ERR_TOO_MANY_FILES (-24)
#define FS_ERR_NO_DEVICE (-19)
#define FS_ERR_NOT_SUPPORTED (-38)
#define FS_ERR_MESSAGE_SIZE (-90)
#define ATA_WRITE_BUFFER_SIZE IPC_MAX_DATA_SIZE

enum {
	FS_OPEN_READ = 1u,
	FS_OPEN_WRITE = 2u
};

typedef struct {
	uint32_t thread_id;
	char cwd[EFS_MAX_PATH];
	int32_t umask_value;
} fs_client_t;

typedef struct {
	uint32_t used;
	uint32_t owner;
	uint32_t inode;
	uint32_t flags;
	uint32_t status_flags;
	uint32_t is_directory;
	uint32_t directory_index;
	uint64_t offset;
	char path[EFS_MAX_PATH];
} fs_fd_t;

static efs_t filesystem;
static uint32_t ata_thread_id;
static uint32_t disk_sector_count;
static uint32_t next_sequence;
static fs_client_t clients[FS_MAX_CLIENTS];
static fs_fd_t descriptors[FS_MAX_FDS];
static ipc_message_t pending_messages[FS_MAX_PENDING];
static uint32_t pending_count;
static ipc_message_t receive_buffer;
static uint8_t response_buffer[IPC_MAX_DATA_SIZE];
static efs_dirent_t directory_entries[FS_MAX_DIR_ENTRIES];

static void copy_bytes(void *destination, const void *source, uint32_t size)
{
	uint8_t *dst = destination;
	const uint8_t *src = source;
	while (size--)
		*dst++ = *src++;
}

static void clear_bytes(void *destination, uint32_t size)
{
	uint8_t *dst = destination;
	while (size--)
		*dst++ = 0;
}

static uint32_t string_length(const char *string, uint32_t limit)
{
	uint32_t length = 0;
	while (length < limit && string[length])
		length++;
	return length;
}

static int string_equal(const char *left, const char *right)
{
	while (*left && *right && *left == *right) {
		left++;
		right++;
	}
	return *left == '\0' && *right == '\0';
}

static int string_prefix_equal(const char *string, const char *prefix,
							   uint32_t length)
{
	for (uint32_t i = 0; i < length; i++)
		if (string[i] != prefix[i])
			return 0;
	return 1;
}

static int field_is(const char *field, uint32_t capacity, const char *value)
{
	uint32_t length = string_length(value, capacity);
	return length < capacity && field[length] == '\0' &&
		string_equal(field, value);
}

static int message_string(char *destination, uint32_t capacity,
						  const uint8_t *source, uint32_t size)
{
	uint32_t length = 0;
	while (length < size && source[length])
		length++;
	if (length == size || length >= capacity)
		return EFS_ERR_INVALID;
	copy_bytes(destination, source, length);
	destination[length] = '\0';
	return EFS_OK;
}

static uint32_t allocate_sequence(void)
{
	return __sync_add_and_fetch(&next_sequence, 1u);
}

static int defer_message(const ipc_message_t *message)
{
	if (pending_count >= FS_MAX_PENDING)
		return EFS_ERR_BUSY;
	pending_messages[pending_count++] = *message;
	return EFS_OK;
}

static int receive_message(ipc_message_t *message)
{
	if (pending_count) {
		*message = pending_messages[0];
		for (uint32_t i = 1; i < pending_count; i++)
			pending_messages[i - 1u] = pending_messages[i];
		pending_count--;
		return 0;
	}
	return ipc_receive_msg(message, -1);
}

static int receive_matching(uint32_t type, uint32_t source,
							uint32_t sequence, ipc_message_t *reply)
{
	for (;;) {
		for (uint32_t i = 0; i < pending_count; i++) {
			if (pending_messages[i].type == type &&
				pending_messages[i].source == source &&
				pending_messages[i].sequence == sequence) {
				*reply = pending_messages[i];
				for (uint32_t j = i + 1u; j < pending_count; j++)
					pending_messages[j - 1u] = pending_messages[j];
				pending_count--;
				return EFS_OK;
			}
		}
		ipc_message_t candidate;
		if (ipc_receive_msg(&candidate, -1) != 0)
			return EFS_ERR_IO;
		if (candidate.type == type && candidate.source == source &&
			candidate.sequence == sequence) {
			*reply = candidate;
			return EFS_OK;
		}
		if (defer_message(&candidate) < 0)
			return EFS_ERR_BUSY;
	}
}

static int send_reply(const ipc_message_t *request, int64_t result,
					  const void *payload, uint32_t payload_size)
{
	fs_reply_header_t header = {
		.result = result,
		.payload_size = payload_size,
		.reserved = 0
	};
	if (payload_size > IPC_MAX_DATA_SIZE - sizeof(header))
		return FS_ERR_MESSAGE_SIZE;
	copy_bytes(response_buffer, &header, sizeof(header));
	if (payload_size)
		copy_bytes(response_buffer + sizeof(header), payload, payload_size);
	return ipc_send_msg(MSG_FS_REPLY, request->sequence, request->source,
						(uint32_t)sizeof(header) + payload_size,
						response_buffer);
}

static int reply_result(const ipc_message_t *request, int64_t result)
{
	return send_reply(request, result, 0, 0);
}

static int lookup_service(uint32_t service_id, uint32_t *thread_id)
{
	service_lookup_request_t lookup = { .service_id = service_id };
	service_lookup_reply_t result;
	ipc_message_t reply;
	uint32_t sequence = allocate_sequence();
	if (ipc_send_msg(MSG_SERVICE_LOOKUP, sequence, INIT_SERVICE_THREAD_ID,
					 sizeof(lookup), &lookup) != 0)
		return EFS_ERR_IO;
	if (receive_matching(MSG_SERVICE_LOOKUP, INIT_SERVICE_THREAD_ID,
						 sequence, &reply) < 0 ||
		reply.size < sizeof(result))
		return EFS_ERR_IO;
	copy_bytes(&result, reply.data, sizeof(result));
	if (result.result < 0)
		return result.result;
	if (!result.thread_id)
		return FS_ERR_NO_DEVICE;
	*thread_id = result.thread_id;
	return EFS_OK;
}

static int query_caller_level(uint32_t thread_id, uint32_t *level)
{
	ula_query_request_t query = { .thread_id = thread_id };
	ula_query_reply_t result;
	ipc_message_t reply;
	uint32_t sequence = allocate_sequence();
	if (ipc_send_msg(MSG_AUTH_QUERY, sequence, INIT_SERVICE_THREAD_ID,
					 sizeof(query), &query) != 0)
		return EFS_ERR_IO;
	if (receive_matching(MSG_AUTH_REPLY, INIT_SERVICE_THREAD_ID,
						 sequence, &reply) < 0 ||
		reply.size < sizeof(result))
		return EFS_ERR_IO;
	copy_bytes(&result, reply.data, sizeof(result));
	if (result.result < 0)
		return result.result;
	if (result.level > LV_GETTING)
		return EFS_ERR_CORRUPT;
	*level = result.level;
	return EFS_OK;
}

static int ata_transfer(uint32_t type, uint32_t lba, uint32_t count,
						const void *write_data, void *read_data)
{
	uint8_t request_data[ATA_WRITE_BUFFER_SIZE];
	ata_request_t request = { .lba = lba, .count = count };
	ipc_message_t reply;
	uint32_t sequence = allocate_sequence();
	uint32_t request_size = sizeof(request);
	uint32_t expected_reply_size =
		type == ATA_MSG_READ ? ata_read_payload_size(count) :
		ATA_REPLY_HEADER_SIZE;
	int32_t result;

	if (ata_validate_range(lba, count) != ATA_RESULT_OK)
		return EFS_ERR_INVALID;
	if (type == ATA_MSG_WRITE) {
		request_size = ata_write_payload_size(count);
		if (request_size > sizeof(request_data) || !write_data)
			return EFS_ERR_INVALID;
		copy_bytes(request_data, &request, sizeof(request));
		copy_bytes(request_data + sizeof(request), write_data,
				   count * ATA_SECTOR_SIZE);
	} else {
		copy_bytes(request_data, &request, sizeof(request));
	}
	if (ipc_send_msg(type, sequence, ata_thread_id, request_size,
					 request_data) != 0)
		return EFS_ERR_IO;
	if (receive_matching(ATA_MSG_REPLY, ata_thread_id, sequence, &reply) < 0 ||
		reply.size < ATA_REPLY_HEADER_SIZE)
		return EFS_ERR_IO;
	copy_bytes(&result, reply.data, sizeof(result));
	if (result < 0)
		return result;
	if (reply.size != expected_reply_size)
		return EFS_ERR_IO;
	if (type == ATA_MSG_READ) {
		if (!read_data)
			return EFS_ERR_INVALID;
		copy_bytes(read_data, reply.data + ATA_REPLY_HEADER_SIZE,
				   count * ATA_SECTOR_SIZE);
	}
	return EFS_OK;
}

static int disk_read(void *context, uint32_t block,
					 uint8_t data[EFS_SECTOR_SIZE])
{
	(void)context;
	if (block >= disk_sector_count)
		return EFS_ERR_IO;
	return ata_transfer(ATA_MSG_READ, block, 1u, 0, data);
}

static int disk_write(void *context, uint32_t block,
					  const uint8_t data[EFS_SECTOR_SIZE])
{
	(void)context;
	if (block >= disk_sector_count)
		return EFS_ERR_IO;
	return ata_transfer(ATA_MSG_WRITE, block, 1u, data, 0);
}

static fs_client_t *get_client(uint32_t thread_id, int create)
{
	fs_client_t *free_slot = 0;
	for (uint32_t i = 0; i < FS_MAX_CLIENTS; i++) {
		if (clients[i].thread_id == thread_id)
			return &clients[i];
		if (!clients[i].thread_id && !free_slot)
			free_slot = &clients[i];
	}
	if (!create || !free_slot)
		return 0;
	clear_bytes(free_slot, sizeof(*free_slot));
	free_slot->thread_id = thread_id;
	free_slot->cwd[0] = '/';
	free_slot->cwd[1] = '\0';
	free_slot->umask_value = 0022;
	return free_slot;
}

static int normalize_path(uint32_t thread_id, const char *path,
						 char normalized[EFS_MAX_PATH])
{
	char input[EFS_MAX_PATH];
	char combined[EFS_MAX_PATH * 2u];
	uint32_t path_length = string_length(path, EFS_MAX_PATH);
	uint32_t combined_length = 0;
	uint32_t segment_starts[EFS_MAX_PATH / 2u];
	uint32_t segment_count = 0;
	uint32_t output_length = 1u;
	int root_relative = 0;
	fs_client_t *client;

	if (path_length == EFS_MAX_PATH)
		return EFS_ERR_NAME_TOO_LONG;
	copy_bytes(input, path, path_length + 1u);
	path = input;
	if (path_length >= 5u && path[0] == 'r' && path[1] == 'o' &&
		path[2] == 'o' && path[3] == 't' && path[4] == '>') {
		path += 5u, path_length -= 5u;
		root_relative = 1;
	}
	client = get_client(thread_id, 1);
	if (!client)
		return FS_ERR_TOO_MANY_FILES;

	if (root_relative || path[0] == '/') {
		copy_bytes(combined, path, path_length);
		combined_length = path_length;
	} else {
		uint32_t cwd_length = string_length(client->cwd, EFS_MAX_PATH);
		if (cwd_length + path_length + 2u > sizeof(combined))
			return EFS_ERR_NAME_TOO_LONG;
		copy_bytes(combined, client->cwd, cwd_length);
		combined_length = cwd_length;
		if (combined_length == 0u || combined[combined_length - 1u] != '/')
			combined[combined_length++] = '/';
		copy_bytes(combined + combined_length, path, path_length);
		combined_length += path_length;
	}
	if (combined_length >= sizeof(combined))
		return EFS_ERR_NAME_TOO_LONG;
	combined[combined_length] = '\0';
	normalized[0] = '/';

	uint32_t position = 0;
	while (position < combined_length) {
		while (position < combined_length && combined[position] == '/')
			position++;
		if (position == combined_length)
			break;
		uint32_t start = position;
		while (position < combined_length && combined[position] != '/')
			position++;
		uint32_t length = position - start;
		if (length == 1u && combined[start] == '.')
			continue;
		if (length == 2u && combined[start] == '.' &&
			combined[start + 1u] == '.') {
			if (segment_count) {
				output_length = segment_starts[--segment_count];
				if (output_length > 1u)
					output_length--;
			}
			continue;
		}
		if (length > EFS_MAX_NAME)
			return EFS_ERR_NAME_TOO_LONG;
		if (segment_count >= sizeof(segment_starts) / sizeof(segment_starts[0]))
			return EFS_ERR_NAME_TOO_LONG;
		if (output_length > 1u)
			normalized[output_length++] = '/';
		segment_starts[segment_count++] = output_length;
		if (output_length + length >= EFS_MAX_PATH)
			return EFS_ERR_NAME_TOO_LONG;
		copy_bytes(normalized + output_length, combined + start, length);
		output_length += length;
	}
	normalized[output_length] = '\0';
	return EFS_OK;
}

static int normalize_request_path(uint32_t caller,
								  const fs_path_request_t *request,
								  char normalized[EFS_MAX_PATH])
{
	char path[EFS_MAX_PATH];
	int result = message_string(path, sizeof(path),
								(const uint8_t *)request->path,
								sizeof(request->path));
	if (result < 0)
		return result;
	return normalize_path(caller, path, normalized);
}

static int parent_path(const char *path, char parent[EFS_MAX_PATH])
{
	uint32_t length = string_length(path, EFS_MAX_PATH);
	if (!length || length == EFS_MAX_PATH)
		return EFS_ERR_INVALID;
	copy_bytes(parent, path, length + 1u);
	if (length == 1u)
		return EFS_OK;
	while (length > 1u && parent[length - 1u] != '/')
		length--;
	if (length == 1u) {
		parent[1] = '\0';
	} else {
		parent[length - 1u] = '\0';
	}
	return EFS_OK;
}

static int access_allowed(uint32_t level, const efs_stat_t *info,
						  int writing)
{
	uint32_t creator = (info->attr >> ULA_CREATOR_SHIFT) & 0xFFu;
	uint32_t max_level = (info->attr >> ULA_CALLER_SHIFT) & 0xFFu;

	if (level == LV_HIGHEST)
		return EFS_OK;
	if (info->inode == 0u && info->type == EFS_TYPE_DIRECTORY)
		return writing ? FS_ERR_PERMISSION : EFS_OK;
	if (creator > LV_GETTING || max_level > LV_GETTING ||
		creator != level || level > max_level)
		return FS_ERR_PERMISSION;
	(void)writing;
	return EFS_OK;
}

static int check_existing(uint32_t level, const char *path,
						  int follow_link, int writing,
						  efs_stat_t *info)
{
	int result = efs_stat(&filesystem, path, follow_link, info);
	if (result < 0)
		return result;
	return access_allowed(level, info, writing);
}

static int check_parent(uint32_t level, const char *path)
{
	char parent[EFS_MAX_PATH];
	efs_stat_t info;
	int result = parent_path(path, parent);
	if (result < 0)
		return result;
	if (string_equal(parent, "/"))
		return level <= LV_GENERAL ? EFS_OK : FS_ERR_PERMISSION;
	result = efs_stat(&filesystem, parent, 1, &info);
	if (result < 0)
		return result;
	if (info.type != EFS_TYPE_DIRECTORY)
		return EFS_ERR_NOT_DIR;
	return access_allowed(level, &info, 1);
}

static int make_attributes(uint32_t level, uint32_t requested,
						   uint32_t *attributes)
{
	uint32_t maximum = (requested >> ULA_CALLER_SHIFT) & 0xFFu;
	if (level > LV_GETTING)
		return FS_ERR_PERMISSION;
	if (maximum == 0u && (requested & (0xFFu << ULA_CALLER_SHIFT)) == 0u)
		maximum = level;
	if (maximum > LV_GETTING || maximum < level)
		return EFS_ERR_INVALID;
	*attributes = (level << ULA_CREATOR_SHIFT) |
		(maximum << ULA_CALLER_SHIFT) | (requested & 0x0000FF0Fu);
	return EFS_OK;
}

static fs_fd_t *get_fd(uint32_t owner, int32_t fid)
{
	if (fid < 0 || (uint32_t)fid >= FS_MAX_FDS)
		return 0;
	fs_fd_t *fd = &descriptors[(uint32_t)fid];
	return fd->used && fd->owner == owner ? fd : 0;
}

static int allocate_fd(uint32_t owner, fs_fd_t **fd)
{
	for (uint32_t i = 0; i < FS_MAX_FDS; i++) {
		if (!descriptors[i].used) {
			clear_bytes(&descriptors[i], sizeof(descriptors[i]));
			descriptors[i].used = 1u;
			descriptors[i].owner = owner;
			*fd = &descriptors[i];
			return (int)i;
		}
	}
	return FS_ERR_TOO_MANY_FILES;
}

static int has_available_fd(void)
{
	for (uint32_t i = 0; i < FS_MAX_FDS; i++)
		if (!descriptors[i].used)
			return 1;
	return 0;
}

static int copy_path_to_fd(fs_fd_t *fd, const char *path)
{
	uint32_t length = string_length(path, EFS_MAX_PATH);
	if (length == EFS_MAX_PATH)
		return EFS_ERR_NAME_TOO_LONG;
	copy_bytes(fd->path, path, length + 1u);
	return EFS_OK;
}

static int handle_open(const ipc_message_t *message)
{
	fs_open_request_t request;
	char path[EFS_MAX_PATH];
	uint32_t level, attributes, inode;
	efs_stat_t info;
	fs_fd_t *fd;
	int result, flags = 0, create = 0;

	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if (!request.type[0] || !request.mode[0] ||
		(request.type[1] != '\0') || (request.mode[2] != '\0'))
		return reply_result(message, EFS_ERR_INVALID);
	if (request.type[0] == 'd')
		return reply_result(message, FS_ERR_NO_DEVICE);
	if (request.type[0] != 'f')
		return reply_result(message, EFS_ERR_INVALID);
	if (string_equal(request.mode, "r"))
		flags = FS_OPEN_READ;
	else if (string_equal(request.mode, "w"))
		flags = FS_OPEN_WRITE, create = 1;
	else if (string_equal(request.mode, "rw"))
		flags = FS_OPEN_READ | FS_OPEN_WRITE;
	else
		return reply_result(message, EFS_ERR_INVALID);
	if (message_string(path, sizeof(path), (const uint8_t *)request.addr,
					   sizeof(request.addr)) < 0)
		return reply_result(message, EFS_ERR_INVALID);
	if ((result = normalize_path(message->source, path, path)) < 0)
		return reply_result(message, result);
	if ((result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if (!has_available_fd())
		return reply_result(message, FS_ERR_TOO_MANY_FILES);

	result = efs_stat(&filesystem, path, 1, &info);
	if (result == EFS_ERR_NOT_FOUND && create) {
		if ((result = check_parent(level, path)) < 0)
			return reply_result(message, result);
		if ((result = make_attributes(level, 0u, &attributes)) < 0)
			return reply_result(message, result);
		result = efs_create(&filesystem, path, EFS_TYPE_FILE, attributes,
							&inode);
		if (result < 0)
			return reply_result(message, result);
		result = efs_stat(&filesystem, path, 1, &info);
	}
	if (result < 0)
		return reply_result(message, result);
	if (info.type != EFS_TYPE_FILE)
		return reply_result(message, info.type == EFS_TYPE_DIRECTORY ?
							EFS_ERR_IS_DIR : EFS_ERR_NOT_FILE);
	if ((result = access_allowed(level, &info, (flags & FS_OPEN_WRITE) != 0)) < 0)
		return reply_result(message, result);
	if ((result = efs_open_path(&filesystem, path, 1, &inode)) < 0)
		return reply_result(message, result);
	if (request.mode[0] == 'w' &&
		(result = efs_truncate(&filesystem, inode, 0u)) < 0)
		return reply_result(message, result);

	int fid = allocate_fd(message->source, &fd);
	if (fid < 0)
		return reply_result(message, fid);
	fd->inode = inode;
	fd->flags = (uint32_t)flags;
	if (copy_path_to_fd(fd, path) < 0) {
		clear_bytes(fd, sizeof(*fd));
		return reply_result(message, EFS_ERR_NAME_TOO_LONG);
	}
	return reply_result(message, fid);
}

static int handle_close(const ipc_message_t *message, int directory_only)
{
	int32_t fid;
	fs_fd_t *fd;
	if (directory_only) {
		if (message->size != sizeof(fid))
			return reply_result(message, EFS_ERR_INVALID);
		copy_bytes(&fid, message->data, sizeof(fid));
	} else {
		fs_file_request_t request;
		if (message->size != sizeof(request))
			return reply_result(message, EFS_ERR_INVALID);
		copy_bytes(&request, message->data, sizeof(request));
		if (!field_is(request.type, sizeof(request.type), "f"))
			return reply_result(message, EFS_ERR_INVALID);
		fid = request.fid;
	}
	fd = get_fd(message->source, fid);
	if (!fd || fd->is_directory != (uint32_t)directory_only)
		return reply_result(message, FS_ERR_BAD_FD);
	clear_bytes(fd, sizeof(*fd));
	return reply_result(message, EFS_OK);
}

static int handle_read(const ipc_message_t *message)
{
	fs_io_request_t request;
	fs_fd_t *fd;
	uint8_t data[FS_READ_MAX];
	int32_t result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if (!field_is(request.type, sizeof(request.type), "f"))
		return reply_result(message, EFS_ERR_INVALID);
	fd = get_fd(message->source, request.fid);
	if (!fd || fd->is_directory)
		return reply_result(message, FS_ERR_BAD_FD);
	if (!(fd->flags & FS_OPEN_READ))
		return reply_result(message, FS_ERR_PERMISSION);
	if (request.count > sizeof(data))
		return reply_result(message, EFS_ERR_TOO_LARGE);
	result = efs_read_at(&filesystem, fd->inode, data,
						 (uint32_t)request.count, fd->offset);
	if (result < 0)
		return reply_result(message, result);
	fd->offset += (uint32_t)result;
	return send_reply(message, result, data, (uint32_t)result);
}

static int handle_write(const ipc_message_t *message)
{
	fs_io_request_t request;
	fs_fd_t *fd;
	int32_t result;
	if (message->size < sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if (!field_is(request.type, sizeof(request.type), "f"))
		return reply_result(message, EFS_ERR_INVALID);
	fd = get_fd(message->source, request.fid);
	if (!fd || fd->is_directory)
		return reply_result(message, FS_ERR_BAD_FD);
	if (!(fd->flags & FS_OPEN_WRITE))
		return reply_result(message, FS_ERR_PERMISSION);
	if (request.count != message->size - sizeof(request) ||
		request.count > FS_WRITE_MAX)
		return reply_result(message, EFS_ERR_INVALID);
	result = efs_write_at(&filesystem, fd->inode,
						  message->data + sizeof(request),
						  (uint32_t)request.count, fd->offset);
	if (result < 0)
		return reply_result(message, result);
	fd->offset += (uint32_t)result;
	return reply_result(message, result);
}

static int handle_seek(const ipc_message_t *message)
{
	fs_seek_request_t request;
	fs_fd_t *fd;
	efs_stat_t info;
	int64_t base, position;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if (!field_is(request.type, sizeof(request.type), "f"))
		return reply_result(message, EFS_ERR_INVALID);
	fd = get_fd(message->source, request.fid);
	if (!fd || fd->is_directory)
		return reply_result(message, FS_ERR_BAD_FD);
	switch (request.whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = (int64_t)fd->offset;
		break;
	case SEEK_END: {
		int result = efs_stat(&filesystem, fd->path, 1, &info);
		if (result < 0)
			return reply_result(message, result);
		base = (int64_t)info.size;
		break;
	}
	default:
		return reply_result(message, EFS_ERR_INVALID);
	}
	if ((request.offset > 0 && base > INT64_MAX - request.offset) ||
		(request.offset < 0 && request.offset < -base))
		return reply_result(message, EFS_ERR_INVALID);
	position = base + request.offset;
	if (position < 0 || (uint64_t)position > EFS_MAX_FILE_SIZE)
		return reply_result(message, EFS_ERR_INVALID);
	fd->offset = (uint64_t)position;
	return reply_result(message, position);
}

static int handle_pipe(const ipc_message_t *message)
{
	if (message->size != sizeof(int32_t))
		return reply_result(message, EFS_ERR_INVALID);
	return reply_result(message, FS_ERR_NOT_SUPPORTED);
}

static int handle_godir(const ipc_message_t *message)
{
	fs_path_request_t request;
	char path[EFS_MAX_PATH];
	efs_stat_t info;
	uint32_t level;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_request_path(message->source, &request, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_existing(level, path, 1, 0, &info)) < 0)
		return reply_result(message, result);
	if (info.type != EFS_TYPE_DIRECTORY)
		return reply_result(message, EFS_ERR_NOT_DIR);
	fs_client_t *client = get_client(message->source, 1);
	if (!client)
		return reply_result(message, FS_ERR_TOO_MANY_FILES);
	uint32_t length = string_length(path, sizeof(client->cwd));
	copy_bytes(client->cwd, path, length + 1u);
	return reply_result(message, EFS_OK);
}

static int handle_godir_by_fd(const ipc_message_t *message)
{
	int32_t fid;
	fs_fd_t *fd;
	fs_client_t *client;
	if (message->size != sizeof(fid))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&fid, message->data, sizeof(fid));
	fd = get_fd(message->source, fid);
	if (!fd || !fd->is_directory)
		return reply_result(message, FS_ERR_BAD_FD);
	client = get_client(message->source, 1);
	if (!client)
		return reply_result(message, FS_ERR_TOO_MANY_FILES);
	copy_bytes(client->cwd, fd->path,
			   string_length(fd->path, EFS_MAX_PATH) + 1u);
	return reply_result(message, EFS_OK);
}

static int handle_getwd(const ipc_message_t *message)
{
	fs_capacity_request_t request;
	fs_client_t *client;
	uint32_t length;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	client = get_client(message->source, 1);
	if (!client)
		return reply_result(message, FS_ERR_TOO_MANY_FILES);
	length = string_length(client->cwd, EFS_MAX_PATH);
	if (request.capacity < length + 1u)
		return reply_result(message, EFS_ERR_RANGE);
	return send_reply(message, EFS_OK, client->cwd, length + 1u);
}

static int handle_cpfid(const ipc_message_t *message)
{
	int32_t requested;
	fs_fd_t *source, *target;
	int new_fid;
	if (message->size != sizeof(requested))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&requested, message->data, sizeof(requested));
	source = get_fd(message->source, requested);
	if (!source)
		return reply_result(message, FS_ERR_BAD_FD);
	new_fid = allocate_fd(message->source, &target);
	if (new_fid < 0)
		return reply_result(message, new_fid);
	uint32_t owner = target->owner;
	*target = *source;
	target->owner = owner;
	target->used = 1u;
	return reply_result(message, new_fid);
}

static int handle_cpfid2(const ipc_message_t *message)
{
	fs_fd_pair_request_t request;
	fs_fd_t *source, *target;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	source = get_fd(message->source, request.first);
	if (!source || request.second < 0 ||
		(uint32_t)request.second >= FS_MAX_FDS)
		return reply_result(message, FS_ERR_BAD_FD);
	target = &descriptors[(uint32_t)request.second];
	if (target->used && target->owner != message->source)
		return reply_result(message, FS_ERR_BAD_FD);
	uint32_t owner = message->source;
	*target = *source;
	target->owner = owner;
	target->used = 1u;
	return reply_result(message, EFS_OK);
}

static int handle_set_flags(const ipc_message_t *message)
{
	fs_fd_pair_request_t request;
	fs_fd_t *fd;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if (request.second < 0)
		return reply_result(message, EFS_ERR_INVALID);
	fd = get_fd(message->source, request.first);
	if (!fd)
		return reply_result(message, FS_ERR_BAD_FD);
	fd->status_flags = (uint32_t)request.second;
	return reply_result(message, EFS_OK);
}

static int handle_umask(const ipc_message_t *message)
{
	int32_t requested;
	fs_client_t *client;
	int32_t old;
	if (message->size != sizeof(requested))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&requested, message->data, sizeof(requested));
	client = get_client(message->source, 1);
	if (!client)
		return reply_result(message, FS_ERR_TOO_MANY_FILES);
	old = client->umask_value;
	client->umask_value = requested & 0777;
	return reply_result(message, old);
}

static int handle_stat(const ipc_message_t *message)
{
	fs_path_request_t request;
	char path[EFS_MAX_PATH];
	efs_stat_t info;
	struct stat output;
	uint32_t level;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_request_path(message->source, &request, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_existing(level, path, 1, 0, &info)) < 0)
		return reply_result(message, result);
	clear_bytes(&output, sizeof(output));
	output.st_size = (size_t)info.size;
	output.st_attr_mask = info.attr;
	return send_reply(message, EFS_OK, &output, sizeof(output));
}

static int handle_mkdir(const ipc_message_t *message)
{
	fs_path_value_request_t request;
	char path[EFS_MAX_PATH];
	uint32_t level, attributes;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_path(message->source, request.path, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_parent(level, path)) < 0 ||
		(result = make_attributes(level, request.value, &attributes)) < 0)
		return reply_result(message, result);
	return reply_result(message,
						efs_mkdir(&filesystem, path, attributes, 0));
}

static int handle_rmdir(const ipc_message_t *message)
{
	fs_path_request_t request;
	char path[EFS_MAX_PATH];
	efs_stat_t info;
	uint32_t level;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_request_path(message->source, &request, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_existing(level, path, 0, 1, &info)) < 0)
		return reply_result(message, result);
	return reply_result(message, efs_rmdir(&filesystem, path));
}

static int handle_opendir(const ipc_message_t *message)
{
	fs_path_request_t request;
	char path[EFS_MAX_PATH];
	efs_stat_t info;
	fs_fd_t *fd;
	uint32_t level, inode;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_request_path(message->source, &request, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_existing(level, path, 1, 0, &info)) < 0)
		return reply_result(message, result);
	if (info.type != EFS_TYPE_DIRECTORY)
		return reply_result(message, EFS_ERR_NOT_DIR);
	if ((result = efs_open_path(&filesystem, path, 1, &inode)) < 0)
		return reply_result(message, result);
	int fid = allocate_fd(message->source, &fd);
	if (fid < 0)
		return reply_result(message, fid);
	fd->inode = inode;
	fd->is_directory = 1u;
	if (copy_path_to_fd(fd, path) < 0) {
		clear_bytes(fd, sizeof(*fd));
		return reply_result(message, EFS_ERR_NAME_TOO_LONG);
	}
	return reply_result(message, fid);
}

static int handle_readdir(const ipc_message_t *message)
{
	int32_t fid;
	fs_fd_t *fd;
	uint32_t count = 0;
	efs_stat_t info;
	struct fs_dirent output;
	int result;
	if (message->size != sizeof(fid))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&fid, message->data, sizeof(fid));
	fd = get_fd(message->source, fid);
	if (!fd || !fd->is_directory)
		return reply_result(message, FS_ERR_BAD_FD);
	result = efs_list(&filesystem, fd->path, directory_entries,
					  FS_MAX_DIR_ENTRIES, &count);
	if (result < 0)
		return reply_result(message, result);
	if (fd->directory_index >= count)
		return reply_result(message, 0);
	clear_bytes(&output, sizeof(output));
	efs_dirent_t *entry = &directory_entries[fd->directory_index];
	uint32_t length = string_length(entry->name, sizeof(entry->name));
	if (length >= sizeof(output.d_name))
		return reply_result(message, EFS_ERR_CORRUPT);
	copy_bytes(output.d_name, entry->name, length + 1u);
	char child_path[EFS_MAX_PATH];
	uint32_t path_len = string_length(fd->path, EFS_MAX_PATH);
	if (path_len + length + 2u > sizeof(child_path))
		return reply_result(message, EFS_ERR_NAME_TOO_LONG);
	copy_bytes(child_path, fd->path, path_len);
	if (path_len > 1u)
		child_path[path_len++] = '/';
	copy_bytes(child_path + path_len, entry->name, length + 1u);
	result = efs_stat(&filesystem, child_path, 0, &info);
	if (result < 0)
		return reply_result(message, result);
	output.d_type = info.type;
	fd->directory_index++;
	return send_reply(message, 1, &output, sizeof(output));
}

static int handle_unlink(const ipc_message_t *message)
{
	fs_path_request_t request;
	char path[EFS_MAX_PATH];
	efs_stat_t info;
	uint32_t level;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_request_path(message->source, &request, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_existing(level, path, 0, 1, &info)) < 0)
		return reply_result(message, result);
	return reply_result(message, efs_unlink(&filesystem, path));
}

static int handle_rename(const ipc_message_t *message)
{
	fs_path_pair_request_t request;
	char old_path[EFS_MAX_PATH], new_path[EFS_MAX_PATH];
	char new_parent[EFS_MAX_PATH];
	efs_stat_t old_info;
	uint32_t level;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if (message_string(old_path, sizeof(old_path),
					   (const uint8_t *)request.oldpath,
					   sizeof(request.oldpath)) < 0 ||
		message_string(new_path, sizeof(new_path),
					   (const uint8_t *)request.newpath,
					   sizeof(request.newpath)) < 0)
		return reply_result(message, EFS_ERR_INVALID);
	if ((result = normalize_path(message->source, old_path, old_path)) < 0 ||
		(result = normalize_path(message->source, new_path, new_path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_existing(level, old_path, 0, 1, &old_info)) < 0 ||
		(result = parent_path(new_path, new_parent)) < 0)
		return reply_result(message, result);
	if (!string_equal(new_parent, "/")) {
		efs_stat_t parent_info;
		result = efs_stat(&filesystem, new_parent, 1, &parent_info);
		if (result < 0)
			return reply_result(message, result);
		if (parent_info.type != EFS_TYPE_DIRECTORY ||
			access_allowed(level, &parent_info, 1) < 0)
			return reply_result(message, FS_ERR_PERMISSION);
	} else if (level > LV_GENERAL) {
		return reply_result(message, FS_ERR_PERMISSION);
	}
	result = efs_rename(&filesystem, old_path, new_path);
	if (result < 0)
		return reply_result(message, result);
	for (uint32_t i = 0; i < FS_MAX_FDS; i++) {
		if (descriptors[i].used && descriptors[i].inode == old_info.inode)
			copy_path_to_fd(&descriptors[i], new_path);
	}
	uint32_t old_length = string_length(old_path, EFS_MAX_PATH);
	uint32_t new_length = string_length(new_path, EFS_MAX_PATH);
	for (uint32_t i = 0; i < FS_MAX_CLIENTS; i++) {
		fs_client_t *client = &clients[i];
		if (!client->thread_id)
			continue;
		uint32_t cwd_length = string_length(client->cwd, EFS_MAX_PATH);
		if (cwd_length < old_length ||
			!string_prefix_equal(client->cwd, old_path, old_length) ||
			(cwd_length > old_length && client->cwd[old_length] != '/'))
			continue;
		if (new_length + cwd_length - old_length >= EFS_MAX_PATH)
			continue;
		char updated[EFS_MAX_PATH];
		copy_bytes(updated, new_path, new_length);
		copy_bytes(updated + new_length, client->cwd + old_length,
				   cwd_length - old_length + 1u);
		copy_bytes(client->cwd, updated, new_length + cwd_length -
				   old_length + 1u);
	}
	return reply_result(message, EFS_OK);
}

static int handle_chmod(const ipc_message_t *message)
{
	fs_path_value_request_t request;
	char path[EFS_MAX_PATH];
	efs_stat_t info;
	efs_handle_t inode;
	uint32_t level, attr;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_path(message->source, request.path, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if (level != LV_HIGHEST)
		return reply_result(message, FS_ERR_PERMISSION);
	if ((result = efs_stat(&filesystem, path, 0, &info)) < 0 ||
		(result = efs_open_path(&filesystem, path, 0, &inode)) < 0)
		return reply_result(message, result);
	uint32_t max_level = (request.value >> ULA_CALLER_SHIFT) & 0xFFu;
	if (max_level > LV_GETTING)
		return reply_result(message, EFS_ERR_INVALID);
	if (max_level < ((info.attr >> ULA_CREATOR_SHIFT) & 0xFFu))
		return reply_result(message, EFS_ERR_INVALID);
	attr = (info.attr & 0xFF0000F0u) | (request.value & 0x00FFFF00u);
	return reply_result(message, efs_set_attr(&filesystem, inode, attr));
}

static int handle_chown(const ipc_message_t *message)
{
	fs_path_value_request_t request;
	char path[EFS_MAX_PATH];
	efs_stat_t info;
	efs_handle_t inode;
	uint32_t level, attr;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = normalize_path(message->source, request.path, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if (level != LV_HIGHEST)
		return reply_result(message, FS_ERR_PERMISSION);
	if (request.value > LV_GETTING)
		return reply_result(message, EFS_ERR_INVALID);
	if ((result = efs_stat(&filesystem, path, 0, &info)) < 0 ||
		(result = efs_open_path(&filesystem, path, 0, &inode)) < 0)
		return reply_result(message, result);
	uint32_t caller_level = (info.attr >> ULA_CALLER_SHIFT) & 0xFFu;
	if (caller_level < request.value)
		caller_level = request.value;
	attr = (info.attr & 0x00FFFFFFu) |
		(request.value << ULA_CREATOR_SHIFT) |
		(caller_level << ULA_CALLER_SHIFT);
	return reply_result(message, efs_set_attr(&filesystem, inode, attr));
}

static int handle_symlink(const ipc_message_t *message)
{
	fs_symlink_request_t request;
	char target[EFS_MAX_PATH], linkpath[EFS_MAX_PATH];
	uint32_t level, attributes;
	efs_handle_t handle;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if (message_string(target, sizeof(target), (const uint8_t *)request.target,
					   sizeof(request.target)) < 0 ||
		message_string(linkpath, sizeof(linkpath),
					   (const uint8_t *)request.linkpath,
					   sizeof(request.linkpath)) < 0)
		return reply_result(message, EFS_ERR_INVALID);
	if ((result = normalize_path(message->source, linkpath, linkpath)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_parent(level, linkpath)) < 0 ||
		(result = make_attributes(level, 0u, &attributes)) < 0)
		return reply_result(message, result);
	if (target[0] != '/')
		return reply_result(message, EFS_ERR_INVALID);
	result = efs_symlink(&filesystem, target, linkpath, &handle);
	if (result < 0)
		return reply_result(message, result);
	result = efs_set_attr(&filesystem, handle, attributes);
	if (result < 0) {
		(void)efs_unlink(&filesystem, linkpath);
		return reply_result(message, result);
	}
	return reply_result(message, EFS_OK);
}

static int handle_readlink(const ipc_message_t *message)
{
	fs_readlink_request_t request;
	char path[EFS_MAX_PATH], target[EFS_MAX_PATH];
	efs_stat_t info;
	uint32_t level, capacity;
	int result;
	if (message->size != sizeof(request))
		return reply_result(message, EFS_ERR_INVALID);
	copy_bytes(&request, message->data, sizeof(request));
	if ((result = message_string(path, sizeof(path),
								(const uint8_t *)request.path,
								sizeof(request.path))) < 0 ||
		(result = normalize_path(message->source, path, path)) < 0 ||
		(result = query_caller_level(message->source, &level)) < 0)
		return reply_result(message, result);
	if ((result = check_existing(level, path, 0, 0, &info)) < 0)
		return reply_result(message, result);
	capacity = request.capacity > sizeof(target) ?
		(uint32_t)sizeof(target) : (uint32_t)request.capacity;
	if (capacity == 0u)
		return reply_result(message, EFS_ERR_RANGE);
	result = efs_readlink(&filesystem, path, target, capacity);
	if (result < 0)
		return reply_result(message, result);
	return send_reply(message, result, target, (uint32_t)result + 1u);
}

static int handle_message(const ipc_message_t *message)
{
	switch (message->type) {
	case FS_CMD_OPEN:
		return handle_open(message);
	case FS_CMD_CLOSE:
		return handle_close(message, 0);
	case FS_CMD_READ:
		return handle_read(message);
	case FS_CMD_WRITE:
		return handle_write(message);
	case FS_CMD_SEEK:
		return handle_seek(message);
	case FS_CMD_PIPE:
		return handle_pipe(message);
	case FS_CMD_GODIR:
		return handle_godir(message);
	case FS_CMD_GODIRF:
		return handle_godir_by_fd(message);
	case FS_CMD_GETWD:
		return handle_getwd(message);
	case FS_CMD_CPFID:
		return handle_cpfid(message);
	case FS_CMD_CPFID2:
		return handle_cpfid2(message);
	case FS_CMD_SETFLAGS:
		return handle_set_flags(message);
	case FS_CMD_UMASK:
		return handle_umask(message);
	case FS_CMD_STAT:
		return handle_stat(message);
	case FS_CMD_MKDIR:
		return handle_mkdir(message);
	case FS_CMD_RMDIR:
		return handle_rmdir(message);
	case FS_CMD_OPENDIR:
		return handle_opendir(message);
	case FS_CMD_READDIR:
		return handle_readdir(message);
	case FS_CMD_CLOSEDIR:
		return handle_close(message, 1);
	case FS_CMD_UNLINK:
		return handle_unlink(message);
	case FS_CMD_RENAME:
		return handle_rename(message);
	case FS_CMD_CHMOD:
		return handle_chmod(message);
	case FS_CMD_CHOWN:
		return handle_chown(message);
	case FS_CMD_SYMLINK:
		return handle_symlink(message);
	case FS_CMD_READLINK:
		return handle_readlink(message);
	default:
		return reply_result(message, FS_ERR_NOT_SUPPORTED);
	}
}

static int mount_or_format(void)
{
	efs_block_device_t device = {
		.context = 0,
		.block_count = disk_sector_count,
		.read = disk_read,
		.write = disk_write
	};
	int result = efs_mount_device(&filesystem, &device);
	if (result == EFS_OK)
		return EFS_OK;
	if (result != EFS_ERR_CORRUPT)
		return result;

	uint8_t superblock[EFS_SECTOR_SIZE];
	if (disk_read(0, 0, superblock) < 0)
		return EFS_ERR_IO;
	for (uint32_t i = 0; i < sizeof(EFS_MAGIC) - 1u; i++)
		if (superblock[i] == (uint8_t)EFS_MAGIC[i])
			continue;
		else
			goto format;
	return EFS_ERR_CORRUPT;

format: {
		uint32_t inode_count = disk_sector_count / 16u;
		if (inode_count > EFS_MAX_INODES)
			inode_count = EFS_MAX_INODES;
		if (inode_count < 2u)
			inode_count = 2u;
		result = efs_format(&device, inode_count);
		if (result < 0)
			return result;
		return efs_mount_device(&filesystem, &device);
	}
}

static int ata_get_capacity(void)
{
	ata_info_reply_t info;
	ipc_message_t reply;
	uint32_t sequence = allocate_sequence();
	if (ipc_send_msg(ATA_MSG_INFO, sequence, ata_thread_id, 0u, 0) != 0)
		return EFS_ERR_IO;
	if (receive_matching(ATA_MSG_INFO_REPLY, ata_thread_id, sequence,
						 &reply) < 0 ||
		reply.size != sizeof(info))
		return EFS_ERR_IO;
	copy_bytes(&info, reply.data, sizeof(info));
	if (info.result < 0)
		return info.result;
	if (info.sector_count == 0u ||
		info.sector_count > ATA_LBA28_MAX + 1u)
		return EFS_ERR_CORRUPT;
	disk_sector_count = info.sector_count;
	return EFS_OK;
}

static int send_ready(uint32_t type)
{
	uint32_t service_id = SERVICE_FILE_SYSTEM;
	return ipc_send_msg(type, 0u, INIT_SERVICE_THREAD_ID,
						sizeof(service_id), &service_id);
}

int fs_server_run(void)
{
	int result = lookup_service(SERVICE_ATA_BLOCK, &ata_thread_id);
	if (result < 0)
		return result;
	if ((result = ata_get_capacity()) < 0)
		return result;
	if ((result = mount_or_format()) < 0)
		return result;
	if (send_ready(MSG_SERVICE_READY) != 0)
		return EFS_ERR_IO;

	for (;;) {
		if (receive_message(&receive_buffer) != 0)
			return EFS_ERR_IO;
		if (receive_buffer.size > sizeof(receive_buffer.data))
			continue;
		if (handle_message(&receive_buffer) != 0)
			return EFS_ERR_IO;
	}
}
