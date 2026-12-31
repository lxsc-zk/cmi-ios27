#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <string.h>
#include "GpuUserClient.h"

extern "C" void proc_selfname(void *buf, int size);

static bool cmi_turnip_allow_client(void)
{
    char nm[32] = {};
    proc_selfname(nm, (int)sizeof(nm));
    if (strcmp(nm, "mediaanalysisd") == 0 ||
        strcmp(nm, "photoanalysisd") == 0) {
        return false;
    }
    return true;
}

static bool is_metal_plugin_key(const char *k)
{
    return k && (strcmp(k, "MetalPluginName") == 0 || strcmp(k, "MetalPluginClassName") == 0);
}

class IOAcceleratorES : public IOService {
    OSDeclareDefaultStructors(IOAcceleratorES)
};
OSDefineMetaClassAndStructors(IOAcceleratorES, IOService)

class AGXAccelerator : public IOAcceleratorES {
    OSDeclareDefaultStructors(AGXAccelerator)
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
        IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSSymbol *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const OSString *key) const APPLE_KEXT_OVERRIDE;
    OSObject *copyProperty(const char *key) const APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES)

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
    IOUserClient **handler)
{
    if (!cmi_turnip_allow_client()) return kIOReturnUnsupported;
    return GpuNewUserClient(this, owningTask, securityID, type, properties, handler);
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
    const char *ks = key ? key->getCStringNoCopy() : nullptr;
    if (is_metal_plugin_key(ks) && !cmi_turnip_allow_client()) return nullptr;
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
    const char *ks = key ? key->getCStringNoCopy() : nullptr;
    if (is_metal_plugin_key(ks) && !cmi_turnip_allow_client()) return nullptr;
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
    if (is_metal_plugin_key(key) && !cmi_turnip_allow_client()) return nullptr;
    return IORegistryEntry::copyProperty(key);
}

extern "C" IOService *cmi_turnip_accelerator_allocate(void) { return new AGXAccelerator; }
