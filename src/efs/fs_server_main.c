#include "efs/fs_server.h"

#include <eclib/service_ids.h>
#include <eclib/service_protocol.h>
#include <slfd.h>

static void report_failure(void)
{
	uint32_t service_id = SERVICE_FILE_SYSTEM;
	(void)ipc_send_msg(MSG_SERVICE_FAILED, 0u, INIT_SERVICE_THREAD_ID,
					   sizeof(service_id), &service_id);
}

void fs_service_main(void)
{
	if (fs_server_run() < 0)
		report_failure();
	for (;;)
		;
}

__attribute__((section(".text.entry"), naked))
void _start(void)
{
	__asm__ volatile(
		"mov $0xB00000, %rsp\n\t"
		"call fs_service_main\n\t"
		"ud2\n\t");
}
