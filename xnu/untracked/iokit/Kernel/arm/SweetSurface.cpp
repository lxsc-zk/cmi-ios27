/*
 * Built-in IOSurface for SWEET.
 *
 * Apple's IOSurface kext is closed. IOSurface.framework (iOS 16.7) finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x18, u16 at +0x16 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xa68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc), +0x10 timestamps, then id, sizes and geometry (layout in
 * sweet_surface_fill_result). Every surface is wired kernel memory mapped
 * into each task that creates or looks it up; mappings are counted per
 * client and dropped on release or close.
 *
 * Values, notifications, accelerators and shared events are accepted and
 * ignored (logged once per selector).
 */
#include "SweetSurface.h"

#if 1
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/system.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSUnserialize.h>
#include <sys/proc.h>

enum {
	kSweetSurfaceCreate             = 0,
	kSweetSurfaceLookup             = 4,
	kSweetSurfaceSetYCbCrMatrix     = 5,
	kSweetSurfaceWrapClientImage    = 6,
	kSweetSurfaceWrapClientMemory   = 7,
	kSweetSurfaceLimits             = 13,
	kSweetSurfaceSetBulkAttachments = 27,
	kSweetSurfaceLookupFromPort     = 34,
	kSweetSurfaceCreatePort         = 35,
};

enum {
	kSweetSurfaceTrapIncrementUse   = 0,
	kSweetSurfaceTrapDecrementUse   = 1,
	kSweetSurfaceTrapLock           = 2,
	kSweetSurfaceTrapUnlock         = 3,
	kSweetSurfaceTrapRelease        = 4,
	kSweetSurfaceTrapReleaseFailed  = 5,
};

#define SWEET_SURFACE_RESULT_SIZE_16    0xa68u
#define SWEET_SURFACE_RESULT_SIZE_26    0xc68u
#define SWEET_SURFACE_MAX_ID            4096
#define SWEET_SURFACE_MAX_DIM           16384
#define SWEET_SURFACE_MAX_ALLOC         (256u << 20)
#define SWEET_SURFACE_MAX_PROPS         (64u << 10)
#define SWEET_SURFACE_ROW_ALIGN         64
#define SWEET_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define SWEET_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
#define SWEET_SURFACE_STATE_YCBCR_26    0x2c    /* u32 YCbCr matrix in iOS 26 state page */
#define SWEET_SURFACE_STATE_BULK_16     0x30    /* 112-byte bulk attachments (iOS 16) */
#define SWEET_SURFACE_STATE_BULK_26     0x34    /* 132-byte bulk attachments (iOS 26) */
#define SWEET_SURFACE_BULK_SIZE_16      112u
#define SWEET_SURFACE_BULK_IN_SIZE_16   0x88u   /* 112B data + u64 size + u64 mask + u32 id */
#define SWEET_SURFACE_BULK_SIZE_26      0x84u   /* 132B data in iOS 26 */
#define SWEET_SURFACE_BULK_IN_SIZE_26   0xa0u   /* 132B data + pad + u64 size + u64 mask + u32 id */
#define SWEET_SURFACE_MAX_EXT           4096u
#define kIOSurfaceLockReadOnly          0x1

static IOLock       *sweet_surface_lock;
extern "C" {
void (*sweet_surface_gpu_wait_hook)(void *watch) = nullptr;

bool
sweet_surface_lookup_for_gpu(uint32_t id, void **surface, IOMemoryDescriptor **memory,
    uint64_t *offset, uint64_t *bytes)
{
	SweetSurface *s = sweet_surface_copy(id);
	if (!s || !s->memory || !s->allocSize) {
		if (s) s->release();
		return false;
	}
	*memory = s->memory;
	*offset = s->offset;
	*bytes = s->allocSize;
	*surface = s;
	return true;
}

void
sweet_surface_set_gpu_watch(void *surface, void *watch)
{
	SweetSurface *s = static_cast<SweetSurface *>(surface);
	if (s) __atomic_store_n(&s->gpuWatch, watch, __ATOMIC_RELEASE);
}

void
sweet_surface_mark_gpu_written(void *surface)
{
	SweetSurface *s = static_cast<SweetSurface *>(surface);
	if (s) __atomic_store_n(&s->gpuWritten, 1u, __ATOMIC_RELEASE);
}
}

static SweetSurface *sweet_surface_table[SWEET_SURFACE_MAX_ID];
static uint32_t      sweet_surface_users[SWEET_SURFACE_MAX_ID];
static uint32_t      sweet_surface_next_id = 1;
static uint32_t      sweet_surface_creates_logged;
static uint64_t      sweet_surface_wired;       /* bytes of buffer surfaces */
#define SWEET_SURFACE_WIRED_MAX         (1536ull << 20)

OSDefineMetaClassAndStructors(SweetSurface, OSObject);

void
SweetSurface::free()
{
	if (OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&sweet_surface_wired);
	}
	OSSafeReleaseNULL(kernelMap);
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(state);
	OSObject::free();
}

uintptr_t
SweetSurface::kernelAddress()
{
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	if (buffer != NULL) {
		return (uintptr_t)buffer->getBytesNoCopy();
	}
	IOLockLock(sweet_surface_lock);
	if (kernelMap == NULL && memory != NULL) {
		kernelMap = memory->map(kIOMapWriteCombineCache);
	}
	IOLockUnlock(sweet_surface_lock);
	return kernelMap != NULL ? (uintptr_t)kernelMap->getVirtualAddress() : 0;
}

static uint32_t *
sweet_surface_seed(SweetSurface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + SWEET_SURFACE_STATE_SEED);
}

void
sweet_surface_set_in_use(SweetSurface *s, bool inUse)
{
	if (s == NULL || s->state == NULL) return;
	volatile uint32_t *p = (volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0x18);
	if (inUse) {
		if (!__atomic_exchange_n(&s->dpuInUse, true, __ATOMIC_ACQ_REL)) {
			__atomic_add_fetch(p, 1u, __ATOMIC_ACQ_REL);
		}
	} else {
		if (__atomic_exchange_n(&s->dpuInUse, false, __ATOMIC_ACQ_REL)) {
			uint32_t old = __atomic_load_n(p, __ATOMIC_RELAXED);
			while (old > 0 && !__atomic_compare_exchange_n(p, &old, old - 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {}
		}
	}
}


/*
 * Give the surface an id and a table slot; the table holds one retain and a
 * user count (creators, client mappings, kernel holders). Lock held.
 */
static bool
sweet_surface_insert_locked(SweetSurface *s)
{
	for (uint32_t n = 0; n < SWEET_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = sweet_surface_next_id;
		sweet_surface_next_id = id + 1 < SWEET_SURFACE_MAX_ID ? id + 1 : 1;
		if (sweet_surface_table[id] == NULL) {
			s->id = id;
			s->retain();
			sweet_surface_table[id] = s;
			sweet_surface_users[id] = 1;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

/* Add a user to a surface that may have left the table (port lookups). */
static bool
sweet_surface_get(SweetSurface *s)
{
	bool ok = true;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s) {
		sweet_surface_users[s->id]++;
	} else if (sweet_surface_table[s->id] == NULL) {
		s->retain();
		sweet_surface_table[s->id] = s;
		sweet_surface_users[s->id] = 1;
	} else {
		ok = false;
	}
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

/* Drop a user; the last one removes the surface from the table. */
static void
sweet_surface_put(SweetSurface *s)
{
	bool drop = false;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s && --sweet_surface_users[s->id] == 0) {
		sweet_surface_table[s->id] = NULL;
		drop = true;
	}
	IOLockUnlock(sweet_surface_lock);
	if (drop) {
		s->release();
	}
}

SweetSurface *
sweet_surface_copy(uint32_t id)
{
	SweetSurface *s = NULL;
	if (id == 0 || id >= SWEET_SURFACE_MAX_ID || sweet_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_surface_lock);
	s = sweet_surface_table[id];
	if (s != NULL) {
		s->retain();
	}
	IOLockUnlock(sweet_surface_lock);
	return s;
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static void
sweet_surface_init_lock(void)
{
	if (sweet_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &sweet_surface_lock)) {
			IOLockFree(lock);
		}
	}
}

static SweetSurface *
sweet_surface_alloc(void)
{
	sweet_surface_init_lock();
	SweetSurface *s = OSTypeAlloc(SweetSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, 16384, 16384);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), 16384);
	return s;
}

static bool
sweet_surface_publish(SweetSurface *s)
{
	bool ok;
	IOLockLock(sweet_surface_lock);
	ok = sweet_surface_insert_locked(s);
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

SweetSurface *
sweet_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory == NULL || !sweet_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

mach_port_name_t
sweet_surface_port_in_task(SweetSurface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
sweet_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? n->unsigned32BitValue() : def;
}

static uint32_t
sweet_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

static uint32_t
sweet_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)sweet_div_up(width, ew) * bpe;
	return (uint32_t)((row + SWEET_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(SWEET_SURFACE_ROW_ALIGN - 1));
}

/* Geometry from the creation properties (IOSurface.h keys). */
static IOReturn
sweet_surface_layout(SweetSurface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = sweet_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = sweet_dict_u32(props, "IOSurfaceHeight", 0);
	s->bytesPerElement = (uint16_t)sweet_dict_u32(props, "IOSurfaceBytesPerElement", 4);
	s->elementWidth = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementWidth", 1);
	s->elementHeight = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementHeight", 1);
	s->pixelFormat = sweet_dict_u32(props, "IOSurfacePixelFormat", 0);
	s->cacheMode = sweet_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = sweet_dict_u32(props, "IOSurfaceOffset", 0);
	if (s->width > SWEET_SURFACE_MAX_DIM || s->height > SWEET_SURFACE_MAX_DIM ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	/* Preserve caller-specified IOSurfaceBytesPerRow verbatim (e.g. 1080*4=4320);
	 * rounding it up to 64B silently skews apps that write using their own pitch!
	 * Default sweet_row_bytes() still aligns to 64B when omitted. */
	s->bytesPerRow = sweet_dict_u32(props, "IOSurfaceBytesPerRow",
	    sweet_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	if (s->bytesPerRow < (uint64_t)sweet_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * sweet_div_up(s->height, s->elementHeight);

	OSArray *planes = OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	s->planeCount = 0;
	if (planes != NULL) {
		uint64_t next = s->offset;
		if (planes->getCount() > SWEET_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct sweet_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			p->width = sweet_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = sweet_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			p->bytesPerElement = (uint16_t)sweet_dict_u32(pd, "IOSurfacePlaneBytesPerElement", 1);
			p->elementWidth = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementWidth", 1);
			p->elementHeight = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementHeight", 1);
			if (p->width > SWEET_SURFACE_MAX_DIM || p->height > SWEET_SURFACE_MAX_DIM ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = sweet_dict_u32(pd, "IOSurfacePlaneBytesPerRow",
			    sweet_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			p->offset = sweet_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			if (p->offset < next) {
				p->offset = (uint32_t)next;
			}
			uint32_t minPlaneSize = p->bytesPerRow * sweet_div_up(p->height, p->elementHeight);
			p->size = sweet_dict_u32(pd, "IOSurfacePlaneSize", minPlaneSize);
			if (p->size < minPlaneSize) {
				p->size = minPlaneSize;
			}
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
		/*
		 * Planar surfaces whose creator gave no top-level geometry: report the sum over
		 * the planes (b3a8 = BGRA + A8: 5 bytes per pixel), as Core Animation checks
		 * IOSurfaceGetBytesPerRow against the format's full pixel size ("unexpected
		 * bytes-per-row value of 4544, expected at least 5625": Safari pages stayed blank).
		 * The allocation comes from the planes alone.
		 */
		if (props->getObject("IOSurfaceBytesPerRow") == NULL && s->planeCount > 1) {
			uint32_t bpr = 0, bpe = 0;
			end = s->offset;
			for (uint32_t i = 0; i < s->planeCount; i++) {
				const struct sweet_surface_plane *p = &s->planes[i];
				bpr += (uint32_t)((uint64_t)p->bytesPerRow * s->width / (p->width ? p->width : 1));
				bpe += p->bytesPerElement;
				if ((uint64_t)p->offset + p->size > end) {
					end = (uint64_t)p->offset + p->size;
				}
			}
			s->bytesPerRow = bpr;
			if (props->getObject("IOSurfaceBytesPerElement") == NULL && bpe <= 64) {
				s->bytesPerElement = (uint16_t)bpe;
			}
		}
	}

	uint64_t alloc = sweet_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
	alloc = (alloc + 16383ULL) & ~16383ULL; /* polaris 4K: match 16K userland vm_map alignment */
	if (alloc == 0 || alloc > SWEET_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;
	return kIOReturnSuccess;
}

/* Per-client mapping of one surface. */
class SweetSurfaceRef : public OSObject {
	OSDeclareDefaultStructors(SweetSurfaceRef);

public:
	SweetSurface *surface;
	IOMemoryMap  *data;
	IOMemoryMap  *state;
	uint32_t      count;
	uint32_t      useCount;

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetSurfaceRef, OSObject);

void
SweetSurfaceRef::free()
{
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(state);
	if (surface != NULL) {
		if (useCount > 0 && surface->state != NULL) {
			volatile uint32_t *up = (volatile uint32_t *)((uint8_t *)surface->state->getBytesNoCopy() + 0x18);
			uint32_t old = __atomic_load_n(up, __ATOMIC_RELAXED);
			while (old > 0) {
				uint32_t nv = (old > useCount) ? (old - useCount) : 0;
				if (__atomic_compare_exchange_n(up, &old, nv, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) break;
			}
			useCount = 0;
		}
		sweet_surface_put(surface);
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	sweet_surface_init_lock();
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("SWEET SURF: IOCoreSurfaceRoot registered\n");
	return true;
}

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;

	SweetSurfaceRef *findRef(uint32_t id, unsigned int *index);
	IOReturn addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing);
	IOReturn returnSurface(SweetSurface *s, IOExternalMethodArguments *args);
	IOReturn create(IOExternalMethodArguments *args);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

	IOReturn trapUseCount(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapIncrementUse(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapDecrementUse(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static uint64_t sweet_surf_sel_logged;  /* externalMethod selectors already logged (< 64) */
static uint64_t sweet_surf_trap_logged; /* traps already logged (< 64) */

static void
sweet_surf_log_once(const char *what, uint32_t n)
{
	uint64_t *maskp = (what[0] == 't') ? &sweet_surf_trap_logged : &sweet_surf_sel_logged;
	if (n >= 64 || (*maskp & (1ULL << n))) {
		return;
	}
	*maskp |= 1ULL << n;
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("SWEET SURF: %s %s %u\n", name, what, n);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	return fLock != NULL && fRefs != NULL;
}

void
IOSurfaceRootUserClient::free()
{
	OSSafeReleaseNULL(fRefs);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	IOLockLock(fLock);
	fRefs->flushCollection();
	IOLockUnlock(fLock);
	terminate();
	return kIOReturnSuccess;
}

/* Lock held. */
SweetSurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index)
{
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id) {
			if (index != NULL) {
				*index = i;
			}
			return ref;
		}
	}
	return NULL;
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. Takes over the caller's user count on s.
 *
 * A lookup of a surface this client already has maps nothing and counts
 * nothing (*existing): IOSurface.framework then gets base address -1 in the
 * lock result and reuses its cached IOSurfaceClient. Counting it instead
 * made the framework build a second client for the same id; releasing that
 * one (traps 4 + 5) unmapped the memory under the first (backboardd
 * snapshot crash in CGDataProviderCreateWithData).
 */
IOReturn
IOSurfaceRootUserClient::addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing)
{
	*existing = false;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(s->id, NULL);
	if (ref != NULL && ref->surface == s) {
		IOLockUnlock(fLock);
		sweet_surface_put(s);
		*refOut = ref;
		*existing = true;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(SweetSurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		sweet_surface_put(s);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->count = 1;
	ref->data = s->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | s->mapCache);
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (ref->data == NULL || ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	{
		char _pn[16];
		proc_selfname(_pn, sizeof(_pn));
		if (strcmp(_pn, "backboardd") == 0) {
			s->lastUserAddr = (uint64_t)ref->data->getAddress();
		}
	}
	IOLockLock(fLock);
	SweetSurfaceRef *raced = findRef(s->id, NULL);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: count there, drop ours. */
		raced->count++;
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	fRefs->setObject(ref);
	IOLockUnlock(fLock);
	ref->release();         /* fRefs holds it */
	*refOut = ref;
	return kIOReturnSuccess;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

static uint32_t
sweet_struct_out_cap(const IOExternalMethodArguments *args)
{
	if (args->structureOutputDescriptor != NULL) {
		IOByteCount len = args->structureOutputDescriptor->getLength();
		return len > 0xffffffffULL ? 0xffffffffU : (uint32_t)len;
	}
	return args->structureOutput != NULL ? args->structureOutputSize : 0;
}

/* Legacy iOS 16 lock result (0xa68 bytes, copied to IOSurfaceClient + 0x68; also used by tools). */
static void
sweet_surface_fill_result_16(SweetSurface *s, SweetSurfaceRef *ref, uint8_t *out)
{
	bzero(out, SWEET_SURFACE_RESULT_SIZE_16);
	put64(out, 0x00, ref->data->getAddress());
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + SWEET_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	put32(out, 0x1c, s->allocSize);
	put32(out, 0x20, s->width);
	put32(out, 0x24, s->height);
	put32(out, 0x28, s->bytesPerRow);
	put32(out, 0x2c, s->offset);
	put32(out, 0x30, s->pixelFormat);
	put32(out, 0x34, s->allocSize);
	put32(out, 0x38, s->planeCount);
	memcpy(out + 0x40, &s->bytesPerElement, 2);
	out[0x42] = s->elementWidth;
	out[0x43] = s->elementHeight;
	put32(out, 0x44, s->cacheMode);
	put32(out, 0x50, s->parentID);
	put32(out, 0x54, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x68 + i * 0x80;
		const struct sweet_surface_plane *pl = &s->planes[i];
		put32(p, 0x00, pl->width);
		put32(p, 0x04, pl->height);
		put32(p, 0x08, pl->bytesPerRow);
		put32(p, 0x0c, pl->offset);
		put32(p, 0x14, pl->size);
		memcpy(p + 0x18, &pl->bytesPerElement, 2);
		p[0x1a] = pl->elementWidth;
		p[0x1b] = pl->elementHeight;
	}
}

/* iOS 26 IOSurface.framework lock result (0xc68 bytes, copied to IOSurfaceClient + 0x70). */
static void
sweet_surface_fill_result_26(SweetSurface *s, SweetSurfaceRef *ref, uint8_t *out)
{
	bzero(out, SWEET_SURFACE_RESULT_SIZE_26);
	put64(out, 0x00, ref->data->getAddress());
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + SWEET_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	put64(out, 0x20, s->allocSize);
	put64(out, 0x28, s->width);
	put64(out, 0x30, s->height);
	put64(out, 0x38, s->bytesPerRow);
	put64(out, 0x40, s->offset);
	put32(out, 0x48, s->pixelFormat);
	put64(out, 0x50, s->allocSize);
	put32(out, 0x58, s->planeCount);
	memcpy(out + 0x60, &s->bytesPerElement, 2);
	out[0x62] = s->elementWidth;
	out[0x63] = s->elementHeight;
	put32(out, 0x64, s->cacheMode);
	put32(out, 0x70, s->parentID);
	put32(out, 0x74, 1);
	if (s->planeCount == 0) {
		uint8_t *p0 = out + 0x88;
		put32(p0, 0x88, s->planes[0].extRight);
		put32(p0, 0x8c, s->planes[0].extBottom);
		put32(p0, 0x90, s->planes[0].extLeft);
		put32(p0, 0x94, s->planes[0].extTop);
	}
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x88 + i * 0x98;
		const struct sweet_surface_plane *pl = &s->planes[i];
		put64(p, 0x00, pl->width);
		put64(p, 0x08, pl->height);
		put64(p, 0x18, pl->offset);
		put64(p, 0x20, pl->bytesPerRow);
		put64(p, 0x28, pl->size);
		memcpy(p + 0x30, &pl->bytesPerElement, 2);
		p[0x32] = pl->elementWidth;
		p[0x33] = pl->elementHeight;
		put32(p, 0x88, pl->extRight);
		put32(p, 0x8c, pl->extBottom);
		put32(p, 0x90, pl->extLeft);
		put32(p, 0x94, pl->extTop);
	}
}

static IOReturn
sweet_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		args->structureOutputDescriptor->writeBytes(0, buf, len);
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Takes s's user count. */
IOReturn
IOSurfaceRootUserClient::returnSurface(SweetSurface *s, IOExternalMethodArguments *args)
{
	uint32_t outCap = sweet_struct_out_cap(args);
	bool is26 = (outCap >= SWEET_SURFACE_RESULT_SIZE_26);
	uint32_t resLen = is26 ? SWEET_SURFACE_RESULT_SIZE_26 : SWEET_SURFACE_RESULT_SIZE_16;
	SweetSurfaceRef *ref = NULL;
	bool existing = false;
	IOReturn ret = addRef(s, &ref, &existing);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint8_t *out = (uint8_t *)IOMallocZeroData(resLen);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		if (is26) {
			sweet_surface_fill_result_26(s, ref, out);
		} else {
			sweet_surface_fill_result_16(s, ref, out);
		}
		if (existing) {
			put64(out, 0x00, ~0ULL);        /* "already yours": use the cached client */
		}
		ret = sweet_struct_out(args, out, resLen);
		IOFreeData(out, resLen);
	}
	if (ret != kIOReturnSuccess && !existing) {
		/* The caller never learns the id: undo this create/lookup. */
		trapRelease((void *)(uintptr_t)s->id, NULL, NULL, NULL, NULL, NULL);
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	char *copy = NULL;
	IOReturn ret;

	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > SWEET_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		args->structureInputDescriptor->readBytes(0, copy, len);
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("SWEET SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	ret = sweet_surface_layout(s, props);
	if (ret == kIOReturnSuccess) {
		IOBufferMemoryDescriptor *mem = NULL;
		if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&sweet_surface_wired) +
		    s->allocSize <= SWEET_SURFACE_WIRED_MAX) {
			mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
			    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
		}
		if (mem == NULL) {
			OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&sweet_surface_wired);
			ret = kIOReturnNoMemory;
		} else {
			{
				unsigned long _a = (unsigned long)mem->getBytesNoCopy();
				bzero((void *)_a, s->allocSize);
				for (unsigned long _p = _a & ~63UL, _e = _a + s->allocSize; _p < _e; _p += 64)
					__asm__ volatile("dc civac, %0" :: "r"(_p) : "memory");
				__asm__ volatile("dsb sy" ::: "memory");
			}
			s->memory = mem;
			s->mapCache = kIOMapDefaultCache;
			if (!sweet_surface_publish(s)) {
				ret = kIOReturnNoResources;
			}
		}
	}
	if (ret != kIOReturnSuccess || sweet_surface_creates_logged < 64) {
		char name[32];
		proc_selfname(name, sizeof(name));
		sweet_surface_creates_logged++;
		IOLog("SWEET SURF: %s create id %u %ux%u fmt 0x%x bpe %u bpr %u planes %u size %u keys %u -> 0x%x\n",
		    name, s->id, s->width, s->height, s->pixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, props->getCount(), ret);
	}
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* takes the creator's user count */
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kSweetSurfaceLimits: {
		uint32_t outCap = sweet_struct_out_cap(args);
		sweet_surf_log_once("sel", selector);
		if (outCap >= 0x28) {
			uint8_t limits26[0x28] = { 0 };
			put32(limits26, 0x00, SWEET_SURFACE_ROW_ALIGN - 1);
			put32(limits26, 0x04, SWEET_SURFACE_ROW_ALIGN - 1);
			/* iOS 26/27 IOSurfaceGetPropertyMaximum reads 64-bit maxBPR(+0x08), maxWidth(+0x10), maxHeight(+0x18).
			 * Leaving these 0 made +[IOSurface bs_IOSurfaceWithWidth:height:options:] always return nil -> PosterBoard crash! */
			uint64_t maxBpr = (uint64_t)SWEET_SURFACE_MAX_DIM * 16ULL;
			uint64_t maxDim = (uint64_t)SWEET_SURFACE_MAX_DIM;
			memcpy(limits26 + 0x08, &maxBpr, sizeof(maxBpr));
			memcpy(limits26 + 0x10, &maxDim, sizeof(maxDim));
			memcpy(limits26 + 0x18, &maxDim, sizeof(maxDim));
			limits26[0x22] = 1;
			return sweet_struct_out(args, limits26, sizeof(limits26));
		}
		uint8_t limits16[0x18] = { 0 };
		put32(limits16, 0x00, SWEET_SURFACE_ROW_ALIGN - 1);
		put32(limits16, 0x04, SWEET_SURFACE_ROW_ALIGN - 1);
		put32(limits16, 0x08, SWEET_SURFACE_MAX_DIM * 16u);
		put32(limits16, 0x0c, SWEET_SURFACE_MAX_DIM);
		put32(limits16, 0x10, SWEET_SURFACE_MAX_DIM);
		limits16[0x16] = 1;
		return sweet_struct_out(args, limits16, sizeof(limits16));
	}
	case kSweetSurfaceWrapClientImage:
	case kSweetSurfaceWrapClientMemory:
		sweet_surf_log_once("sel", selector);
		return kIOReturnUnsupported;
	case kSweetSurfaceCreate:
		return create(args);
	case kSweetSurfaceLookup: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = sweet_surface_get(s) ? returnSurface(s, args) : kIOReturnNotFound;
			s->release();
		}
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSurface *s = OSDynamicCast(SweetSurface, obj);
		if (ret == kIOReturnSuccess) {
			ret = (s != NULL && sweet_surface_get(s)) ? returnSurface(s, args) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceSetYCbCrMatrix: {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		uint32_t matrix = (uint32_t)args->scalarInput[1];
		IOLockLock(sweet_surface_lock);
		put32((uint8_t *)s->state->getBytesNoCopy(), SWEET_SURFACE_STATE_YCBCR_26, matrix);
		__asm__ volatile("dmb ish" ::: "memory");
		IOLockUnlock(sweet_surface_lock);
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceSetBulkAttachments: {
		uint8_t inBuf[SWEET_SURFACE_BULK_IN_SIZE_26];
		uint32_t inLen = 0;
		if (args->structureInputDescriptor != NULL) {
			IOByteCount dlen = args->structureInputDescriptor->getLength();
			if (dlen >= SWEET_SURFACE_BULK_IN_SIZE_26) {
				inLen = SWEET_SURFACE_BULK_IN_SIZE_26;
			} else if (dlen >= SWEET_SURFACE_BULK_IN_SIZE_16) {
				inLen = SWEET_SURFACE_BULK_IN_SIZE_16;
			} else {
				return kIOReturnBadArgument;
			}
			args->structureInputDescriptor->readBytes(0, inBuf, inLen);
		} else if (args->structureInput != NULL && args->structureInputSize >= SWEET_SURFACE_BULK_IN_SIZE_26) {
			inLen = SWEET_SURFACE_BULK_IN_SIZE_26;
			memcpy(inBuf, args->structureInput, inLen);
		} else if (args->structureInput != NULL && args->structureInputSize >= SWEET_SURFACE_BULK_IN_SIZE_16) {
			inLen = SWEET_SURFACE_BULK_IN_SIZE_16;
			memcpy(inBuf, args->structureInput, inLen);
		} else {
			return kIOReturnBadArgument;
		}
		bool is26 = (inLen >= SWEET_SURFACE_BULK_IN_SIZE_26);
		uint64_t bulkSize = 0, mask = 0;
		uint32_t surfID = 0;
		if (is26) {
			memcpy(&bulkSize, inBuf + 0x88, 8);
			memcpy(&mask, inBuf + 0x90, 8);
			memcpy(&surfID, inBuf + 0x98, 4);
			if (bulkSize > SWEET_SURFACE_BULK_SIZE_26) {
				return kIOReturnBadArgument;
			}
		} else {
			memcpy(&bulkSize, inBuf + 0x70, 8);
			memcpy(&mask, inBuf + 0x78, 8);
			memcpy(&surfID, inBuf + 0x80, 4);
			if (bulkSize > SWEET_SURFACE_BULK_SIZE_16) {
				return kIOReturnBadArgument;
			}
		}
		SweetSurface *s = sweet_surface_copy(surfID);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		struct bulk_field { uint8_t off, len; };
		static const struct bulk_field fields16[15] = {
			{  0, 32 }, { 32, 16 }, { 48,  8 },
			{ 56,  1 }, { 57,  1 }, { 58,  1 }, { 59,  1 },
			{ 60,  1 }, { 61,  1 }, { 62,  1 }, { 63,  1 },
			{ 64, 24 }, { 88,  4 }, { 92,  8 }, { 100, 12 },
		};
		static const struct bulk_field fields26[22] = {
			{ 0x00, 32 }, { 0x20, 16 }, { 0x30,  8 },
			{ 0x38,  1 }, { 0x39,  1 }, { 0x3a,  1 }, { 0x3b,  1 },
			{ 0x3c,  1 }, { 0x3d,  1 }, { 0x3e,  1 }, { 0x3f,  1 },
			{ 0x40, 24 }, { 0x58,  4 }, { 0x5c,  8 }, { 0x64,  1 },
			{ 0x68,  8 }, { 0x70,  4 }, { 0x65,  1 }, { 0x66,  1 },
			{ 0x74, 12 }, { 0x80,  2 }, { 0x82,  2 },
		};
		const struct bulk_field *fields = is26 ? fields26 : fields16;
		unsigned nfields = is26 ? 22u : 15u;
		uint8_t *dst = (uint8_t *)s->state->getBytesNoCopy() +
		    (is26 ? SWEET_SURFACE_STATE_BULK_26 : SWEET_SURFACE_STATE_BULK_16);
		IOLockLock(sweet_surface_lock);
		for (unsigned bit = 0; bit < nfields; bit++) {
			if (!(mask & (1ULL << bit)) || fields[bit].off >= bulkSize) {
				continue;
			}
			size_t avail = (size_t)bulkSize - fields[bit].off;
			size_t n = fields[bit].len < avail ? fields[bit].len : avail;
			memcpy(dst + fields[bit].off, inBuf + fields[bit].off, n);
		}
		__asm__ volatile("dmb ish" ::: "memory");
		IOLockUnlock(sweet_surface_lock);
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceCreatePort: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = sweet_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	default:
		/* Values, notifications, ownership, timestamps...: accept and ignore. */
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			args->scalarOutput[i] = 0;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
}

IOReturn
IOSurfaceRootUserClient::trapUseCount(__unused void *id, __unused void *category,
    void *, void *, void *, void *)
{
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapIncrementUse(void *id, __unused void *category,
    void *, void *, void *, void *)
{
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, NULL);
	if (ref != NULL && ref->surface != NULL && ref->surface->state != NULL) {
		ref->useCount++;
		volatile uint32_t *up = (volatile uint32_t *)((uint8_t *)ref->surface->state->getBytesNoCopy() + 0x18);
		__atomic_add_fetch(up, 1u, __ATOMIC_ACQ_REL);
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOSurfaceRootUserClient::trapDecrementUse(void *id, __unused void *category,
    void *, void *, void *, void *)
{
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, NULL);
	if (ref != NULL && ref->useCount > 0 && ref->surface != NULL && ref->surface->state != NULL) {
		ref->useCount--;
		volatile uint32_t *up = (volatile uint32_t *)((uint8_t *)ref->surface->state->getBytesNoCopy() + 0x18);
		uint32_t old = __atomic_load_n(up, __ATOMIC_RELAXED);
		while (old > 0 && !__atomic_compare_exchange_n(up, &old, old - 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {}
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOReturn
sweet_surface_seed_out(SweetSurface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)sweet_surface_seed(s)) + 1 :
	    *sweet_surface_seed(s);
	if (seedOut != NULL && copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

/* Retained surface this client created or looked up, or NULL. */
static SweetSurface *
sweet_surface_held(IOLock *lock, OSArray *refs, uint32_t id)
{
	SweetSurface *s = NULL;
	IOLockLock(lock);
	for (unsigned int i = 0; i < refs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)refs->getObject(i);
		if (ref->surface->id == id) {
			s = ref->surface;
			s->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	return s;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, __unused void *options, void *seedOut,
    void *, void *, void *)
{
	SweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (__atomic_exchange_n(&s->gpuWritten, 0u, __ATOMIC_ACQ_REL)) { void *w = __atomic_load_n(&s->gpuWatch, __ATOMIC_ACQUIRE); if (w && sweet_surface_gpu_wait_hook) sweet_surface_gpu_wait_hook(w); }
	IOReturn ret = sweet_surface_seed_out(s, seedOut, false);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	SweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (!((uintptr_t)options & kIOSurfaceLockReadOnly)) {
		uintptr_t _ka = s->kernelAddress();
		if (_ka && s->allocSize) {
			for (unsigned long _p = _ka & ~63UL, _e = _ka + s->allocSize; _p < _e; _p += 64)
				__asm__ volatile("dc cvac, %0" :: "r"(_p) : "memory");
			__asm__ volatile("dsb sy" ::: "memory");
		}
	}
	IOReturn ret = sweet_surface_seed_out(s, seedOut,
	    !((uintptr_t)options & kIOSurfaceLockReadOnly));
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	unsigned int index;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, &index);
	if (ref != NULL && --ref->count == 0) {
		fRefs->removeObject(index);     /* unmaps and drops the user count */
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOExternalTrap sweet_surface_traps[] = {
	[kSweetSurfaceTrapIncrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapIncrementUse },
	[kSweetSurfaceTrapDecrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapDecrementUse },
	[kSweetSurfaceTrapLock]          = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kSweetSurfaceTrapUnlock]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	[kSweetSurfaceTrapRelease]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
	[kSweetSurfaceTrapReleaseFailed] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
	[6]                              = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[7]                              = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[8]                              = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[9]                              = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[10]                             = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[11]                             = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[12]                             = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[13]                             = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[14]                             = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[15]                             = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(sweet_surface_traps) / sizeof(sweet_surface_traps[0])) {
		sweet_surf_log_once("trap", index);
		return NULL;
	}
	sweet_surf_log_once("trap", index);
	*targetP = this;
	return &sweet_surface_traps[index];
}
#endif /* SWEET */

extern "C" int
polaris_is_surface_service(void *obj)
{
	if (obj == NULL) return 0;
	if (OSDynamicCast(IOCoreSurfaceRoot, (OSObject *)obj) != NULL) return 1;
	const OSMetaClass *mc = ((OSObject *)obj)->getMetaClass();
	const char *cn = mc ? mc->getClassName() : NULL;
	return (cn && (strcmp(cn, "AGXAccelerator") == 0 || strcmp(cn, "IOAcceleratorES") == 0)) ? 1 : 0;
}

extern "C" int
polaris_is_surface_uc(void *obj)
{
	if (obj == NULL) return 0;
	if (OSDynamicCast(IOSurfaceRootUserClient, (OSObject *)obj) != NULL) return 1;
	const OSMetaClass *mc = ((OSObject *)obj)->getMetaClass();
	const char *cn = mc ? mc->getClassName() : NULL;
	return (cn && strcmp(cn, "AGXDeviceUserClient") == 0) ? 1 : 0;
}
