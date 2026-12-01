// SPDX-License-Identifier: GPL-3.0-or-later
#include <mach/mach_types.h>
#include <mach/kmod.h>

extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);

KMOD_EXPLICIT_DECL(io.github.airportath10k.Ath10kBootProbe, "0.30.1", _start, _stop)

static kern_return_t ath10kbootprobe_start(kmod_info_t *ki, void *data)
{
    (void)ki;
    (void)data;
    return KERN_SUCCESS;
}

static kern_return_t ath10kbootprobe_stop(kmod_info_t *ki, void *data)
{
    (void)ki;
    (void)data;
    return KERN_SUCCESS;
}

kmod_start_func_t *_realmain = ath10kbootprobe_start;
kmod_stop_func_t  *_antimain = ath10kbootprobe_stop;
