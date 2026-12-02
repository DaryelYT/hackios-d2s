/*
 * libdrm stand-in for Mesa's Panfrost on the Galaxy Note 10+ (d2s) iOS port.
 *
 * Mesa's Panfrost driver talks to the Linux panfrost DRM driver through
 * libdrm. On this phone the GPU belongs to the D2SGPU IOKit service of the
 * d2s v0.1.0 kernel, so this library answers the panfrost ioctls with
 * D2SGPU user-client calls. It exports the same entry points as the Galaxy
 * S7 port's gpu/mesa/herodrm.c (nicholas2fma/ios-a5xelte), so that port's
 * Mesa patches (patch-mesa.py, hero_hw.c, osmesa-test.c) build unchanged on
 * top of it; the implementation below is written for D2SGPU.
 *
 * D2SGPU user client (recovered from the compiled kernel):
 *   0 info -> struct          1 create(size, flags) -> handle, gpu_va, size
 *   2 destroy(handle)         3 submit(slot, jc, timeout_us) -> rc, ...   (synchronous)
 *   4 log(struct text)        5 submit_async(slot, jc) + u32 handles[] -> seq
 *   6 wait_seq(seq, timeout_us) -> rc, ..., done_seq
 *   7 wait_buf(handle, timeout_us) -> rc
 *   8 import(IOSurface id, flags) -> handle, gpu_va, size
 *   9 read_regs(u32 offsets[]) -> u32 values[]
 *  10 flush(handle)           CPU cache maintenance of one buffer
 *   IOConnectMapMemory64(memoryType = handle) maps a buffer into the process.
 * create flags: bit 0 = GPU may write, bit 1 = GPU may not execute.
 *
 * Every SUBMIT waits for its job chain before returning, so a BO is idle
 * whenever no SUBMIT is running and every syncobj is always signaled.
 *
 * Environment: D2SDRM_HEAP_MB caps the tiler heap BO (default 32),
 * D2SDRM_DEBUG=1 logs every ioctl to the kernel log.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <xf86drm.h>
#include "drm-uapi/panfrost_drm.h"

#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>

typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector,
    const uint64_t *input, uint32_t inputCnt, const void *inputStruct, size_t inputStructCnt,
    uint64_t *output, uint32_t *outputCnt, void *outputStruct, size_t *outputStructCnt);
extern kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
    mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);
extern kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
    mach_vm_address_t atAddress);
#define kIOMapAnywhere 0x00000001

#define EXPORT __attribute__((visibility("default")))

enum { SEL_INFO, SEL_CREATE, SEL_DESTROY, SEL_SUBMIT, SEL_LOG, SEL_SUBMIT_ASYNC,
       SEL_WAIT_SEQ, SEL_WAIT_BUF, SEL_IMPORT, SEL_READ_REGS, SEL_FLUSH };

#define D2S_FLAG_GPU_WRITE  1u
#define D2S_FLAG_NOEXEC     2u
#define MAX_BOS             1024        /* the kernel's handle table */
#define MAX_PRIME           128
#define MAX_ASYNC_HANDLES   256         /* struct input limit of submit_async */
#define TIMEOUT_US          2000000u

struct bo {
	uint64_t va, size;
	mach_vm_address_t cpu;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t conn;
static int debug = -1;
static struct bo bos[MAX_BOS + 1];
static struct { int fd; uint32_t handle; } primes[MAX_PRIME];

static int
fail(int e)
{
	errno = e;
	return -e;
}

static kern_return_t
call(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
	uint32_t n = nout;
	return IOConnectCallMethod(conn, sel, in, nin, NULL, 0, out, out ? &n : NULL, NULL, NULL);
}

EXPORT void
herodrm_log(const char *fmt, ...)
{
	char line[160];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	fprintf(stderr, "d2sdrm: %s\n", line);
	if (conn) {
		(void)IOConnectCallMethod(conn, SEL_LOG, NULL, 0, line, strlen(line) + 1, NULL, NULL, NULL, NULL);
	}
}

#define DBG(...) do { if (debug > 0) herodrm_log(__VA_ARGS__); } while (0)

static int
connect_gpu(void)
{
	if (conn) {
		return 0;
	}
	if (debug < 0) {
		const char *d = getenv("D2SDRM_DEBUG");
		debug = d && *d == '1';
	}
	io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("D2SGPU"));
	if (!svc) {
		return -1;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS) {
		conn = 0;
		return -1;
	}
	DBG("connected to D2SGPU");
	return 0;
}

static struct bo *
lookup(uint32_t handle)
{
	return handle && handle <= MAX_BOS && bos[handle].va ? &bos[handle] : NULL;
}

/* One 32-bit GPU register through selector 9; 0 if the kernel refuses it. */
static uint32_t
reg(uint32_t off)
{
	uint32_t in = off, out = 0;
	size_t osz = sizeof(out);
	if (IOConnectCallMethod(conn, SEL_READ_REGS, NULL, 0, &in, sizeof(in), NULL, NULL, &out, &osz)) {
		return 0;
	}
	return out;
}

/* Linux panfrost answers GET_PARAM from these registers (panfrost_gpu.c). */
static int
get_param(uint32_t param, uint64_t *value)
{
	uint32_t id;
	switch (param) {
	case DRM_PANFROST_PARAM_GPU_PROD_ID:     *value = reg(0x000) >> 16; return 0;
	case DRM_PANFROST_PARAM_GPU_REVISION:    *value = reg(0x000) & 0xffff; return 0;
	case DRM_PANFROST_PARAM_SHADER_PRESENT:  *value = (uint64_t)reg(0x104) << 32 | reg(0x100); return 0;
	case DRM_PANFROST_PARAM_TILER_PRESENT:   *value = (uint64_t)reg(0x114) << 32 | reg(0x110); return 0;
	case DRM_PANFROST_PARAM_L2_PRESENT:      *value = (uint64_t)reg(0x124) << 32 | reg(0x120); return 0;
	case DRM_PANFROST_PARAM_STACK_PRESENT:   *value = (uint64_t)reg(0xe04) << 32 | reg(0xe00); return 0;
	case DRM_PANFROST_PARAM_AS_PRESENT:      *value = reg(0x018); return 0;
	case DRM_PANFROST_PARAM_JS_PRESENT:      *value = reg(0x01c); return 0;
	case DRM_PANFROST_PARAM_L2_FEATURES:     *value = reg(0x004); return 0;
	case DRM_PANFROST_PARAM_CORE_FEATURES:   *value = reg(0x008); return 0;
	case DRM_PANFROST_PARAM_TILER_FEATURES:  *value = reg(0x00c); return 0;
	case DRM_PANFROST_PARAM_MEM_FEATURES:    *value = reg(0x010); return 0;
	case DRM_PANFROST_PARAM_MMU_FEATURES:    *value = reg(0x014); return 0;
	case DRM_PANFROST_PARAM_THREAD_FEATURES: *value = reg(0x0ac); return 0;
	case DRM_PANFROST_PARAM_MAX_THREADS:     *value = reg(0x0a0); return 0;
	case DRM_PANFROST_PARAM_THREAD_MAX_WORKGROUP_SZ: *value = reg(0x0a4); return 0;
	case DRM_PANFROST_PARAM_THREAD_MAX_BARRIER_SZ:   *value = reg(0x0a8); return 0;
	case DRM_PANFROST_PARAM_COHERENCY_FEATURES:      *value = reg(0x300); return 0;
	case DRM_PANFROST_PARAM_THREAD_TLS_ALLOC:        *value = reg(0x310); return 0;
	case DRM_PANFROST_PARAM_AFBC_FEATURES:           *value = reg(0x04c); return 0;
	case DRM_PANFROST_PARAM_NR_CORE_GROUPS:
		id = reg(0x120);
		*value = id ? (uint64_t)__builtin_popcount(id) : 1;
		return 0;
	default:
		break;
	}
	if (param >= DRM_PANFROST_PARAM_TEXTURE_FEATURES0 && param <= DRM_PANFROST_PARAM_TEXTURE_FEATURES3) {
		*value = reg(0x0b0 + 4 * (param - DRM_PANFROST_PARAM_TEXTURE_FEATURES0));
		return 0;
	}
	if (param >= DRM_PANFROST_PARAM_JS_FEATURES0 && param <= DRM_PANFROST_PARAM_JS_FEATURES15) {
		*value = reg(0x0c0 + 4 * (param - DRM_PANFROST_PARAM_JS_FEATURES0));
		return 0;
	}
	return -1;
}

static unsigned
heap_cap(void)
{
	const char *s = getenv("D2SDRM_HEAP_MB");
	unsigned mb = s ? (unsigned)atoi(s) : 32;
	return (mb ? mb : 32) << 20;
}

static int
create_bo(struct drm_panfrost_create_bo *req)
{
	uint64_t size = req->size;
	if ((req->flags & PANFROST_BO_HEAP) && size > heap_cap()) {
		size = heap_cap();
	}
	uint64_t in[2] = { size, D2S_FLAG_GPU_WRITE | ((req->flags & PANFROST_BO_NOEXEC) ? D2S_FLAG_NOEXEC : 0) };
	uint64_t out[3] = {0};
	kern_return_t kr = call(SEL_CREATE, in, 2, out, 3);
	if (kr || !out[0] || out[0] > MAX_BOS) {
		herodrm_log("CREATE_BO %llu bytes (flags %#x) failed: %#x",
		    (unsigned long long)size, req->flags, kr);
		return fail(ENOMEM);
	}
	req->handle = (uint32_t)out[0];
	req->offset = out[1];
	/* Mesa sizes the BO from this (pan_kmod_bo_init): a capped heap must be
	 * described to the tiler with its real size */
	req->size = (uint32_t)out[2];
	bos[out[0]] = (struct bo){ .va = out[1], .size = out[2] };
	DBG("CREATE_BO %u: %llu bytes at %#llx flags %#x", req->handle,
	    (unsigned long long)out[2], (unsigned long long)out[1], req->flags);
	return 0;
}

static int
free_bo(uint32_t handle)
{
	struct bo *bo = lookup(handle);
	if (!bo) {
		return fail(EINVAL);
	}
	if (bo->cpu) {
		(void)IOConnectUnmapMemory64(conn, handle, mach_task_self(), bo->cpu);
	}
	uint64_t in = handle;
	(void)call(SEL_DESTROY, &in, 1, NULL, 0);
	memset(bo, 0, sizeof(*bo));
	for (int i = 0; i < MAX_PRIME; i++) {
		if (primes[i].handle == handle) {
			close(primes[i].fd);
			primes[i].handle = 0;
		}
	}
	DBG("FREE_BO %u", handle);
	return 0;
}

static void
flush_bo(uint32_t handle)
{
	uint64_t in = handle;
	(void)call(SEL_FLUSH, &in, 1, NULL, 0);
}

static int
submit(struct drm_panfrost_submit *s)
{
	uint32_t slot = (s->requirements & PANFROST_JD_REQ_FS) ? 0 : 1;
	const uint32_t *handles = (const uint32_t *)(uintptr_t)s->bo_handles;
	uint32_t n = s->bo_handle_count;
	kern_return_t kr;
	int64_t rc;

	if (n && n <= MAX_ASYNC_HANDLES) {
		/* async + immediate wait: the kernel maintains caches only for the
		 * BOs this job names, instead of every BO of the process */
		uint64_t in[2] = { slot, s->jc }, seq = 0;
		uint32_t nseq = 1;
		kr = IOConnectCallMethod(conn, SEL_SUBMIT_ASYNC, in, 2, handles, (size_t)n * 4, &seq, &nseq, NULL, NULL);
		if (kr == KERN_SUCCESS) {
			uint64_t win[2] = { seq, TIMEOUT_US }, wout[5] = {0};
			kr = call(SEL_WAIT_SEQ, win, 2, wout, 5);
			rc = (int64_t)wout[0];
			for (uint32_t i = 0; i < n; i++) {
				flush_bo(handles[i]);
			}
			if (kr || rc) {
				herodrm_log("SUBMIT slot %u jc %#llx: wait kr %#x rc %lld (%#llx %#llx %#llx)",
				    slot, (unsigned long long)s->jc, kr, (long long)rc,
				    wout[1], wout[2], wout[3]);
			}
			DBG("SUBMIT slot %u jc %#llx, %u BOs, seq %llu", slot,
			    (unsigned long long)s->jc, n, (unsigned long long)seq);
			return 0;
		}
		herodrm_log("SUBMIT async refused (kr %#x), falling back to sync", kr);
	}
	uint64_t in[3] = { slot, s->jc, TIMEOUT_US }, out[6] = {0};
	kr = call(SEL_SUBMIT, in, 3, out, 6);
	rc = (int64_t)out[0];
	if (kr || rc) {
		herodrm_log("SUBMIT sync slot %u jc %#llx: kr %#x rc %lld (%#llx %#llx %#llx %#llx)",
		    slot, (unsigned long long)s->jc, kr, (long long)rc, out[1], out[2], out[3], out[4]);
	}
	/* Like Linux panfrost, a faulting job does not fail the ioctl. */
	return 0;
}

EXPORT int
drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)busid;
	(void)type;
	if (name && strcmp(name, "panfrost") != 0) {
		return fail(ENODEV);
	}
	pthread_mutex_lock(&lock);
	int r = connect_gpu();
	pthread_mutex_unlock(&lock);
	if (r) {
		return fail(ENODEV);
	}
	return open("/dev/null", O_RDWR | O_CLOEXEC);
}

EXPORT int
drmOpen(const char *name, const char *busid)
{
	return drmOpenWithType(name, busid, 0);
}

EXPORT int
drmClose(int fd)
{
	return close(fd);
}

EXPORT drmVersionPtr
drmGetVersion(int fd)
{
	(void)fd;
	drmVersionPtr v = calloc(1, sizeof(*v));
	if (!v) {
		return NULL;
	}
	/* 1.2: HEAP/NOEXEC BOs and MADVISE, no timestamp queries */
	v->version_major = 1;
	v->version_minor = 2;
	v->name = strdup("panfrost");
	v->name_len = 8;
	v->date = strdup("20261202");
	v->date_len = 8;
	v->desc = strdup("D2SGPU Mali-G76 MP12 (Galaxy Note 10+)");
	v->desc_len = (int)strlen(v->desc);
	return v;
}

EXPORT void
drmFreeVersion(drmVersionPtr v)
{
	if (!v) {
		return;
	}
	free(v->name);
	free(v->date);
	free(v->desc);
	free(v);
}

EXPORT int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	(void)capability;
	*value = 0;
	return 0;
}

EXPORT int
drmIoctl(int fd, unsigned long request, void *arg)
{
	(void)fd;
	int r = 0;
	pthread_mutex_lock(&lock);
	if (connect_gpu()) {
		pthread_mutex_unlock(&lock);
		return fail(ENODEV);
	}
	switch (request) {
	case DRM_IOCTL_PANFROST_GET_PARAM: {
		struct drm_panfrost_get_param *p = arg;
		uint64_t v = 0;
		if (get_param(p->param, &v)) {
			r = fail(EINVAL);
		} else {
			p->value = v;
			DBG("GET_PARAM %u = %#llx", p->param, (unsigned long long)v);
		}
		break;
	}
	case DRM_IOCTL_PANFROST_CREATE_BO:
		r = create_bo(arg);
		break;
	case DRM_IOCTL_GEM_CLOSE:
		r = free_bo(((struct drm_gem_close *)arg)->handle);
		break;
	case DRM_IOCTL_PANFROST_GET_BO_OFFSET: {
		struct drm_panfrost_get_bo_offset *p = arg;
		struct bo *bo = lookup(p->handle);
		if (bo) {
			p->offset = bo->va;
		} else {
			r = fail(EINVAL);
		}
		break;
	}
	case DRM_IOCTL_PANFROST_MMAP_BO: {
		struct drm_panfrost_mmap_bo *p = arg;
		if (lookup(p->handle)) {
			p->offset = (uint64_t)p->handle << 32;
		} else {
			r = fail(EINVAL);
		}
		break;
	}
	case DRM_IOCTL_PANFROST_WAIT_BO:
		/* every SUBMIT has finished before it returns: BOs are idle */
		break;
	case DRM_IOCTL_PANFROST_MADVISE:
		((struct drm_panfrost_madvise *)arg)->retained = 1;
		break;
	case DRM_IOCTL_PANFROST_SUBMIT:
		r = submit(arg);
		break;
	default:
		herodrm_log("unhandled ioctl %#lx", request);
		r = fail(EINVAL);
		break;
	}
	pthread_mutex_unlock(&lock);
	return r;
}

/* mmap() of a BO, as patched into Mesa: offset = handle << 32 | offset in the BO. */
EXPORT void *
herodrm_mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
	(void)addr;
	(void)prot;
	(void)flags;
	(void)fd;
	uint32_t handle = (uint32_t)((uint64_t)offset >> 32);
	uint64_t inner = (uint64_t)offset & 0xffffffffull;
	void *p = MAP_FAILED;
	pthread_mutex_lock(&lock);
	struct bo *bo = lookup(handle);
	if (bo && inner + size <= bo->size) {
		if (!bo->cpu) {
			mach_vm_address_t a = 0;
			mach_vm_size_t sz = 0;
			kern_return_t kr = IOConnectMapMemory64(conn, handle, mach_task_self(), &a, &sz, kIOMapAnywhere);
			if (kr == KERN_SUCCESS) {
				bo->cpu = a;
			} else {
				herodrm_log("map of BO %u failed: %#x", handle, kr);
			}
		}
		if (bo->cpu) {
			p = (void *)(uintptr_t)(bo->cpu + inner);
		}
	}
	pthread_mutex_unlock(&lock);
	if (p == MAP_FAILED) {
		errno = EINVAL;
	}
	return p;
}

/* One mapping per BO, kept until the BO is freed. */
EXPORT int
herodrm_munmap(void *addr, size_t size)
{
	(void)addr;
	(void)size;
	return 0;
}

EXPORT int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	(void)fd;
	pthread_mutex_lock(&lock);
	int r = free_bo(handle);
	pthread_mutex_unlock(&lock);
	return r;
}

/*
 * IOSurfaces as BOs (selector 8). Panfrost imports foreign memory only as a
 * dma-buf descriptor: the import gets a /dev/null descriptor that stands for
 * its BO; drmPrimeFDToHandle gives the handle and herodrm_prime_size() its
 * size. The surface's layout comes from the IOSurface API itself.
 */
struct herodrm_surface {
	uint32_t handle, bytes_per_row, width, height, pixel_format, offset, planes;
	uint64_t size;
};

typedef void *IOSurfaceRef_;
static IOSurfaceRef_ (*p_IOSurfaceLookup)(uint32_t);
static size_t (*p_IOSurfaceGetBytesPerRow)(IOSurfaceRef_);
static size_t (*p_IOSurfaceGetWidth)(IOSurfaceRef_);
static size_t (*p_IOSurfaceGetHeight)(IOSurfaceRef_);
static uint32_t (*p_IOSurfaceGetPixelFormat)(IOSurfaceRef_);
static size_t (*p_IOSurfaceGetPlaneCount)(IOSurfaceRef_);

static void
iosurface_api(void)
{
	static int done;
	if (done) {
		return;
	}
	done = 1;
	void *h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY);
	if (!h) {
		return;
	}
	p_IOSurfaceLookup = (IOSurfaceRef_ (*)(uint32_t))dlsym(h, "IOSurfaceLookup");
	p_IOSurfaceGetBytesPerRow = (size_t (*)(IOSurfaceRef_))dlsym(h, "IOSurfaceGetBytesPerRow");
	p_IOSurfaceGetWidth = (size_t (*)(IOSurfaceRef_))dlsym(h, "IOSurfaceGetWidth");
	p_IOSurfaceGetHeight = (size_t (*)(IOSurfaceRef_))dlsym(h, "IOSurfaceGetHeight");
	p_IOSurfaceGetPixelFormat = (uint32_t (*)(IOSurfaceRef_))dlsym(h, "IOSurfaceGetPixelFormat");
	p_IOSurfaceGetPlaneCount = (size_t (*)(IOSurfaceRef_))dlsym(h, "IOSurfaceGetPlaneCount");
}

EXPORT int
herodrm_surface_import(uint32_t surface_id, struct herodrm_surface *info)
{
	int r = -1;
	pthread_mutex_lock(&lock);
	iosurface_api();
	if (connect_gpu() == 0 && p_IOSurfaceLookup) {
		IOSurfaceRef_ s = p_IOSurfaceLookup(surface_id);
		uint64_t in[2] = { surface_id, D2S_FLAG_GPU_WRITE }, out[3] = {0};
		kern_return_t kr = s ? call(SEL_IMPORT, in, 2, out, 3) : KERN_FAILURE;
		if (kr == KERN_SUCCESS && out[0] && out[0] <= MAX_BOS) {
			int slot = -1;
			for (int i = 0; i < MAX_PRIME && slot < 0; i++) {
				if (!primes[i].handle) {
					slot = i;
				}
			}
			int fd = slot >= 0 ? open("/dev/null", O_RDONLY | O_CLOEXEC) : -1;
			if (fd >= 0) {
				bos[out[0]] = (struct bo){ .va = out[1], .size = out[2] };
				primes[slot].fd = fd;
				primes[slot].handle = (uint32_t)out[0];
				*info = (struct herodrm_surface){
					.handle = (uint32_t)out[0], .size = out[2],
					.bytes_per_row = (uint32_t)p_IOSurfaceGetBytesPerRow(s),
					.width = (uint32_t)p_IOSurfaceGetWidth(s),
					.height = (uint32_t)p_IOSurfaceGetHeight(s),
					.pixel_format = p_IOSurfaceGetPixelFormat(s),
					.offset = 0,
					.planes = p_IOSurfaceGetPlaneCount ? (uint32_t)p_IOSurfaceGetPlaneCount(s) : 0,
				};
				r = fd;
				DBG("surface %u imported: BO %u at %#llx, %ux%u bpr %u", surface_id,
				    (unsigned)out[0], (unsigned long long)out[1], info->width, info->height,
				    info->bytes_per_row);
			} else {
				in[0] = out[0];
				(void)call(SEL_DESTROY, in, 1, NULL, 0);
			}
		} else if (debug > 0) {
			herodrm_log("surface %u: no GPU import (kr %#x)", surface_id, kr);
		}
		if (s) {
			CFRelease((CFTypeRef)s);
		}
	}
	pthread_mutex_unlock(&lock);
	return r < 0 ? fail(ENOENT) : r;
}

/* Make the GPU's writes to an imported surface visible to the CPU and display. */
EXPORT int
herodrm_bo_sync(uint32_t handle)
{
	pthread_mutex_lock(&lock);
	int ok = conn && lookup(handle);
	if (ok) {
		flush_bo(handle);
	}
	pthread_mutex_unlock(&lock);
	return ok ? 0 : fail(EINVAL);
}

EXPORT int64_t
herodrm_prime_size(int prime_fd)
{
	int64_t size = -1;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_PRIME; i++) {
		if (primes[i].handle && primes[i].fd == prime_fd && lookup(primes[i].handle)) {
			size = (int64_t)bos[primes[i].handle].size;
		}
	}
	pthread_mutex_unlock(&lock);
	return size;
}

/* Nothing is shared with other processes. */
EXPORT int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	(void)fd; (void)handle; (void)flags; (void)prime_fd;
	return fail(ENOSYS);
}

EXPORT int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	(void)fd;
	int r = fail(ENOENT);
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_PRIME; i++) {
		if (primes[i].handle && primes[i].fd == prime_fd) {
			*handle = primes[i].handle;
			r = 0;
		}
	}
	pthread_mutex_unlock(&lock);
	return r;
}

/* Syncobjs: every SUBMIT has completed when it returns, so all are signaled. */
static uint32_t next_syncobj = 1;

EXPORT int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)fd; (void)flags;
	pthread_mutex_lock(&lock);
	*handle = next_syncobj++;
	pthread_mutex_unlock(&lock);
	return 0;
}

EXPORT int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	(void)fd; (void)handle;
	return 0;
}

EXPORT int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
    unsigned flags, uint32_t *first_signaled)
{
	(void)fd; (void)handles; (void)num_handles; (void)timeout_nsec; (void)flags;
	if (first_signaled) {
		*first_signaled = 0;
	}
	return 0;
}

EXPORT int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
    int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
	(void)points;
	return drmSyncobjWait(fd, handles, num_handles, timeout_nsec, flags, first_signaled);
}

EXPORT int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
	(void)fd; (void)handles; (void)handle_count;
	return 0;
}

EXPORT int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
	(void)fd; (void)handles; (void)handle_count;
	return 0;
}

EXPORT int
drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
    uint64_t src_point, uint32_t flags)
{
	(void)fd; (void)dst_handle; (void)dst_point; (void)src_handle; (void)src_point; (void)flags;
	return 0;
}

/* A sync file is a /dev/null descriptor that is always signaled. */
EXPORT int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
	(void)fd; (void)handle;
	*sync_file_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	return *sync_file_fd < 0 ? -1 : 0;
}

EXPORT int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
	(void)fd; (void)handle; (void)sync_file_fd;
	return 0;
}

EXPORT int
drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
	(void)fd; (void)obj_fd;
	return drmSyncobjCreate(fd, 0, handle);
}

EXPORT int
drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
	(void)fd; (void)handle;
	*obj_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	return *obj_fd < 0 ? -1 : 0;
}
