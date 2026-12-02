/*
 * d2sgpu-hello: first iOS userspace program to drive the Note 10+ Mali-G76
 * through the D2SGPU kernel service (release kernel v0.1.0).
 *
 * D2SGPU user-client interface, recovered from the compiled kernel
 * (D2SGPUUserClient::externalMethod). Selector: scalar in -> scalar out.
 *   0 info          -, struct out >= 40 bytes
 *   1 create        (size, flags<=3) -> (handle, gpu_va, size)     buffer, page rounded
 *                   flags bit 0 = GPU may write (else read-only PTE 0x241 vs 0x2c1),
 *                   bit 1 = GPU may not execute (PTE bit 54)
 *   2 destroy       (handle)
 *   3 submit        (slot 0..2, chain_va, timeout_us) -> (rc, r0, r1, r2, r3, r4)  synchronous
 *   4 log           struct in: text, printed by IOLog in the kernel log
 *   5 submit_async  (slot, chain_va) + struct in u32 handles[] -> (seq)
 *   6 wait_seq      (seq, timeout_us) -> (rc, r0, r1, r2, done_seq)
 *   7 wait_buf      (handle, timeout_us) -> (rc)
 *   8 import        (IOSurface id, flags) -> (handle, gpu_va, size)
 *   9 read_regs     struct in u32 offsets[] -> struct out u32 values[]
 *  10 flush         (handle)                CPU cache maintenance for a buffer
 * IOConnectMapMemory64(type = handle) maps a buffer into this process.
 *
 * The test: open, info, read a few GPU registers, create a buffer, map it,
 * write a WRITE_VALUE job (same descriptor the loader probe ran on this
 * phone), run it synchronously, then again asynchronously, and check that
 * the GPU wrote the values. Every result line also goes to the kernel log
 * (selector 4), so ios-port/kernel-log.sh shows it.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach.h>
#include <CoreFoundation/CoreFoundation.h>

typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector,
    const uint64_t *input, uint32_t inputCnt, const void *inputStruct, size_t inputStructCnt,
    uint64_t *output, uint32_t *outputCnt, void *outputStruct, size_t *outputStructCnt);
extern kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
    mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);
#define kIOMapAnywhere 0x00000001

enum { SEL_INFO, SEL_CREATE, SEL_DESTROY, SEL_SUBMIT, SEL_LOG, SEL_SUBMIT_ASYNC,
       SEL_WAIT_SEQ, SEL_WAIT_BUF, SEL_IMPORT, SEL_READ_REGS, SEL_FLUSH };

static io_connect_t conn;

static void
say(const char *fmt, ...)
{
	char buf[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	kern_return_t lk = -1;
	if (conn) {
		lk = IOConnectCallMethod(conn, SEL_LOG, NULL, 0, buf, strlen(buf) + 1, NULL, NULL, NULL, NULL);
	}
	/* stdout is /dev/console (launchd job), which the kernel's persistent log keeps too */
	printf("%s [log kr %#x]\n", buf, lk);
	fflush(stdout);
}

static kern_return_t
call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
	uint32_t n = nout;
	return IOConnectCallMethod(conn, sel, in, nin, NULL, 0, out, out ? &n : NULL, NULL, NULL);
}

/* WRITE_VALUE job (Bifrost v7 job header + payload), as in shim/d2s/gpu_probe.c */
static void
write_value_job(volatile uint32_t *job, uint64_t result_va, uint32_t value)
{
	for (int i = 0; i < 64; i++) {
		job[i] = 0;
	}
	job[4] = 1u | 2u << 1 | 1u << 16;      /* is_64b, type 2 = WRITE_VALUE, index 1 */
	job[8] = (uint32_t)result_va;
	job[9] = (uint32_t)(result_va >> 32);
	job[10] = 6;                            /* Immediate 32 */
	job[12] = value;
	job[13] = 0;
}

int
main(void)
{
	io_service_t svc = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("D2S HELLO: start, waiting 30 s for the boot to settle\n");
	sleep(30);
	for (int i = 0; i < 120 && !svc; i++) {
		svc = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("D2SGPU"));
		if (!svc) {
			sleep(1);
		}
	}
	if (!svc) {
		printf("d2sgpu-hello: no D2SGPU service\n");
		return 1;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS) {
		printf("d2sgpu-hello: IOServiceOpen failed %#x\n", kr);
		conn = 0;
		return 1;
	}
	say("D2S HELLO: userspace opened D2SGPU");

	uint32_t info[16] = {0};
	size_t isz = sizeof(info);
	kr = IOConnectCallMethod(conn, SEL_INFO, NULL, 0, NULL, 0, NULL, NULL, info, &isz);
	say("D2S HELLO: info kr %#x size %zu: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
	    kr, isz, info[0], info[1], info[2], info[3], info[4], info[5], info[6], info[7], info[8], info[9]);

	uint32_t regs_in[4] = { 0x000 /* GPU_ID */, 0x100 /* SHADER_PRESENT */, 0x034 /* GPU_STATUS */, 0x140 /* SHADER_READY */ };
	uint32_t regs_out[4] = {0};
	size_t rsz = sizeof(regs_out);
	kr = IOConnectCallMethod(conn, SEL_READ_REGS, NULL, 0, regs_in, sizeof(regs_in), NULL, NULL, regs_out, &rsz);
	say("D2S HELLO: regs kr %#x: GPU_ID %08x SHADER_PRESENT %08x GPU_STATUS %08x SHADER_READY %08x",
	    kr, regs_out[0], regs_out[1], regs_out[2], regs_out[3]);

	uint64_t in[3], out[6];
	in[0] = 0x4000; in[1] = 1;            /* GPU-writable: the job stores its result here */
	kr = call(SEL_CREATE, in, 2, out, 3);
	uint32_t handle = (uint32_t)out[0];
	uint64_t va = out[1], size = out[2];
	say("D2S HELLO: create kr %#x handle %u gpu_va %#llx size %#llx", kr, handle, va, size);
	if (kr != KERN_SUCCESS || !handle) {
		goto done;
	}
	mach_vm_address_t addr = 0;
	mach_vm_size_t msz = 0;
	kr = IOConnectMapMemory64(conn, handle, mach_task_self(), &addr, &msz, kIOMapAnywhere);
	say("D2S HELLO: map kr %#x at %#llx size %#llx", kr, (unsigned long long)addr, (unsigned long long)msz);
	if (kr != KERN_SUCCESS || !addr) {
		goto done;
	}
	volatile uint32_t *job = (volatile uint32_t *)addr;
	volatile uint32_t *result = (volatile uint32_t *)(addr + 0x100);

	/* 1: synchronous */
	write_value_job(job, va + 0x100, 0xC0DE0001u);
	*result = 0x11111111u;
	in[0] = handle; (void)call(SEL_FLUSH, in, 1, NULL, 0);
	in[0] = 0; in[1] = va; in[2] = 1000000;
	memset(out, 0, sizeof(out));
	kr = call(SEL_SUBMIT, in, 3, out, 6);
	in[0] = handle; (void)call(SEL_FLUSH, in, 1, NULL, 0);
	uint32_t got = *result;
	say("D2S HELLO: sync submit kr %#x rc %lld out %#llx %#llx %#llx %#llx %#llx, result %#x -> %s",
	    kr, (long long)out[0], out[1], out[2], out[3], out[4], out[5], got,
	    got == 0xC0DE0001u ? "OK" : "FAIL");

	/* 2: asynchronous, with the buffer in the job's handle list */
	write_value_job(job, va + 0x100, 0xC0DE0002u);
	*result = 0x22222222u;
	in[0] = handle; (void)call(SEL_FLUSH, in, 1, NULL, 0);
	uint32_t handles[1] = { handle };
	uint64_t seq = 0;
	uint32_t nseq = 1;
	in[0] = 0; in[1] = va;
	kr = IOConnectCallMethod(conn, SEL_SUBMIT_ASYNC, in, 2, handles, sizeof(handles), &seq, &nseq, NULL, NULL);
	uint64_t win[2] = { seq, 1000000 }, wout[5] = {0};
	kern_return_t kw = call(SEL_WAIT_SEQ, win, 2, wout, 5);
	in[0] = handle; (void)call(SEL_FLUSH, in, 1, NULL, 0);
	got = *result;
	say("D2S HELLO: async submit kr %#x seq %llu, wait kr %#x rc %lld done %llu, result %#x -> %s",
	    kr, seq, kw, (long long)wout[0], wout[4], got, got == 0xC0DE0002u ? "OK" : "FAIL");

	in[0] = handle; (void)call(SEL_DESTROY, in, 1, NULL, 0);
done:
	say("D2S HELLO: finished");
	IOServiceClose(conn);
	return 0;
}
