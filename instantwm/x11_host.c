// X11 host shim for instantWM-blood (stub; implemented in x11_host.c by the
// X11 backend milestone). Every symbol the Blood side binds is prefixed wm_.
#include <stdint.h>

int64_t wm_stub_zero(void) { return 0; }
