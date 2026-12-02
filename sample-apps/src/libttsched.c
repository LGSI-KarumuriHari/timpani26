// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#include "libttsched.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "tt_completion.h"
#include "ttsched_shm.h"

#define TTSCHED_WAIT_RECHECK_NS 100000000L

static __thread volatile struct timpani_ttsched_shm* g_shm = NULL;
static __thread char g_name[TTSCHED_NAME_LEN]; /* PR_GET_NAME of this thread */
static __thread int g_has_releases;
static __thread struct timpani_tt_completion g_job;
static int g_version_skew_reported;

/* A valid magic with a foreign protocol version means the mapped object was
 * written by an incompatible timpani-n. Unlike magic 0 (a benign daemon
 * restart), this is a version skew: report it loudly once and keep failing. */
static void report_version_skew(const volatile struct timpani_ttsched_shm* shm,
                                const struct ttsched_snapshot* snap)
{
    if (snap->magic_ok && !snap->version_ok &&
        __atomic_exchange_n(&g_version_skew_reported, 1, __ATOMIC_RELAXED) ==
            0) {
        fprintf(stderr,
                "libttsched: /timpani_ttsched version skew: the daemon "
                "published protocol version %u but this library expects "
                "%u. The workload will not run until the daemon and the "
                "library are upgraded together.\n",
                (unsigned)__atomic_load_n(&shm->version, __ATOMIC_RELAXED),
                (unsigned)TIMPANI_TTSCHED_VERSION);
    }
}

_Static_assert(TIMPANI_TT_COMPLETE_OP == (FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG),
               "TT completion must use a private futex wake");

static void load_task_name(void)
{
    memset(g_name, 0, sizeof(g_name));
    prctl(PR_GET_NAME, g_name, 0, 0, 0);
    g_name[TTSCHED_NAME_LEN - 1] = '\0';
}

static void unmap_shm(void)
{
    if (g_shm) {
        munmap((void*)g_shm, sizeof(struct timpani_ttsched_shm));
        g_shm = NULL;
    }
}

void ttsched_init(void)
{
    int fd;
    void* addr;

    unmap_shm();
    /* The slot itself is looked up on every wait: the schedule may not be
     * published yet. */
    load_task_name();
    fd = shm_open("/timpani_ttsched", O_RDONLY, 0666);
    if (fd < 0) return;

    struct stat status;
    g_has_releases =
        fstat(fd, &status) == 0 &&
        status.st_size >= (off_t)sizeof(struct timpani_ttsched_shm);
    addr = mmap(NULL, sizeof(struct timpani_ttsched_shm), PROT_READ, MAP_SHARED,
                fd, 0);
    close(fd);
    if (addr != MAP_FAILED) g_shm = (volatile struct timpani_ttsched_shm*)addr;
}

static int wait_counter(const volatile uint32_t* word, uint32_t expected,
                        void* ctx)
{
    static const struct timespec recheck = {
        .tv_sec = 0,
        .tv_nsec = TTSCHED_WAIT_RECHECK_NS,
    };

    (void)ctx;
    if (syscall(SYS_futex, (uint32_t*)word, FUTEX_WAIT, expected, &recheck,
                NULL, 0) == 0)
        return 0;
    /* EAGAIN means the counter changed, EINTR is a signal and ETIMEDOUT is
     * the periodic publication/mapping re-check. None is a job by itself. */
    return errno == EAGAIN || errno == EINTR || errno == ETIMEDOUT ? 0 : -1;
}

static enum ttsched_release_status load_release_deadline(
    struct ttsched_snapshot* snap, uint64_t* deadline)
{
    int attempt;
    enum ttsched_release_status status = TTSCHED_RELEASE_STALE;

    if (!g_has_releases) return TTSCHED_RELEASE_STALE;
    for (attempt = 0; attempt < 1000; ++attempt) {
        status = ttsched_shm_read_release(g_shm, snap, deadline);
        if (status != TTSCHED_RELEASE_RETRY) return status;
        if (attempt < 8)
            sched_yield();
        else
            usleep(1);
    }
    return status;
}

int ttsched_wait_next_period(void)
{
    struct ttsched_snapshot snap;
    int ready = 0;

    if (g_job.deadline_ns) {
        syscall(SYS_futex, &g_job, TIMPANI_TT_COMPLETE_OP, 1, NULL, NULL,
                TIMPANI_TT_COMPLETE_BITSET);
        g_job.deadline_ns = 0;
    }

    if (g_shm) {
        ready = ttsched_shm_read(g_shm, g_name, &snap);
        report_version_skew(g_shm, &snap);
        /* magic 0: timpani-n stopped, restarted or is publishing. Map the
         * current object again so that a re-created SHM is picked up. A
         * version skew keeps the mapping: re-mapping would only re-report. */
        if (!ready && !snap.magic_ok) unmap_shm();
    }
    if (!g_shm) {
        ttsched_init();
        if (g_shm) {
            ready = ttsched_shm_read(g_shm, g_name, &snap);
            report_version_skew(g_shm, &snap);
        }
    }
    if (!ready || snap.idx < 0) {
        /* Not published, being published, removed or cleared. */
        if (ready) load_task_name();
        usleep(1000);
        return -1;
    }

    /* Only an advance of this task's own counter in a stable publication is
     * a job. Publication, control and signal wakes are re-checked. */
    for (;;) {
        enum ttsched_wake wake =
            ttsched_shm_wait(g_shm, g_name, &snap, wait_counter, NULL);
        if (wake == TTSCHED_WAKE_JOB) {
            uint64_t deadline = 0;
            enum ttsched_release_status status;
            if (!g_has_releases) return 0;
            status = load_release_deadline(&snap, &deadline);
            if (status == TTSCHED_RELEASE_READY) {
                g_job.deadline_ns = deadline;
                return 0;
            }
            if (status == TTSCHED_RELEASE_RETRY) {
                /* Writer stayed mid-update past the retry budget; fail this
                 * wait without consuming the pending release counter. */
                return -1;
            }
            /* Counter-only wake-ups from a table publication are not jobs. */
            if (!ttsched_shm_read(g_shm, g_name, &snap) || snap.idx < 0) {
                if (!snap.magic_ok) unmap_shm();
                return -1;
            }
            continue;
        }
        if (wake == TTSCHED_WAKE_FAILED) usleep(1000);
        if (!snap.magic_ok) unmap_shm();
        return -1;
    }
}
