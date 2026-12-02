// hand-written kmod glue (same scheme as src/garnet/src/kmod_info.c and tools/native/e3auxkc). Link order: objs -lkmodc++ kmod_info.o -lkmod.
// _start/_stop do nothing: the kext's classes are registered by their static OSMetaClass constructors and everything else runs from probe/start.
#include <mach/mach_types.h>
#include <libkern/OSKextLib.h>
extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
#if defined(GARNET_BOOTKC_LATEBIND) && GARNET_BOOTKC_LATEBIND
extern kern_return_t garnetaccel_bootkc_start(void);
extern kern_return_t garnetaccel_bootkc_stop(void);
static kern_return_t accel_start(kmod_info_t *ki, void *data) { (void)ki; (void)data; return garnetaccel_bootkc_start(); }
static kern_return_t accel_stop (kmod_info_t *ki, void *data) { (void)ki; (void)data; return garnetaccel_bootkc_stop(); }
#else
static kern_return_t accel_start(kmod_info_t *ki, void *data) { (void)ki; (void)data; return KERN_SUCCESS; }
static kern_return_t accel_stop (kmod_info_t *ki, void *data) { (void)ki; (void)data; return KERN_SUCCESS; }
#endif
KMOD_EXPLICIT_DECL(org.garnet.accel, "0.2.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = accel_start;
__private_extern__ kmod_stop_func_t  *_antimain = accel_stop;
