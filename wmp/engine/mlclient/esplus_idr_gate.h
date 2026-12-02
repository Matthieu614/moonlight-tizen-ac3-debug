#ifndef WMP_ESPLUS_IDR_GATE_H
#define WMP_ESPLUS_IDR_GATE_H

/*
 * Shared IDR recovery gate.
 *
 * Keep the storage in esplus_player.c and the exact atomic operations in this
 * header so native transport tests exercise the production gate semantics
 * without linking the ESPlus player, Ecore, or firmware adapter dependencies.
 */
#include <stdatomic.h>

extern volatile int s_need_idr;

static inline int esplus_need_idr(void)
{
    return __atomic_load_n(&s_need_idr, __ATOMIC_ACQUIRE);
}

static inline int esplus_take_need_idr(void)
{
    return __atomic_exchange_n(&s_need_idr, 0, __ATOMIC_ACQ_REL);
}

#endif
