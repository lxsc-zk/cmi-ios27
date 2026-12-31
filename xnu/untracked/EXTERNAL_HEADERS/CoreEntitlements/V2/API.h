#ifndef _CE_V2_API_H
#define _CE_V2_API_H
#include <CoreEntitlements/CoreEntitlements.h>
typedef struct CEContext_s { uint64_t opaque[8]; } CEContext_t;
typedef struct CEKernelAPI_s { uint64_t version; } CEKernelAPI_t;
#endif
