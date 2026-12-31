#ifndef _CODESIGNATURE_ENTITLEMENTS_H
#define _CODESIGNATURE_ENTITLEMENTS_H
#include <CoreEntitlements/CoreEntitlements.h>
#ifndef kCSWebBrowserNetworkEntitlement
#define kCSWebBrowserNetworkEntitlement "com.apple.developer.web-browser-engine.networking"
#endif
#ifndef kCSWebBrowserHostEntitlement
#define kCSWebBrowserHostEntitlement "com.apple.developer.web-browser-engine.host"
#endif
#ifndef kCSWebBrowserGPUEntitlement
#define kCSWebBrowserGPUEntitlement "com.apple.developer.web-browser-engine.rendering"
#endif
#ifndef kCSWebBrowserWebContentEntitlement
#define kCSWebBrowserWebContentEntitlement "com.apple.developer.web-browser-engine.webcontent"
#endif
#endif
