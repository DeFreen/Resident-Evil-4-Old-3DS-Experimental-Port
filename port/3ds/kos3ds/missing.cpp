// re4dc 3DS: what a call into a not-yet-implemented symbol does (link/missing.cpp stubs).
#include <3ds.h>
#include <stdio.h>
extern "C" void re4dc_log(const char* fmt, ...);
extern "C" void re4dc_3ds_fatal(const char* what) __attribute__((noreturn));
extern "C" void re4dc_3ds_missing(const char* name) {
    re4dc_log("3DS MISSING: %s\n", name);
    re4dc_3ds_fatal(name);
}
