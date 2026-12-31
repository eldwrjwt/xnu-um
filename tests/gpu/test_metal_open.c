/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise the actual guest connection code with a display pipe and a separate gpu0. */
#include <assert.h>
#define getenv test_getenv
#define syslog test_syslog
#include "../../drivers/UMMetal/bundle/umtl_chan.c"

enum { display = 10, render = 20, old_service = 30 };
static bool published, legacy;
static unsigned lookups, opens, releases;
mach_port_t mach_task_self_ = 17;
FILE *__stderrp;
char *test_getenv(const char *key) { (void)key; return NULL; }
const char *getprogname(void) { return "test_metal_open"; }
void test_syslog(int level, const char *fmt, ...) { (void)level; (void)fmt; }

kern_return_t IOObjectGetClass(io_object_t service, char name[128])
{
	snprintf(name, 128, "%s", service == display ? "UMIAF2Probe" : "UMGPUAccelerator");
	return 0;
}

CFDictionaryRef IOServiceMatching(const char *name)
{
	assert(!strcmp(name, "UMGPUAccelerator"));
	return (CFDictionaryRef)name;
}

io_service_t IOServiceGetMatchingService(mach_port_t main_port, CFDictionaryRef match)
{
	assert(!main_port && match);
	lookups++;
	return published ? render : 0;
}

kern_return_t IOObjectRelease(io_object_t service)
{
	assert(service == render);
	releases++;
	return 0;
}

kern_return_t IOServiceOpen(io_service_t service, mach_port_t task, uint32_t type, io_connect_t *conn)
{
	assert(service != display && task == mach_task_self());
	assert(type == kUMGPUOpenTypeMTL || type == UMGPU_SLOT_CLASS_MTL);
	opens++;
	if (service != render || type != (legacy ? UMGPU_SLOT_CLASS_MTL : kUMGPUOpenTypeMTL))
		return -1;
	*conn = 19;
	return 0;
}

int main(void)
{
	const char *why = NULL;
	io_connect_t conn = 0;
	assert(open_render_connection(display, &conn, &why) != 0);
	assert(!conn && why && lookups == 1 && !opens && !releases);

	published = true;
	assert(open_render_connection(display, &conn, &why) == 0 && conn == 19);
	assert(lookups == 2 && opens == 1 && releases == 1);

	assert(open_render_connection(render, &conn, &why) == 0);
	assert(lookups == 2 && opens == 2 && releases == 1);
	legacy = true;
	assert(open_render_connection(render, &conn, &why) == 0);
	assert(lookups == 2 && opens == 4 && releases == 1);
	assert(open_render_connection(old_service, &conn, &why) == 0);
	assert(lookups == 3 && opens == 8 && releases == 2);
	return 0;
}
