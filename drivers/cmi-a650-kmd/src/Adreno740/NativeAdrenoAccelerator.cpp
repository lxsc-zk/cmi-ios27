#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <string.h>
extern "C" void proc_selfname(void *buf, int size);
static bool polaris_allow_metal_client(void)
{
    char nm[32] = {};
    proc_selfname(nm, (int)sizeof(nm));
    /* CMI 8GB RAM: allow PosterBoard & PhotosPosterProvider (needs Metal for PhotoImaging),
     * block PhotosPicker, all other *Poster* extensions (prevent 1008M GPU pool exhaustion),
     * SpringBoard, and background ML/camera daemons. */
    if (strcmp(nm, "SpringBoard") == 0 ||
        strcmp(nm, "mediaanalysisd") == 0 ||
        strcmp(nm, "photoanalysisd") == 0 ||
        strcmp(nm, "PhotosPicker") == 0 ||
        strcmp(nm, "PhotoPicker") == 0 ||
        strncmp(nm, "WidgetFace", 10) == 0 ||
        strncmp(nm, "PSECollection", 13) == 0 ||
        strncmp(nm, "WeatherFace", 11) == 0 ||
        strncmp(nm, "weather.face", 12) == 0 ||
        (strnstr(nm, "Poster", sizeof(nm)) != nullptr &&
         strcmp(nm, "PosterBoard") != 0 &&
         strncmp(nm, "PhotosPoster", 12) != 0 &&
         strncmp(nm, "MercuryPoster", 13) != 0)) {
        return false;
    }
    return true;
}
static bool polaris_is_metal_plugin_key(const char *k)
{
    return k && (strcmp(k, "MetalPluginName") == 0 || strcmp(k, "MetalPluginClassName") == 0);
}

extern "C" IOReturn native_adreno_new_user_client(IOService *, task_t, void *, UInt32, OSDictionary *, IOUserClient **, unsigned);
extern "C" boolean_t PE_parse_boot_argn(const char *, void *, int);
extern "C" void native_adreno_note_property_read(const char *);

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
    unsigned limit = 0;
    PE_parse_boot_argn("gpu-metal-opens", &limit, sizeof(limit));
    if (!polaris_allow_metal_client()) return kIOReturnUnsupported;
    return native_adreno_new_user_client(this, owningTask, securityID, type, properties, handler, limit);
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
    const char *ks = key ? key->getCStringNoCopy() : nullptr;
    native_adreno_note_property_read(ks);
    if (polaris_is_metal_plugin_key(ks) && !polaris_allow_metal_client()) return nullptr;
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
    const char *ks = key ? key->getCStringNoCopy() : nullptr;
    native_adreno_note_property_read(ks);
    if (polaris_is_metal_plugin_key(ks) && !polaris_allow_metal_client()) return nullptr;
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
    native_adreno_note_property_read(key);
    if (polaris_is_metal_plugin_key(key) && !polaris_allow_metal_client()) return nullptr;
    return IORegistryEntry::copyProperty(key);
}

extern "C" IOService *native_adreno_accelerator_allocate(void) { return new AGXAccelerator; }
extern "C" unsigned native_adreno_accelerator_instance_size(void) { return sizeof(AGXAccelerator); }
