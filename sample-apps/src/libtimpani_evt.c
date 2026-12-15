// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

/*
 * libtimpani_evt: thin OS layer over the pure /timpani_evt protocol in
 * timpani_evt_shm.h (feature 008 P1, LLD-008 §6). It owns the process-wide
 * mapping, the source handle table, the per-thread worker state and the
 * futex wait and wake on a slot's counter. post, wait and done take no lock
 * and allocate nothing; init and open are the non-RT paths.
 */

#define _GNU_SOURCE /* syscall(), pthread_getname_np() under -std=c11 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#include "timpani_evt.h"
#include "timpani_evt_shm.h"
#include "timpani_protocol_exclusion.h"

#ifndef TIMPANI_EVT_SHM_PATH
#define TIMPANI_EVT_SHM_PATH "/timpani_evt"
#endif

#define EVT_MAX_SOURCES 16
#define EVT_NS_PER_SEC 1000000000ULL
/* Back-off before wait returns E_INACTIVE, so a retry loop does not spin
 * while the daemon is down or the worker is not bound (LLD §6.1). */
#define EVT_BACKOFF_NS 10000000L
/* Periodic re-check of a sleeping wait (activation state, signals). */
#define EVT_WAIT_RECHECK_NS 100000000L
/* Poll interval of the non-Linux fallback used only by host tests. */
#define EVT_HOST_POLL_NS 1000000L

struct evt_src {
    char name[TIMPANI_EVT_NAME_LEN];
    int slot_hint; /* index of the pinned slot, -1 = look it up */
    int used;      /* set (release) after name, under g_init_lock */
};

static struct evt_src g_src[EVT_MAX_SOURCES];
static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
/* Current mapping, NULL when detached. Replaced mappings are never
 * unmapped: an open Job or a running post may still use them. */
static struct timpani_evt_shm* g_shm;

static __thread char g_tl_name[TIMPANI_EVT_NAME_LEN]; /* this thread */
static __thread int g_tl_slot = -1;
static __thread int g_tl_open; /* a Job is open */
static __thread int g_tl_data_conflict;
static __thread struct timpani_data_probe g_tl_data_probe = {.slot = -1};
static __thread struct timpani_evt_slot* g_tl_sl; /* slot of that Job */
static __thread struct timpani_evt_job g_tl_job;

/* ---- clock ---- */

/* CLOCK_MONOTONIC in ns; 0 if the clock cannot be read. */
static uint64_t evt_mono_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * EVT_NS_PER_SEC + (uint64_t)ts.tv_nsec;
}

/* Clock of the end transition. A clock failure counts the Job as late
 * rather than hiding a possible deadline miss. */
static uint64_t evt_end_clock(void* ctx)
{
    const uint64_t now = evt_mono_ns();

    (void)ctx;
    return now != 0 ? now : TIMPANI_EVT_CLOCK_FAILED;
}

/* ---- futex on slot->counter ---- */

#ifdef __linux__
/* Shared futex (no FUTEX_PRIVATE_FLAG): the word lives in a MAP_SHARED
 * object used by several processes. Returns 0 when the caller should scan
 * again, -1 if waiting itself failed. */
static int evt_futex_wait(uint32_t* word, uint32_t expected)
{
    static const struct timespec recheck = {0, EVT_WAIT_RECHECK_NS};

    if (syscall(SYS_futex, word, FUTEX_WAIT, expected, &recheck, NULL, 0) == 0)
        return 0;
    /* A recheck timeout only means no event arrived within the recheck
     * period: scan again. Idle is not source inactivity. */
    return errno == EAGAIN || errno == EINTR || errno == ETIMEDOUT ? 0 : -1;
}

/* One waiter per source (one worker thread). It can only fail for a bad
 * address, which a valid mapping excludes; the accepted Event stays
 * monitored either way, so a post does not report it. */
static void evt_futex_wake(uint32_t* word)
{
    (void)syscall(SYS_futex, word, FUTEX_WAKE, 1, NULL, NULL, 0);
}
#else
/* Fallback for host tests only (macOS has no futex): sleep briefly and let
 * the caller scan again. Never built for a target. */
static int evt_futex_wait(uint32_t* word, uint32_t expected)
{
    const struct timespec poll = {0, EVT_HOST_POLL_NS};

    if (timpani_evt_ld32(word) != expected) return 0;
    return nanosleep(&poll, NULL) == 0 || errno == EINTR ? 0 : -1;
}

static void evt_futex_wake(uint32_t* word)
{
    (void)word; /* the waiter polls */
}
#endif

static int evt_backoff_inactive(void)
{
    const struct timespec ts = {0, EVT_BACKOFF_NS};

    /* Only a rate limit: an early return on a signal is harmless. */
    (void)nanosleep(&ts, NULL);
    return TIMPANI_EVT_E_INACTIVE;
}

/* ---- mapping (non-RT, under g_init_lock) ---- */

static struct timpani_evt_shm* evt_current(void)
{
    return __atomic_load_n(&g_shm, __ATOMIC_ACQUIRE);
}

static void evt_set_current(struct timpani_evt_shm* shm)
{
    __atomic_store_n(&g_shm, shm, __ATOMIC_RELEASE);
}

/* Maps the object read-write if it is large enough and ready (magic,
 * version, layout). Returns NULL otherwise. */
static struct timpani_evt_shm* evt_map_object(int fd)
{
    const size_t size = sizeof(struct timpani_evt_shm);
    struct stat st;
    void* p;

    if (fstat(fd, &st) != 0 || st.st_size < (off_t)size) return NULL;
    p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return NULL;
    if (!timpani_evt_shm_header_ok((const struct timpani_evt_shm*)p)) {
        /* Not ready (magic 0 during start-up) or a foreign object. */
        (void)munmap(p, size);
        return NULL;
    }
    return (struct timpani_evt_shm*)p;
}

/* Attaches to the current object. Missing, unwritable or invalid: detach,
 * so posts and waits return E_INACTIVE until a later init succeeds. The
 * same object (instance_id) keeps its mapping, so repeated calls do not
 * add mappings (LLD A7). */
static void evt_attach_locked(void)
{
    struct timpani_evt_shm* cur = evt_current();
    struct timpani_evt_shm* fresh;
    const int fd = shm_open(TIMPANI_EVT_SHM_PATH, O_RDWR, 0);

    if (fd < 0) {
        evt_set_current(NULL);
        return;
    }
    fresh = evt_map_object(fd);
    (void)close(fd); /* the mapping stays valid after close */
    if (fresh == NULL) {
        evt_set_current(NULL);
        return;
    }
    if (cur != NULL && cur->hdr.instance_id == fresh->hdr.instance_id) {
        (void)munmap(fresh, sizeof *fresh);
        return;
    }
    evt_set_current(fresh);
}

/* ---- handle table ---- */

static int evt_claim_locked(const char* task_id, size_t len)
{
    int i;

    for (i = 0; i < EVT_MAX_SOURCES; ++i)
        if (__atomic_load_n(&g_src[i].used, __ATOMIC_ACQUIRE) &&
            strncmp(g_src[i].name, task_id, TIMPANI_EVT_NAME_LEN) == 0)
            return i;
    for (i = 0; i < EVT_MAX_SOURCES; ++i) {
        if (__atomic_load_n(&g_src[i].used, __ATOMIC_ACQUIRE)) continue;
        memset(g_src[i].name, 0, sizeof g_src[i].name);
        memcpy(g_src[i].name, task_id, len);
        __atomic_store_n(&g_src[i].slot_hint, -1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_src[i].used, 1, __ATOMIC_RELEASE);
        return i;
    }
    return TIMPANI_EVT_E_FULL;
}

/* Slot of a source in @shm, found again by name when the hint is stale. */
static struct timpani_evt_slot* evt_source_slot(struct timpani_evt_shm* shm,
                                                struct evt_src* src)
{
    int i = __atomic_load_n(&src->slot_hint, __ATOMIC_RELAXED);

    if (i < 0 || i >= (int)TIMPANI_EVT_SLOTS ||
        !timpani_evt_shm_name_is(&shm->slots[i], src->name)) {
        i = timpani_evt_shm_find(shm, src->name);
        __atomic_store_n(&src->slot_hint, i, __ATOMIC_RELAXED);
        if (i < 0) return NULL;
    }
    return &shm->slots[i];
}

/* Slot of the calling worker thread, by its thread name. */
static struct timpani_evt_slot* evt_thread_slot(void)
{
    struct timpani_evt_shm* shm = evt_current();

    if (shm == NULL || g_tl_name[0] == '\0') return NULL;
    if (g_tl_slot < 0 ||
        !timpani_evt_shm_name_is(&shm->slots[g_tl_slot], g_tl_name)) {
        g_tl_slot = timpani_evt_shm_find(shm, g_tl_name);
        if (g_tl_slot < 0) return NULL;
    }
    return &shm->slots[g_tl_slot];
}

/* ---- public API ---- */

void timpani_evt_refresh_protocol_probe(void)
{
    /* This is the explicit non-RT refresh boundary: always re-attach the
     * 011/009 objects, even while the kept pointers still look usable. A
     * restarted daemon replaces them underneath the process, and a probe
     * retained on a retired mapping would keep reporting the old world. */
    (void)timpani_data_probe_attach(&g_tl_data_probe, g_tl_name);
    g_tl_data_conflict = timpani_data_probe_active(&g_tl_data_probe);
}

void timpani_evt_init(void)
{
    char name[TIMPANI_EVT_NAME_LEN] = {0};

    /* A default mutex fails only when misused; then keep the old state. */
    if (pthread_mutex_lock(&g_init_lock) == 0) {
        evt_attach_locked();
        (void)pthread_mutex_unlock(&g_init_lock);
    }
    /* Without a readable name the thread has no slot: wait reports it. */
    if (pthread_getname_np(pthread_self(), name, sizeof name) != 0)
        name[0] = '\0';
    name[TIMPANI_EVT_NAME_LEN - 1] = '\0';
    memcpy(g_tl_name, name, sizeof g_tl_name);
    timpani_evt_refresh_protocol_probe();
    g_tl_slot = -1;
}

timpani_evt_t timpani_evt_open(const char* task_id)
{
    const size_t len = timpani_evt_name_len(task_id);
    int h;

    if (len == 0) return TIMPANI_EVT_E_INVAL;
    if (pthread_mutex_lock(&g_init_lock) != 0) return TIMPANI_EVT_E_INACTIVE;
    h = evt_claim_locked(task_id, len);
    if (h >= 0) evt_attach_locked(); /* attaches if the object exists */
    (void)pthread_mutex_unlock(&g_init_lock);
    return h;
}

int timpani_evt_post(timpani_evt_t src, uint64_t t_arr_ns, const void* payload,
                     uint32_t len, struct timpani_evt_id* id_out)
{
    struct timpani_evt_shm* shm;
    struct timpani_evt_slot* sl;
    uint64_t now;
    int rc;

    if (src < 0 || src >= EVT_MAX_SOURCES ||
        !__atomic_load_n(&g_src[src].used, __ATOMIC_ACQUIRE) ||
        !timpani_evt_payload_ok(payload, len))
        return TIMPANI_EVT_E_INVAL;
    shm = evt_current(); /* a post never maps by itself */
    if (shm == NULL) return TIMPANI_EVT_E_INACTIVE;
    sl = evt_source_slot(shm, &g_src[src]);
    if (sl == NULL) return TIMPANI_EVT_E_INACTIVE;
    now = evt_mono_ns();
    if (now == 0) return TIMPANI_EVT_E_INACTIVE; /* no arrival time */
    rc = timpani_evt_shm_post(sl, now, t_arr_ns, payload, len, id_out);
    if (rc == 0) evt_futex_wake(&sl->counter);
    return rc;
}

int timpani_evt_wait(struct timpani_evt_event* ev)
{
    struct timpani_evt_slot* sl;

    if (ev == NULL) return TIMPANI_EVT_E_INVAL;
    if (g_tl_open) return TIMPANI_EVT_E_STATE;
    sl = evt_thread_slot();
    if (sl == NULL) return evt_backoff_inactive();
    for (;;) {
        uint32_t word = 0;
        if (timpani_data_probe_active(&g_tl_data_probe)) {
            g_tl_data_conflict = 1;
            return TIMPANI_EVT_E_STATE;
        }
        g_tl_data_conflict = 0;
        const enum timpani_evt_take took =
            timpani_evt_shm_take(sl, evt_mono_ns(), &word, &g_tl_job, ev);

        if (took == TIMPANI_EVT_TAKE_OK) {
            g_tl_sl = sl;
            g_tl_open = 1;
            return 0;
        }
        if (took == TIMPANI_EVT_TAKE_INACTIVE) return evt_backoff_inactive();
        if (evt_futex_wait(&sl->counter, word) != 0)
            return evt_backoff_inactive();
    }
}

int timpani_evt_done(int outcome)
{
    int rc;

    if (!g_tl_open) return TIMPANI_EVT_E_STATE;
    rc = timpani_evt_shm_end(g_tl_sl, &g_tl_job, outcome, evt_end_clock, NULL);
    /* done always closes the open Job, whatever the result. */
    g_tl_open = 0;
    g_tl_sl = NULL;
    return rc;
}
