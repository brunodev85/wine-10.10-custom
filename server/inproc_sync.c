/*
 * In-process synchronization primitives
 *
 * Copyright (C) 2021-2022 Elizabeth Figura for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "config.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "ntstatus.h"
#include "winternl.h"

#include "file.h"
#include "handle.h"
#include "request.h"
#include "thread.h"
#include "user.h"

#ifdef HAVE_LINUX_NTSYNC_H
# include <linux/ntsync.h>
#endif

#ifdef __linux__

#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include "wine/eventfd_sync.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int use_eventfd;  /* emulate with eventfd, enabled by WINEESYNC=1 */

static int create_shared_memory( const char *name, size_t size )
{
    int fd = syscall( __NR_memfd_create, name, 3 /* MFD_CLOEXEC | MFD_ALLOW_SEALING */ );

    if (fd != -1 && ftruncate( fd, size ) == -1)
    {
        close( fd );
        return -1;
    }
    return fd;
}

int get_inproc_device_fd(void)
{
    static int fd = -2;
    const char *env;
    struct rlimit limit;

    if (fd != -2) return fd;

    if ((env = getenv( "WINEESYNC" )) && atoi( env ))
    {
        /* a memfd stands in for the device; clients recognize it because it supports seals */
        if ((fd = create_shared_memory( "wine-esync", 1 )) != -1)
        {
            use_eventfd = 1;
            /* every object needs two file descriptors */
            if (!getrlimit( RLIMIT_NOFILE, &limit ))
            {
                limit.rlim_cur = limit.rlim_max;
                setrlimit( RLIMIT_NOFILE, &limit );
            }
            fprintf( stderr, "wineserver: esync enabled\n" );
            return fd;
        }
    }

#ifdef NTSYNC_IOC_EVENT_READ
    fd = open( "/dev/ntsync", O_CLOEXEC | O_RDONLY );
#else
    fd = -1;
#endif
    return fd;
}

struct inproc_sync
{
    struct object          obj;  /* object header */
    enum inproc_sync_type  type;
    int                    fd;
    int                    shm_fd;  /* esync only */
    struct eventfd_state  *shm;     /* esync only */
    struct list            entry;
};

static struct list inproc_mutexes = LIST_INIT( inproc_mutexes );

/* create the eventfd and shared state of an object */
static struct inproc_sync *create_eventfd_sync( const struct object_ops *ops, enum inproc_sync_type type,
                                                uint64_t state, int manual, unsigned int max )
{
    static uint64_t next_id;
    struct inproc_sync *sync;

    if (!(sync = alloc_object( ops ))) return NULL;
    sync->type = type;
    sync->shm = NULL;
    sync->fd = eventfd( 0, EFD_CLOEXEC | EFD_NONBLOCK );
    sync->shm_fd = create_shared_memory( "wine-esync-obj", sizeof(*sync->shm) );
    if (type == INPROC_SYNC_MUTEX) list_add_tail( &inproc_mutexes, &sync->entry );
    else list_init( &sync->entry );

    if (sync->fd != -1 && sync->shm_fd != -1)
    {
        void *ptr = mmap( NULL, sizeof(*sync->shm), PROT_READ | PROT_WRITE, MAP_SHARED, sync->shm_fd, 0 );
        if (ptr != MAP_FAILED) sync->shm = ptr;
    }
    if (!sync->shm)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( sync );
        return NULL;
    }

    sync->shm->state  = state;
    sync->shm->id     = ++next_id;
    sync->shm->type   = type;
    sync->shm->manual = manual;
    sync->shm->max    = max;
    eventfd_settle( sync->fd, sync->shm, type == INPROC_SYNC_MUTEX );
    return sync;
}

static void inproc_sync_dump( struct object *obj, int verbose );
static int inproc_sync_signal( struct object *obj, unsigned int access, int signal );
static void inproc_sync_destroy( struct object *obj );

static const struct object_ops inproc_sync_ops =
{
    .size    = sizeof(struct inproc_sync),
    .type    = &no_type,
    .dump    = inproc_sync_dump,
    .signal  = inproc_sync_signal,
    .destroy = inproc_sync_destroy,
};

static void set_eventfd_event( struct inproc_sync *sync, int signaled )
{
    __atomic_store_n( &sync->shm->state, signaled, __ATOMIC_SEQ_CST );
    eventfd_settle( sync->fd, sync->shm, 0 );
}

int get_inproc_sync_fd( struct inproc_sync *sync )
{
    if (!sync) return -1;
    return sync->fd;
}

struct inproc_sync *create_inproc_internal_sync( int manual, int signaled )
{
    if (use_eventfd) return create_eventfd_sync( &inproc_sync_ops, INPROC_SYNC_INTERNAL, !!signaled, manual, 0 );
#ifdef NTSYNC_IOC_EVENT_READ
    {
    struct ntsync_event_args args = {.signaled = signaled, .manual = manual};
    struct inproc_sync *event;

    if (!(event = alloc_object( &inproc_sync_ops ))) return NULL;
    event->type = INPROC_SYNC_INTERNAL;
    event->fd   = ioctl( get_inproc_device_fd(), NTSYNC_IOC_CREATE_EVENT, &args );
    list_init( &event->entry );

    if (event->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( event );
        return NULL;
    }
    return event;
    }
#else
    return NULL;
#endif
}

struct inproc_sync *create_inproc_event_sync( int manual, int signaled )
{
    if (use_eventfd) return create_eventfd_sync( &inproc_sync_ops, INPROC_SYNC_EVENT, !!signaled, manual, 0 );
#ifdef NTSYNC_IOC_EVENT_READ
    {
    struct ntsync_event_args args = {.signaled = signaled, .manual = manual};
    struct inproc_sync *event;

    if (!(event = alloc_object( &inproc_sync_ops ))) return NULL;
    event->type = INPROC_SYNC_EVENT;
    event->fd   = ioctl( get_inproc_device_fd(), NTSYNC_IOC_CREATE_EVENT, &args );
    list_init( &event->entry );

    if (event->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( event );
        return NULL;
    }
    return event;
    }
#else
    return NULL;
#endif
}

struct inproc_sync *create_inproc_mutex_sync( thread_id_t owner, unsigned int count )
{
    if (use_eventfd) return create_eventfd_sync( &inproc_sync_ops, INPROC_SYNC_MUTEX,
                                                 owner | ((uint64_t)count << 32), 0, 0 );
#ifdef NTSYNC_IOC_EVENT_READ
    {
    struct ntsync_mutex_args args = {.owner = owner, .count = count};
    struct inproc_sync *mutex;

    if (!(mutex = alloc_object( &inproc_sync_ops ))) return NULL;
    mutex->type = INPROC_SYNC_MUTEX;
    mutex->fd   = ioctl( get_inproc_device_fd(), NTSYNC_IOC_CREATE_MUTEX, &args );
    list_add_tail( &inproc_mutexes, &mutex->entry );

    if (mutex->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( mutex );
        return NULL;
    }
    return mutex;
    }
#else
    return NULL;
#endif
}

struct inproc_sync *create_inproc_semaphore_sync( unsigned int initial, unsigned int max )
{
    if (use_eventfd) return create_eventfd_sync( &inproc_sync_ops, INPROC_SYNC_SEMAPHORE, initial, 0, max );
#ifdef NTSYNC_IOC_EVENT_READ
    {
    struct ntsync_sem_args args = {.count = initial, .max = max};
    struct inproc_sync *sem;

    if (!(sem = alloc_object( &inproc_sync_ops ))) return NULL;
    sem->type = INPROC_SYNC_SEMAPHORE;
    sem->fd   = ioctl( get_inproc_device_fd(), NTSYNC_IOC_CREATE_SEM, &args );
    list_init( &sem->entry );

    if (sem->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( sem );
        return NULL;
    }
    return sem;
    }
#else
    return NULL;
#endif
}

static void inproc_sync_dump( struct object *obj, int verbose )
{
    struct inproc_sync *sync = (struct inproc_sync *)obj;
    assert( obj->ops == &inproc_sync_ops );
    fprintf( stderr, "Inproc sync type=%d, fd=%d\n", sync->type, sync->fd );
}

void signal_inproc_sync( struct inproc_sync *sync )
{
    if (debug_level) fprintf( stderr, "set_inproc_event %d\n", sync->fd );
    if (use_eventfd) set_eventfd_event( sync, 1 );
#ifdef NTSYNC_IOC_EVENT_READ
    else
    {
        __u32 count;
        ioctl( sync->fd, NTSYNC_IOC_EVENT_SET, &count );
    }
#endif
}

void reset_inproc_sync( struct inproc_sync *sync )
{
    if (debug_level) fprintf( stderr, "reset_inproc_event %d\n", sync->fd );
    if (use_eventfd) set_eventfd_event( sync, 0 );
#ifdef NTSYNC_IOC_EVENT_READ
    else
    {
        __u32 count;
        ioctl( sync->fd, NTSYNC_IOC_EVENT_RESET, &count );
    }
#endif
}

static int inproc_sync_signal( struct object *obj, unsigned int access, int signal )
{
    struct inproc_sync *sync = (struct inproc_sync *)obj;
    assert( obj->ops == &inproc_sync_ops );

    assert( sync->type == INPROC_SYNC_INTERNAL || sync->type == INPROC_SYNC_EVENT ); /* never called for mutex / semaphore */
    assert( signal == 0 || signal == 1 ); /* never called from signal_object */

    if (signal) signal_inproc_sync( sync );
    else reset_inproc_sync( sync );
    return 1;
}

static void inproc_sync_destroy( struct object *obj )
{
    struct inproc_sync *sync = (struct inproc_sync *)obj;
    assert( obj->ops == &inproc_sync_ops );
    list_remove( &sync->entry );
    if (sync->fd != -1) close( sync->fd );
    if (use_eventfd)
    {
        if (sync->shm) munmap( sync->shm, sizeof(*sync->shm) );
        if (sync->shm_fd != -1) close( sync->shm_fd );
    }
}

void abandon_inproc_mutexes( thread_id_t tid )
{
    struct inproc_sync *mutex;

    LIST_FOR_EACH_ENTRY( mutex, &inproc_mutexes, struct inproc_sync, entry )
    {
        if (use_eventfd)
        {
            uint64_t state = eventfd_state_load( mutex->shm );

            while (EVENTFD_MUTEX_OWNER(state) == tid)
            {
                if (!eventfd_state_cas( mutex->shm, &state, EVENTFD_MUTEX_ABANDONED )) continue;
                eventfd_settle( mutex->fd, mutex->shm, 1 );
                break;
            }
        }
#ifdef NTSYNC_IOC_EVENT_READ
        else ioctl( mutex->fd, NTSYNC_IOC_MUTEX_KILL, &tid );
#endif
    }
}

static int get_obj_inproc_sync( struct object *obj, int *type, int *shm_fd )
{
    struct object *sync;
    int fd = -1;

    if (!(sync = get_obj_sync( obj ))) return -1;
    if (sync->ops == &inproc_sync_ops)
    {
        struct inproc_sync *inproc = (struct inproc_sync *)sync;
        *type = inproc->type;
        fd = inproc->fd;
        *shm_fd = use_eventfd ? inproc->shm_fd : -1;
    }

    release_object( sync );
    return fd;
}

#else /* __linux__ */

int get_inproc_device_fd(void)
{
    return -1;
}

int get_inproc_sync_fd( struct inproc_sync *sync )
{
    return -1;
}

struct inproc_sync *create_inproc_internal_sync( int manual, int signaled )
{
    return NULL;
}

struct inproc_sync *create_inproc_event_sync( int manual, int signaled )
{
    return NULL;
}

struct inproc_sync *create_inproc_mutex_sync( thread_id_t owner, unsigned int count )
{
    return NULL;
}

struct inproc_sync *create_inproc_semaphore_sync( unsigned int initial, unsigned int max )
{
    return NULL;
}

void signal_inproc_sync( struct inproc_sync *sync )
{
}

void reset_inproc_sync( struct inproc_sync *sync )
{
}

void abandon_inproc_mutexes( thread_id_t tid )
{
}

static int get_obj_inproc_sync( struct object *obj, int *type, int *shm_fd )
{
    return -1;
}

#endif /* __linux__ */

DECL_HANDLER(get_inproc_sync_fd)
{
    struct object *obj;
    int fd, shm_fd = -1;

    if (!(obj = get_handle_obj( current->process, req->handle, 0, NULL ))) return;

    reply->access = get_handle_access( current->process, req->handle );

    if ((fd = get_obj_inproc_sync( obj, &reply->type, &shm_fd )) < 0) set_error( STATUS_NOT_IMPLEMENTED );
    else
    {
        send_client_fd( current->process, fd, req->handle );
        if (shm_fd != -1) send_client_fd( current->process, shm_fd, req->handle );
    }

    release_object( obj );
}
