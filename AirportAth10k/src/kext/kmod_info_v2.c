// SPDX-License-Identifier: GPL-3.0-or-later
#include <mach/mach_types.h>
#include <mach/kmod.h>

extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);

KMOD_EXPLICIT_DECL(io.github.airportath10k.AirportAth10kV2, "0.1.0", _start, _stop)

static kern_return_t airportath10k_v2_start(kmod_info_t *ki, void *data)
{
    (void)ki;
    (void)data;
    return KERN_SUCCESS;
}

static kern_return_t airportath10k_v2_stop(kmod_info_t *ki, void *data)
{
    (void)ki;
    (void)data;
    return KERN_SUCCESS;
}

kmod_start_func_t *_realmain = airportath10k_v2_start;
kmod_stop_func_t *_antimain = airportath10k_v2_stop;
