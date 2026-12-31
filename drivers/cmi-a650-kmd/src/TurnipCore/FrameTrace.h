#pragma once
struct ErhaiTraceRing { int unused; };
#define ERHAI_TRACE(ring, ev, a, b, c) do { (void)(ring); (void)(a); (void)(b); (void)(c); } while (0)
enum { kErhaiTraceGpuSubmit = 1, kErhaiTraceGpuRetire = 2 };
