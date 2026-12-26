/*
 * eventfd-based in-process synchronization (esync), shared between wineserver and ntdll
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef __WINE_WINE_EVENTFD_SYNC_H
#define __WINE_WINE_EVENTFD_SYNC_H

#include <stdint.h>
#include <unistd.h>

/* Each object has one shared page holding its state, and an eventfd that is readable
 * whenever the object may be signaled. The state is a single atomic word, so that
 * a process dying at any point cannot leave a lock behind.
 *
 *   event:     bit 0 = signaled
 *   semaphore: current count
 *   mutex:     bits 0-31 = owner tid, bits 32-62 = recursion count, bit 63 = abandoned
 */
struct eventfd_state
{
    uint64_t state;
    uint64_t id;      /* unique object id, to detect duplicates in wait-all */
    uint32_t type;    /* enum inproc_sync_type */
    uint32_t manual;  /* manual-reset event */
    uint32_t max;     /* semaphore maximum */
    uint32_t pad;
};

#define EVENTFD_MUTEX_ABANDONED  ((uint64_t)1 << 63)
#define EVENTFD_MUTEX_OWNER(s)   ((uint32_t)(s))
#define EVENTFD_MUTEX_COUNT(s)   ((uint32_t)((s) >> 32) & 0x7fffffff)

static inline uint64_t eventfd_state_load( const struct eventfd_state *shm )
{
    return __atomic_load_n( &shm->state, __ATOMIC_SEQ_CST );
}

static inline int eventfd_state_cas( struct eventfd_state *shm, uint64_t *old, uint64_t val )
{
    return __atomic_compare_exchange_n( &shm->state, old, val, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
}

/* bring the eventfd readability in line with the state; must follow every state change */
static inline void eventfd_settle( int fd, const struct eventfd_state *shm, int is_mutex )
{
    uint64_t value, s;

    if (read( fd, &value, sizeof(value) ) < 0) {}  /* drain; fails if already empty */
    s = eventfd_state_load( shm );
    if (is_mutex ? !EVENTFD_MUTEX_OWNER(s) : s != 0)
    {
        value = 1;
        if (write( fd, &value, sizeof(value) ) < 0) {}
    }
}

#endif  /* __WINE_WINE_EVENTFD_SYNC_H */
