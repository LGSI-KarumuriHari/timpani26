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

#include "timpani_data_shm_proto.h"
#include "timpani_protocol_exclusion.h"
#include "tt_completion.h"
#include "ttsched_shm.h"

#define TTSCHED_WAIT_RECHECK_NS 100000000L
#define TTSCHED_NS_PER_SEC 1000000000ULL

static uint64_t monotonic_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * TTSCHED_NS_PER_SEC + (uint64_t)now.tv_nsec;
}

struct data_target_binding {
    uint64_t instance;
    uint64_t publication_generation;
    uint32_t tt_generation;
    uint32_t slot;
    uint32_t authorized;
    uint32_t prepublished;
};

static __thread struct data_target_binding
    g_target_bindings[TIMPANI_DATA_MAX_TASKS];

static __thread volatile struct timpani_ttsched_shm* g_shm = NULL;
static __thread volatile struct timpani_data_shm* g_data_shm = NULL;
static __thread struct timpani_event_probe g_event_probe = {.slot = -1};
static __thread char g_name[TTSCHED_NAME_LEN]; /* PR_GET_NAME of this thread */
static __thread int g_has_releases;
static __thread int g_data_writable;
static __thread int g_data_init_errno;
static __thread int g_data_idx = -1;
static __thread uint64_t g_data_instance_id;
static __thread uint64_t g_data_publication_generation;
static __thread uint32_t g_data_dispatch_cursor;
static __thread int g_data_dispatch_synced;
static __thread int g_data_has_consumed_token;
static __thread uint32_t g_data_consumed_token;
static __thread int g_data_late_attach;
static __thread int g_data_attached_before_publish;
static __thread int g_data_instance_bound;
static __thread int g_data_object_seen;
static __thread uint32_t g_data_bound_tt_generation;
static __thread dev_t g_data_mapping_device;
static __thread ino_t g_data_mapping_inode;
static __thread dev_t g_data_last_device;
static __thread ino_t g_data_last_inode;
static __thread uint64_t g_data_last_instance;
static __thread int g_data_allow_attach_retry;
static __thread enum {
    DATA_ROLE_UNKNOWN = 0,
    DATA_ROLE_ORDINARY_TT,
    DATA_ROLE_PIPELINE_TT_SOURCE,
    DATA_ROLE_PIPELINE_OTHER,
} g_data_role;
static __thread struct timpani_tt_completion g_job;
static __thread uint64_t g_tt_wait_deadline_ns;
#ifdef TIMPANI_TEST_HOOKS
static __thread void (*g_test_wait_snapshot_hook)(void*);
static __thread void* g_test_wait_snapshot_context;
static __thread void (*g_test_source_after_cas_hook)(void*);
static __thread void* g_test_source_after_cas_context;
static __thread void (*g_test_fanout_before_publish_hook)(void*);
static __thread void* g_test_fanout_before_publish_context;
static __thread void (*g_test_fanout_before_mutation_hook)(void*);
static __thread void* g_test_fanout_before_mutation_context;
#endif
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
                "libttsched: %s version skew: the daemon "
                "published protocol version %u but this library expects "
                "%u. The workload will not run until the daemon and the "
                "library are upgraded together.\n",
                TIMPANI_TTSCHED_SHM_NAME,
                (unsigned)__atomic_load_n(&shm->version, __ATOMIC_RELAXED),
                (unsigned)TIMPANI_TTSCHED_VERSION);
    }
}

_Static_assert(TIMPANI_TT_COMPLETE_OP ==
                   (FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG),
               "TT completion must use a private futex wake");

#ifdef TIMPANI_TEST_HOOKS
void ttsched_test_set_wait_snapshot_hook(void (*hook)(void*), void* context)
{
    g_test_wait_snapshot_hook = hook;
    g_test_wait_snapshot_context = context;
}

void ttsched_test_set_source_after_cas_hook(void (*hook)(void*), void* context)
{
    g_test_source_after_cas_hook = hook;
    g_test_source_after_cas_context = context;
}

void ttsched_test_set_fanout_before_publish_hook(void (*hook)(void*),
                                                 void* context)
{
    g_test_fanout_before_publish_hook = hook;
    g_test_fanout_before_publish_context = context;
}

void ttsched_test_set_fanout_before_mutation_hook(void (*hook)(void*),
                                                  void* context)
{
    g_test_fanout_before_mutation_hook = hook;
    g_test_fanout_before_mutation_context = context;
}
#endif

static void load_task_name(void)
{
    memset(g_name, 0, sizeof(g_name));
    prctl(PR_GET_NAME, g_name, 0, 0, 0);
    g_name[TTSCHED_NAME_LEN - 1] = '\0';
}

static void unmap_data_shm(void)
{
    if (g_data_shm) {
        munmap((void*)g_data_shm, sizeof(struct timpani_data_shm));
        g_data_shm = NULL;
    }
}

static void reset_data_tls(void)
{
    g_data_writable = 0;
    g_data_init_errno = 0;
    g_data_idx = -1;
    g_data_instance_id = 0;
    g_data_publication_generation = 0;
    g_data_dispatch_cursor = 0;
    g_data_dispatch_synced = 0;
    g_data_has_consumed_token = 0;
    g_data_consumed_token = 0;
    g_data_late_attach = 0;
    g_data_attached_before_publish = 0;
    g_data_instance_bound = 0;
    g_data_bound_tt_generation = 0;
    g_data_mapping_device = 0;
    g_data_mapping_inode = 0;
    g_data_role = DATA_ROLE_UNKNOWN;
}

static void unmap_shm(void)
{
    if (g_shm) {
        munmap((void*)g_shm, sizeof(struct timpani_ttsched_shm));
        g_shm = NULL;
    }
}

static void data_note_instance(uint64_t instance)
{
    if (g_data_last_instance != 0ULL && g_data_last_instance != instance)
        memset(g_target_bindings, 0, sizeof(g_target_bindings));
    g_data_last_instance = instance;
}

static void data_mark_targets_prepublication(void)
{
    struct ttsched_snapshot snap;
    uint32_t i;

    if (g_data_object_seen || !g_shm ||
        !ttsched_shm_read(g_shm, g_name, &snap) || !snap.valid)
        return;
    for (i = 0; i < __atomic_load_n(&g_shm->n_tasks, __ATOMIC_ACQUIRE) &&
                i < TIMPANI_DATA_MAX_TASKS;
         ++i) {
        g_target_bindings[i].slot = i;
        g_target_bindings[i].tt_generation = snap.generation;
        g_target_bindings[i].prepublished = 1;
        g_target_bindings[i].authorized = 0;
    }
}

static void data_classify_mapped_role(const struct ttsched_snapshot* snap)
{
    volatile struct timpani_data_header* header;
    volatile struct timpani_data_slot* slot;
    uint32_t n_tasks;

    if (!g_data_shm || !snap || !snap->valid || snap->idx < 0) return;
    header = &g_data_shm->header;
    if (timpani_data_ld32(&header->magic) != TIMPANI_DATA_MAGIC ||
        __atomic_load_n(&header->abi_version, __ATOMIC_ACQUIRE) !=
            TIMPANI_DATA_ABI_VERSION ||
        timpani_data_ld32(&header->abi_size) != sizeof(*g_data_shm) ||
        (timpani_data_ld32(&header->publication_guard) &
         TIMPANI_DATA_PUB_WRITER_PENDING) != 0U ||
        timpani_data_ld64(&header->publication_generation) == 0ULL ||
        (timpani_data_ld64(&header->publication_generation) & 1ULL) != 0ULL ||
        timpani_data_ld64(&header->instance_id) == 0ULL ||
        timpani_data_ld64(&header->schedule_generation) != snap->generation)
        return;
    n_tasks = __atomic_load_n(&header->n_pipeline_tasks, __ATOMIC_ACQUIRE);
    if (n_tasks > TIMPANI_DATA_MAX_TASKS) return;
    if ((uint32_t)snap->idx >= n_tasks) {
        g_data_role = DATA_ROLE_ORDINARY_TT;
        return;
    }
    slot = &g_data_shm->pipeline[snap->idx];
    g_data_role = slot->required_mask == 0U && slot->num_out_edges != 0U &&
                          slot->execution_model == TIMPANI_DATA_EXEC_TT
                      ? DATA_ROLE_PIPELINE_TT_SOURCE
                      : DATA_ROLE_PIPELINE_OTHER;
}

static void init_data_shm(void)
{
    struct stat status;
    void* addr;
    int fd;
    const dev_t old_device = g_data_last_device;
    const ino_t old_inode = g_data_last_inode;

    unmap_data_shm();
    reset_data_tls();
    (void)timpani_event_probe_attach(&g_event_probe, g_name);
    if (g_shm) {
        struct ttsched_snapshot snap;
        if (ttsched_shm_read(g_shm, g_name, &snap) && snap.valid)
            g_data_bound_tt_generation = snap.generation;
    }
    if (timpani_event_probe_active(&g_event_probe)) {
        g_data_init_errno = EEXIST;
        return;
    }
    fd = shm_open(TIMPANI_DATA_NAME, O_RDWR, 0660);
    if (fd >= 0) {
        g_data_writable = 1;
    } else {
        fd = shm_open(TIMPANI_DATA_NAME, O_RDONLY, 0660);
    }
    if (fd < 0) {
        g_data_init_errno = errno;
        g_data_role = DATA_ROLE_UNKNOWN;
        g_data_attached_before_publish = 1;
        data_mark_targets_prepublication();
        return;
    }
    if (fstat(fd, &status) != 0) {
        g_data_init_errno = errno;
        close(fd);
        return;
    }
    if (status.st_size != (off_t)sizeof(struct timpani_data_shm)) {
        g_data_init_errno = ENOTSUP;
        close(fd);
        return;
    }
    if (old_device != 0 &&
        (old_device != status.st_dev || old_inode != status.st_ino)) {
        memset(g_target_bindings, 0, sizeof(g_target_bindings));
    }
    g_data_mapping_device = status.st_dev;
    g_data_mapping_inode = status.st_ino;
    g_data_last_device = status.st_dev;
    g_data_last_inode = status.st_ino;
    addr = mmap(NULL, sizeof(struct timpani_data_shm),
                g_data_writable ? PROT_READ | PROT_WRITE : PROT_READ,
                MAP_SHARED, fd, 0);
    close(fd);
    if (addr == MAP_FAILED) {
        g_data_init_errno = errno;
        return;
    }
    g_data_shm = (volatile struct timpani_data_shm*)addr;
    if (g_shm) {
        struct ttsched_snapshot classified;
        if (ttsched_shm_read(g_shm, g_name, &classified) && classified.valid)
            data_classify_mapped_role(&classified);
    }
    if (g_shm) {
        struct ttsched_snapshot snap;
        uint64_t publication_generation;
        uint64_t instance_id;
        volatile struct timpani_data_header* header = &g_data_shm->header;

        if (ttsched_shm_read(g_shm, g_name, &snap) && snap.valid &&
            snap.idx >= 0 &&
            timpani_data_ld32(&header->magic) == TIMPANI_DATA_MAGIC &&
            __atomic_load_n(&header->abi_version, __ATOMIC_ACQUIRE) ==
                TIMPANI_DATA_ABI_VERSION &&
            timpani_data_ld32(&header->abi_size) ==
                sizeof(struct timpani_data_shm)) {
            publication_generation =
                timpani_data_ld64(&header->publication_generation);
            instance_id = timpani_data_ld64(&header->instance_id);
            if ((publication_generation & 1ULL) == 0ULL &&
                publication_generation != 0ULL && instance_id != 0ULL &&
                (timpani_data_ld32(&header->publication_guard) &
                 TIMPANI_DATA_PUB_WRITER_PENDING) == 0U &&
                timpani_data_ld64(&header->schedule_generation) ==
                    snap.generation) {
                const uint32_t n_tasks = __atomic_load_n(
                    &header->n_pipeline_tasks, __ATOMIC_ACQUIRE);
                if ((uint32_t)snap.idx >= n_tasks) {
                    g_data_role = DATA_ROLE_ORDINARY_TT;
                    g_data_object_seen = 1;
                    data_note_instance(instance_id);
                    return;
                }
                if (n_tasks <= TIMPANI_DATA_MAX_TASKS) {
                    volatile struct timpani_data_slot* slot =
                        &g_data_shm->pipeline[snap.idx];
                    const uint64_t ready =
                        timpani_data_ld64(&slot->ready_state);
                    const uint32_t dispatch =
                        timpani_data_ld32(&slot->dispatch_counter);
                    g_data_role =
                        slot->required_mask == 0U &&
                                slot->num_out_edges != 0U &&
                                slot->execution_model == TIMPANI_DATA_EXEC_TT
                            ? DATA_ROLE_PIPELINE_TT_SOURCE
                            : DATA_ROLE_PIPELINE_OTHER;
                    g_data_idx = snap.idx;
                    g_data_instance_id = instance_id;
                    g_data_publication_generation = publication_generation;
                    g_data_late_attach = ready != 0ULL || dispatch != 0U;
                    g_data_instance_bound = !g_data_late_attach;
                    g_data_object_seen = 1;
                    data_note_instance(instance_id);
                    g_data_attached_before_publish = 0;
                    return;
                }
            }
        }
    }
    if (timpani_data_ld32(&g_data_shm->header.magic) != TIMPANI_DATA_MAGIC ||
        timpani_data_ld64(&g_data_shm->header.publication_generation) == 0ULL ||
        (timpani_data_ld64(&g_data_shm->header.publication_generation) &
         1ULL) != 0ULL ||
        timpani_data_ld64(&g_data_shm->header.instance_id) == 0ULL) {
        g_data_attached_before_publish = 1;
        data_mark_targets_prepublication();
    } else {
        g_data_object_seen = 1;
        data_note_instance(timpani_data_ld64(&g_data_shm->header.instance_id));
    }
}

static void map_tt_shm(void)
{
    struct stat status;
    void* addr;
    int fd;

    if (g_shm) return;
    fd = shm_open(TIMPANI_TTSCHED_SHM_NAME, O_RDONLY, 0666);
    if (fd < 0) return;
    g_has_releases =
        fstat(fd, &status) == 0 &&
        status.st_size >= (off_t)sizeof(struct timpani_ttsched_shm);
    addr = mmap(NULL, sizeof(struct timpani_ttsched_shm), PROT_READ, MAP_SHARED,
                fd, 0);
    close(fd);
    if (addr != MAP_FAILED) g_shm = (volatile struct timpani_ttsched_shm*)addr;
}

void ttsched_refresh_protocol_probes(void)
{
    if (!g_event_probe.shm)
        (void)timpani_event_probe_attach(&g_event_probe, g_name);
}

void ttsched_init(void)
{
    unmap_shm();
    /* The slot itself is looked up on every wait: the schedule may not be
     * published yet. */
    load_task_name();
    map_tt_shm();
    init_data_shm();
}

static int data_fail(int error);
static int data_pending_tt_source(const struct ttsched_snapshot* snap,
                                  uint64_t* deadline_ns);
static int data_wait_pair_current(void);
static int data_slot_is_pipeline_candidate(int idx);

static int data_reclassify_mapped(const struct ttsched_snapshot* snap)
{
    volatile struct timpani_data_header* header;
    volatile struct timpani_data_slot* slot;
    uint64_t data_generation;
    uint64_t instance;
    uint32_t n_tasks;

    if (!g_data_shm || snap->idx < 0) return 0;
    header = &g_data_shm->header;
    data_generation = timpani_data_ld64(&header->publication_generation);
    instance = timpani_data_ld64(&header->instance_id);
    n_tasks = __atomic_load_n(&header->n_pipeline_tasks, __ATOMIC_ACQUIRE);
    if (timpani_data_ld32(&header->magic) != TIMPANI_DATA_MAGIC ||
        __atomic_load_n(&header->abi_version, __ATOMIC_ACQUIRE) !=
            TIMPANI_DATA_ABI_VERSION ||
        timpani_data_ld32(&header->abi_size) != sizeof(*g_data_shm) ||
        (timpani_data_ld32(&header->publication_guard) &
         TIMPANI_DATA_PUB_WRITER_PENDING) != 0U ||
        data_generation == 0ULL || (data_generation & 1ULL) != 0ULL ||
        instance == 0ULL || n_tasks > TIMPANI_DATA_MAX_TASKS ||
        timpani_data_ld64(&header->schedule_generation) != snap->generation)
        return 0;
    g_data_bound_tt_generation = snap->generation;
    if ((uint32_t)snap->idx >= n_tasks) {
        g_data_role = DATA_ROLE_ORDINARY_TT;
        return 1;
    }
    slot = &g_data_shm->pipeline[snap->idx];
    g_data_role = slot->required_mask == 0U && slot->num_out_edges != 0U &&
                          slot->execution_model == TIMPANI_DATA_EXEC_TT
                      ? DATA_ROLE_PIPELINE_TT_SOURCE
                      : DATA_ROLE_PIPELINE_OTHER;
    g_data_idx = snap->idx;
    g_data_instance_id = instance;
    g_data_publication_generation = data_generation;
    g_data_instance_bound = 1;
    g_data_object_seen = 1;
    data_note_instance(instance);
    g_data_late_attach = 0;
    g_data_attached_before_publish = 0;
    g_data_dispatch_cursor = 0;
    g_data_dispatch_synced = 0;
    g_data_has_consumed_token = 0;
    g_data_consumed_token = 0;
    return 1;
}

static void data_refresh_binding(const struct ttsched_snapshot* snap)
{
    if (g_data_bound_tt_generation == snap->generation) return;
    if (g_data_allow_attach_retry) {
        init_data_shm();
        return;
    }
    if (data_reclassify_mapped(snap)) return;
    g_data_role = DATA_ROLE_UNKNOWN;
    g_data_idx = -1;
    g_data_instance_id = 0;
    g_data_publication_generation = 0;
    g_data_instance_bound = 0;
    g_data_dispatch_cursor = 0;
    g_data_dispatch_synced = 0;
    g_data_has_consumed_token = 0;
    g_data_consumed_token = 0;
}

static int wait_counter(const volatile uint32_t* word, uint32_t expected,
                        void* ctx)
{
    struct timespec timeout;
    uint64_t now;
    int pair_result;

    (void)ctx;
    now = monotonic_ns();
    if (g_tt_wait_deadline_ns && now >= g_tt_wait_deadline_ns)
        return data_fail(EAGAIN);
    timeout.tv_sec = 0;
    timeout.tv_nsec = TTSCHED_WAIT_RECHECK_NS;
    if (g_tt_wait_deadline_ns &&
        g_tt_wait_deadline_ns - now < (uint64_t)timeout.tv_nsec) {
        timeout.tv_sec = 0;
        timeout.tv_nsec = (long)(g_tt_wait_deadline_ns - now);
    }
    if (syscall(SYS_futex, (uint32_t*)word, FUTEX_WAIT, expected, &timeout,
                NULL, 0) == 0)
        pair_result = data_wait_pair_current();
    else if (errno == ETIMEDOUT)
        pair_result = data_wait_pair_current();
    else if (errno == EAGAIN || errno == EINTR)
        return 0;
    else
        return -1;
    if (pair_result != 0) return -1;
    if (g_tt_wait_deadline_ns && monotonic_ns() >= g_tt_wait_deadline_ns)
        return data_fail(EAGAIN);
    return 0;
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

static int ttsched_wait_next_period_internal(void)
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
        errno = EAGAIN;
        return -1;
    }

    data_refresh_binding(&snap);
#ifdef TIMPANI_TEST_HOOKS
    if (g_test_wait_snapshot_hook)
        g_test_wait_snapshot_hook(g_test_wait_snapshot_context);
#endif

    /* A 009 L1 Source can be released before this call snapshots the 011
     * counter. Consume that already-pending paired release without changing
     * ordinary TT wait semantics. */
    {
        uint64_t pending_deadline = 0;
        int pending = data_pending_tt_source(&snap, &pending_deadline);
        if (pending > 0) {
            g_job.deadline_ns = pending_deadline;
            return 0;
        }
        if (pending < 0) return -1;
    }

    /* Only an advance of this task's own counter in a stable publication is
     * a job. Publication, control and signal wakes are re-checked. */
    for (;;) {
        enum ttsched_wake wake =
            ttsched_shm_wait(g_shm, g_name, &snap, wait_counter, NULL);
        if (snap.valid) data_refresh_binding(&snap);
        if (wake == TTSCHED_WAKE_JOB) {
            uint64_t deadline = 0;
            enum ttsched_release_status status;
            /* A latched ordinary role was proven outside the pipeline by
             * a fully valid 009 table. The independent 009 object may be
             * retired or corrupted later without touching this 011 job. */
            if (g_data_role != DATA_ROLE_ORDINARY_TT) {
                const int pending = data_pending_tt_source(&snap, &deadline);
                if (pending > 0) {
                    g_job.deadline_ns = deadline;
                    return 0;
                }
                if (pending < 0) return -1;
                if (g_data_role == DATA_ROLE_PIPELINE_TT_SOURCE ||
                    data_slot_is_pipeline_candidate(snap.idx))
                    return data_fail(ESTALE);
            }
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
        if (wake == TTSCHED_WAKE_FAILED) {
            const int wait_error = errno;
            usleep(1000);
            if (wait_error != 0) errno = wait_error;
        }
        if (!snap.magic_ok) unmap_shm();
        if (errno != ESTALE && errno != EEXIST && errno != ENOTSUP &&
            errno != EINVAL && errno != ENOENT && errno != EACCES)
            errno = EAGAIN;
        return -1;
    }
}

int ttsched_wait_next_period(void)
{
    int result;

    g_tt_wait_deadline_ns = 0;
    result = ttsched_wait_next_period_internal();
    g_tt_wait_deadline_ns = 0;
    return result;
}

int ttsched_wait_next_period_until(uint64_t deadline_monotonic_ns)
{
    int result;

    g_tt_wait_deadline_ns = deadline_monotonic_ns;
    result = ttsched_wait_next_period_internal();
    g_tt_wait_deadline_ns = 0;
    return result;
}

/* ---- DDR-009 Data-Driven client protocol ---- */

static int data_fail(int error)
{
    errno = error;
    return -1;
}

static void data_guard_exit(volatile struct timpani_data_shm* data)
{
    timpani_data_commit_exit((struct timpani_data_shm*)data);
}
static int data_read_stable_pair(struct ttsched_snapshot* tt_snapshot,
                                 uint32_t* data_slot, uint64_t* data_generation,
                                 uint64_t* instance_id)
{
    volatile struct timpani_data_header* header;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t n_tasks;

    if (!g_shm && g_data_allow_attach_retry) map_tt_shm();
    if (!g_shm) return data_fail(ENOENT);
    if (!g_data_shm && !g_data_instance_bound &&
        g_data_role == DATA_ROLE_UNKNOWN && g_data_allow_attach_retry)
        init_data_shm();
    if (!g_data_shm)
        return data_fail(g_data_init_errno != 0 ? g_data_init_errno : ENOTSUP);
    if (!ttsched_shm_read(g_shm, g_name, tt_snapshot)) {
        const uint32_t generation =
            __atomic_load_n(&g_shm->generation, __ATOMIC_ACQUIRE);
        return data_fail((generation & 1U) != 0U ? EAGAIN : ESTALE);
    }
    if (tt_snapshot->idx < 0 ||
        (unsigned)tt_snapshot->idx >= TIMPANI_DATA_MAX_TASKS)
        return data_fail(ENOENT);

    header = &g_data_shm->header;
    if (timpani_data_ld32(&header->magic) != TIMPANI_DATA_MAGIC)
        return data_fail(
            !g_data_instance_bound && g_data_attached_before_publish ? EAGAIN
                                                                     : ESTALE);
    if (__atomic_load_n(&header->abi_version, __ATOMIC_ACQUIRE) !=
        TIMPANI_DATA_ABI_VERSION)
        return data_fail(ENOTSUP);
    if (timpani_data_ld32(&header->abi_size) != sizeof(struct timpani_data_shm))
        return data_fail(EINVAL);
    if ((timpani_data_ld32(&header->publication_guard) &
         TIMPANI_DATA_PUB_WRITER_PENDING) != 0U)
        return data_fail(EAGAIN);

    data_gen = timpani_data_ld64(&header->publication_generation);
    inst = timpani_data_ld64(&header->instance_id);
    if (data_gen == 0ULL || inst == 0ULL) return data_fail(ESTALE);
    if ((data_gen & 1ULL) != 0ULL) return data_fail(EAGAIN);
    if (tt_snapshot->generation == 0U ||
        timpani_data_ld64(&header->schedule_generation) !=
            tt_snapshot->generation)
        return data_fail(ESTALE);

    n_tasks = __atomic_load_n(&header->n_pipeline_tasks, __ATOMIC_ACQUIRE);
    if (n_tasks > TIMPANI_DATA_MAX_TASKS) return data_fail(EINVAL);
    if ((uint32_t)tt_snapshot->idx >= n_tasks) {
        g_data_role = DATA_ROLE_ORDINARY_TT;
        return data_fail(ENOENT);
    }
    if (g_data_instance_id != 0ULL && g_data_instance_id != inst)
        return data_fail(ESTALE);
    if (g_data_publication_generation != 0ULL &&
        g_data_publication_generation != data_gen)
        return data_fail(ESTALE);
    if (timpani_data_ld32(&header->magic) != TIMPANI_DATA_MAGIC ||
        timpani_data_ld64(&header->publication_generation) != data_gen ||
        timpani_data_ld64(&header->instance_id) != inst ||
        timpani_data_ld64(&header->schedule_generation) !=
            tt_snapshot->generation)
        return data_fail(ESTALE);
    {
        struct ttsched_snapshot closing_tt;
        if (!ttsched_shm_read(g_shm, g_name, &closing_tt) ||
            !closing_tt.valid || closing_tt.idx != tt_snapshot->idx ||
            closing_tt.generation != tt_snapshot->generation)
            return data_fail(ESTALE);
    }

    if (g_data_idx < 0 && !g_data_attached_before_publish) {
        const uint64_t ready = timpani_data_ld64(
            &g_data_shm->pipeline[tt_snapshot->idx].ready_state);
        const uint32_t dispatch = timpani_data_ld32(
            &g_data_shm->pipeline[tt_snapshot->idx].dispatch_counter);
        g_data_late_attach = ready != 0ULL || dispatch != 0U;
    }
    if (g_data_late_attach) return data_fail(ENOTSUP);
    g_data_idx = tt_snapshot->idx;
    g_data_instance_id = inst;
    g_data_publication_generation = data_gen;
    g_data_instance_bound = 1;
    g_data_object_seen = 1;
    data_note_instance(inst);
    g_data_attached_before_publish = 0;
    if (g_data_role == DATA_ROLE_UNKNOWN) {
        const volatile struct timpani_data_slot* slot =
            &g_data_shm->pipeline[tt_snapshot->idx];
        g_data_role = slot->required_mask == 0U && slot->num_out_edges != 0U &&
                              slot->execution_model == TIMPANI_DATA_EXEC_TT
                          ? DATA_ROLE_PIPELINE_TT_SOURCE
                          : DATA_ROLE_PIPELINE_OTHER;
    }
    if (data_slot) *data_slot = (uint32_t)tt_snapshot->idx;
    if (data_generation) *data_generation = data_gen;
    if (instance_id) *instance_id = inst;
    return 0;
}

static int data_pair_alive(uint64_t expected_data_gen,
                           uint64_t expected_instance, uint32_t expected_tt_gen)
{
    struct ttsched_snapshot snap;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t slot;

    if (data_read_stable_pair(&snap, &slot, &data_gen, &inst) != 0) return -1;
    if (data_gen != expected_data_gen || inst != expected_instance ||
        snap.generation != expected_tt_gen || slot != (uint32_t)g_data_idx)
        return data_fail(ESTALE);
    return 0;
}

static int data_preflight_named_target(uint32_t slot, uint64_t instance,
                                       uint64_t data_generation,
                                       uint32_t tt_generation,
                                       struct data_target_binding* provisional)
{
    const struct data_target_binding* binding = &g_target_bindings[slot];
    volatile struct timpani_data_slot* target;
    uint64_t ready;
    uint32_t dispatch;

    if (slot >= TIMPANI_DATA_MAX_TASKS || !provisional)
        return data_fail(EINVAL);
    if (binding->authorized && binding->slot == slot &&
        binding->instance == instance &&
        binding->publication_generation == data_generation &&
        binding->tt_generation == tt_generation) {
        *provisional = *binding;
        return 0;
    }

    target = &g_data_shm->pipeline[slot];
    ready = timpani_data_ld64(&target->ready_state);
    dispatch = timpani_data_ld32(&target->dispatch_counter);
    if (!(binding->prepublished && binding->slot == slot &&
          binding->tt_generation == tt_generation) &&
        (ready != 0ULL || dispatch != 0U))
        return data_fail(ENOTSUP);

    memset(provisional, 0, sizeof(*provisional));
    provisional->instance = instance;
    provisional->publication_generation = data_generation;
    provisional->tt_generation = tt_generation;
    provisional->slot = slot;
    return 0;
}

static void data_commit_named_target(
    const struct data_target_binding* provisional)
{
    struct data_target_binding* binding;

    if (!provisional || provisional->slot >= TIMPANI_DATA_MAX_TASKS) return;
    binding = &g_target_bindings[provisional->slot];
    *binding = *provisional;
    binding->authorized = 1;
}

static int data_read_stable_pair_named(const char* name,
                                       struct ttsched_snapshot* tt_snapshot,
                                       uint32_t* data_slot,
                                       uint64_t* data_generation,
                                       uint64_t* instance_id,
                                       struct data_target_binding* provisional)
{
    volatile struct timpani_data_header* header;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t n_tasks;

    if (!name || name[0] == '\0' ||
        strnlen(name, TTSCHED_NAME_LEN) == TTSCHED_NAME_LEN)
        return data_fail(EINVAL);
    if (!g_shm && g_data_allow_attach_retry) map_tt_shm();
    if (!g_shm) return data_fail(ENOENT);
    if (!g_data_shm && !g_data_instance_bound &&
        g_data_role == DATA_ROLE_UNKNOWN && g_data_allow_attach_retry)
        init_data_shm();
    if (!g_data_shm)
        return data_fail(g_data_init_errno != 0 ? g_data_init_errno : ENOTSUP);
    if (!ttsched_shm_read(g_shm, name, tt_snapshot)) {
        const uint32_t generation =
            __atomic_load_n(&g_shm->generation, __ATOMIC_ACQUIRE);
        return data_fail((generation & 1U) != 0U ? EAGAIN : ESTALE);
    }
    if (tt_snapshot->idx < 0 ||
        (unsigned)tt_snapshot->idx >= TIMPANI_DATA_MAX_TASKS)
        return data_fail(ENOENT);

    header = &g_data_shm->header;
    if (timpani_data_ld32(&header->magic) != TIMPANI_DATA_MAGIC)
        return data_fail(
            !g_data_instance_bound && g_data_attached_before_publish ? EAGAIN
                                                                     : ESTALE);
    if (__atomic_load_n(&header->abi_version, __ATOMIC_ACQUIRE) !=
        TIMPANI_DATA_ABI_VERSION)
        return data_fail(ENOTSUP);
    if (timpani_data_ld32(&header->abi_size) != sizeof(struct timpani_data_shm))
        return data_fail(EINVAL);
    if ((timpani_data_ld32(&header->publication_guard) &
         TIMPANI_DATA_PUB_WRITER_PENDING) != 0U)
        return data_fail(EAGAIN);

    data_gen = timpani_data_ld64(&header->publication_generation);
    inst = timpani_data_ld64(&header->instance_id);
    if (tt_snapshot->generation == 0U || data_gen == 0ULL || inst == 0ULL ||
        timpani_data_ld64(&header->schedule_generation) !=
            tt_snapshot->generation)
        return data_fail(ESTALE);
    if ((data_gen & 1ULL) != 0ULL) return data_fail(EAGAIN);
    n_tasks = __atomic_load_n(&header->n_pipeline_tasks, __ATOMIC_ACQUIRE);
    if (n_tasks > TIMPANI_DATA_MAX_TASKS ||
        (uint32_t)tt_snapshot->idx >= n_tasks)
        return data_fail(ENOENT);
    if (g_data_instance_id != 0ULL && g_data_instance_id != inst)
        return data_fail(ESTALE);
    if (g_data_publication_generation != 0ULL &&
        g_data_publication_generation != data_gen)
        return data_fail(ESTALE);
    if (timpani_data_ld32(&header->magic) != TIMPANI_DATA_MAGIC ||
        timpani_data_ld64(&header->publication_generation) != data_gen ||
        timpani_data_ld64(&header->instance_id) != inst ||
        timpani_data_ld64(&header->schedule_generation) !=
            tt_snapshot->generation)
        return data_fail(ESTALE);
    {
        struct ttsched_snapshot closing_tt;
        if (!ttsched_shm_read(g_shm, name, &closing_tt) || !closing_tt.valid ||
            closing_tt.idx != tt_snapshot->idx ||
            closing_tt.generation != tt_snapshot->generation)
            return data_fail(ESTALE);
    }
    data_note_instance(inst);
    if (provisional &&
        data_preflight_named_target((uint32_t)tt_snapshot->idx, inst, data_gen,
                                    tt_snapshot->generation, provisional) != 0)
        return -1;
    if (data_slot) *data_slot = (uint32_t)tt_snapshot->idx;
    if (data_generation) *data_generation = data_gen;
    if (instance_id) *instance_id = inst;
    return 0;
}

static int data_guard_enter_named(const char* name,
                                  struct ttsched_snapshot* snap, uint32_t* slot,
                                  uint64_t* data_gen, uint64_t* instance,
                                  struct data_target_binding* provisional)
{
    uint64_t expected_data_gen;
    uint64_t expected_instance;
    uint32_t expected_tt_gen;

    if (timpani_event_probe_has_binding(&g_event_probe, name))
        return data_fail(EEXIST);
    if (data_read_stable_pair_named(name, snap, slot, data_gen, instance,
                                    provisional) != 0)
        return -1;
    if (timpani_event_probe_has_binding(&g_event_probe, name))
        return data_fail(EEXIST);
    if (!g_data_writable) return data_fail(EACCES);
    expected_tt_gen = snap->generation;
    expected_data_gen = *data_gen;
    expected_instance = *instance;
    if (timpani_data_commit_enter((struct timpani_data_shm*)g_data_shm) != 0)
        return data_fail(ESTALE);
    if (data_read_stable_pair_named(name, snap, slot, data_gen, instance,
                                    provisional) != 0) {
        data_guard_exit((struct timpani_data_shm*)g_data_shm);
        return -1;
    }
    if (timpani_event_probe_has_binding(&g_event_probe, name)) {
        data_guard_exit((struct timpani_data_shm*)g_data_shm);
        return data_fail(EEXIST);
    }
    if (!g_data_writable || snap->generation != expected_tt_gen ||
        *data_gen != expected_data_gen || *instance != expected_instance ||
        !ttsched_shm_read_validate(g_shm, snap->generation)) {
        data_guard_exit((struct timpani_data_shm*)g_data_shm);
        return data_fail(ESTALE);
    }
    return 0;
}

static int data_guard_enter(struct ttsched_snapshot* snap, uint32_t* slot,
                            uint64_t* data_gen, uint64_t* instance)
{
    if (timpani_event_probe_active(&g_event_probe)) return data_fail(EEXIST);
    if (data_read_stable_pair(snap, slot, data_gen, instance) != 0) return -1;
    if (timpani_data_commit_enter((struct timpani_data_shm*)g_data_shm) != 0)
        return data_fail(ESTALE);
    if (data_pair_alive(*data_gen, *instance, snap->generation) != 0) {
        data_guard_exit((struct timpani_data_shm*)g_data_shm);
        return -1;
    }
    return 0;
}

static int data_read_exact_release(uint32_t slot, uint32_t token,
                                   uint64_t* deadline_out)
{
    const volatile struct timpani_tt_release* release;
    uint32_t before;
    uint32_t counter;
    uint64_t deadline;
    uint32_t after;
    unsigned attempt;

    release = &g_shm->releases[slot];
    for (attempt = 0; attempt < 1000; ++attempt) {
        before = __atomic_load_n(&release->version, __ATOMIC_SEQ_CST);
        counter = __atomic_load_n(&release->counter, __ATOMIC_SEQ_CST);
        deadline = __atomic_load_n(&release->deadline_ns, __ATOMIC_SEQ_CST);
        after = __atomic_load_n(&release->version, __ATOMIC_SEQ_CST);
        if (before == 0U && after == 0U) return data_fail(EAGAIN);
        if ((before & 1U) == 0U && before == after) {
            const uint32_t expected = (uint32_t)(token + 1U);
            if (counter == expected) {
                *deadline_out = deadline;
                return 0;
            }
            if (timpani_data_counter_ahead(expected, counter))
                return data_fail(EAGAIN);
            return data_fail(ESTALE);
        }
        if (attempt < 8)
            sched_yield();
        else
            usleep(1);
    }
    return data_fail(ESTALE);
}

static int data_wait_pair_current(void)
{
    struct ttsched_snapshot snap;
    uint64_t data_gen;
    uint64_t instance;
    uint32_t slot;

    if (timpani_event_probe_active(&g_event_probe)) return data_fail(EEXIST);
    if (g_shm && ttsched_shm_read(g_shm, g_name, &snap) && snap.valid)
        data_refresh_binding(&snap);
    if (g_data_role == DATA_ROLE_UNKNOWN &&
        data_read_stable_pair(&snap, &slot, &data_gen, &instance) != 0)
        return 0;
    if (g_data_role != DATA_ROLE_PIPELINE_TT_SOURCE) return 0;
    if (timpani_event_probe_active(&g_event_probe)) return data_fail(EEXIST);
    if (data_read_stable_pair(&snap, &slot, &data_gen, &instance) != 0)
        return errno == EAGAIN ? 0 : -1;
    return 0;
}

static int data_slot_is_pipeline_candidate(int idx)
{
    const volatile struct timpani_data_header* header;
    uint32_t n_tasks;

    if (!g_data_shm) return 0;
    if (idx < 0) return 0;
    header = &g_data_shm->header;
    if (timpani_data_ld32(&header->magic) != TIMPANI_DATA_MAGIC ||
        __atomic_load_n(&header->abi_version, __ATOMIC_ACQUIRE) !=
            TIMPANI_DATA_ABI_VERSION ||
        timpani_data_ld32(&header->abi_size) != sizeof(*g_data_shm))
        return -1;
    n_tasks = __atomic_load_n(&header->n_pipeline_tasks, __ATOMIC_ACQUIRE);
    if (n_tasks > TIMPANI_DATA_MAX_TASKS) return 1;
    return (uint32_t)idx < n_tasks ? 1 : 0;
}

static int data_pending_tt_source(const struct ttsched_snapshot* tt_snap,
                                  uint64_t* deadline_ns)
{
    struct ttsched_snapshot pair_snap;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t data_slot;
    volatile struct timpani_data_slot* slot;
    uint64_t state;
    uint32_t token;

    if (timpani_event_probe_active(&g_event_probe)) return data_fail(EEXIST);
    if (g_data_init_errno == EEXIST) return data_fail(EEXIST);
    if (g_data_role == DATA_ROLE_UNKNOWN) {
        const int pair_result =
            data_read_stable_pair(&pair_snap, &data_slot, &data_gen, &inst);
        if (pair_result != 0) {
            const int candidate = data_slot_is_pipeline_candidate(tt_snap->idx);
            if (candidate < 0) return -1;
            return candidate ? -1 : 0;
        }
    } else {
        if (g_data_role != DATA_ROLE_PIPELINE_TT_SOURCE) return 0;
        if (!g_data_shm) return 0;
        if (data_read_stable_pair(&pair_snap, &data_slot, &data_gen, &inst) !=
            0)
            return -1;
    }
    if (pair_snap.idx != tt_snap->idx ||
        pair_snap.generation != tt_snap->generation ||
        !ttsched_shm_read_validate(g_shm, pair_snap.generation))
        return data_fail(ESTALE);
    slot = &g_data_shm->pipeline[data_slot];
    if (slot->required_mask != 0U || slot->num_out_edges == 0U ||
        slot->execution_model != TIMPANI_DATA_EXEC_TT)
        return 0;
    state = timpani_data_ld64(&slot->ready_state);
    if (timpani_data_source_state(state) !=
            TIMPANI_DATA_SOURCE_STATE_PUBLISHED ||
        !timpani_data_source_has_token(state))
        return 0;
    token = timpani_data_ready_sequence(state);
    if (data_read_exact_release(data_slot, token, deadline_ns) != 0) return -1;
    {
        const uint32_t expected_counter = (uint32_t)(token + 1U);
        const uint32_t task_counter =
            __atomic_load_n(&g_shm->tasks[data_slot].counter, __ATOMIC_ACQUIRE);

        if (timpani_data_counter_ahead(expected_counter, task_counter))
            return data_fail(EAGAIN);
        if (task_counter != expected_counter) return data_fail(ESTALE);
    }
    if (data_pair_alive(data_gen, inst, pair_snap.generation) != 0) return -1;
    return 1;
}

int ttsched_release_source(const char* task_name, uint32_t job_token)
{
    volatile struct timpani_data_slot* slot;
    struct ttsched_snapshot snap;
    struct data_target_binding provisional = {0};
    uint64_t data_gen;
    uint64_t inst;
    uint32_t idx;
    uint64_t old;
    uint64_t next;
    int result = -1;

    if (!task_name || task_name[0] == '\0' ||
        strnlen(task_name, TTSCHED_NAME_LEN) == TTSCHED_NAME_LEN)
        return data_fail(EINVAL);
    if (timpani_event_probe_has_binding(&g_event_probe, task_name))
        return data_fail(EEXIST);
    g_data_allow_attach_retry = 0;
    if (data_guard_enter_named(task_name, &snap, &idx, &data_gen, &inst,
                               &provisional) != 0) {
        g_data_allow_attach_retry = 0;
        return -1;
    }
    g_data_allow_attach_retry = 0;
    slot = &g_data_shm->pipeline[idx];
    if (slot->execution_model != TIMPANI_DATA_EXEC_CBS ||
        slot->required_mask != 0U || slot->num_out_edges == 0U) {
        result = data_fail(EINVAL);
        goto out;
    }

    old = timpani_data_ld64(&slot->ready_state);
    for (;;) {
        const uint32_t old_token = timpani_data_ready_sequence(old);
        const uint32_t old_state = timpani_data_source_state(old);
        const int activated = timpani_data_source_has_token(old);
        uint32_t expected = activated ? (uint32_t)(old_token + 1U) : 0U;

        if (!activated && job_token != 0U) {
            result = data_fail(ESTALE);
            goto out;
        }
        if (activated && old_state != TIMPANI_DATA_SOURCE_STATE_FREE) {
            result = data_fail(old_token == job_token ? EALREADY : EAGAIN);
            goto out;
        }
        if (activated && job_token == old_token) {
            result = data_fail(EALREADY);
            goto out;
        }
        if (activated && job_token != expected) {
            result = data_fail(ESTALE);
            goto out;
        }
        next = timpani_data_source_word(job_token,
                                        TIMPANI_DATA_SOURCE_STATE_PUBLISHED);
        if (timpani_data_cas64(&slot->ready_state, &old, next)) {
#ifdef TIMPANI_TEST_HOOKS
            if (g_test_source_after_cas_hook)
                g_test_source_after_cas_hook(g_test_source_after_cas_context);
#endif
            struct ttsched_snapshot closing;
            uint64_t closing_data_gen;
            uint64_t closing_instance;
            uint32_t closing_slot;

            if (data_read_stable_pair_named(task_name, &closing, &closing_slot,
                                            &closing_data_gen,
                                            &closing_instance, NULL) != 0 ||
                closing.idx != snap.idx ||
                closing.generation != snap.generation || closing_slot != idx ||
                closing_data_gen != data_gen || closing_instance != inst ||
                !ttsched_shm_read_validate(g_shm, snap.generation)) {
                result = data_fail(ESTALE);
                goto out;
            }
            data_commit_named_target(&provisional);
            result = 0;
            goto out;
        }
    }
out:
    data_guard_exit((struct timpani_data_shm*)g_data_shm);
    return result;
}

int ttsched_current_job_token(uint32_t* job_token)
{
    volatile struct timpani_data_slot* slot;
    struct ttsched_snapshot snap;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t idx;
    uint64_t old;
    uint64_t next;
    int result = -1;

    if (!job_token) return data_fail(EINVAL);
    if (!g_data_writable) return data_fail(EACCES);
    if (data_guard_enter(&snap, &idx, &data_gen, &inst) != 0) return -1;
    slot = &g_data_shm->pipeline[idx];
    if (slot->required_mask != 0U || slot->num_out_edges == 0U) {
        result = data_fail(EINVAL);
        goto out;
    }
    old = timpani_data_ld64(&slot->ready_state);
    if (timpani_data_source_state(old) != TIMPANI_DATA_SOURCE_STATE_PUBLISHED) {
        result = data_fail(EAGAIN);
        goto out;
    }
    if (data_pair_alive(data_gen, inst, snap.generation) != 0) {
        result = -1;
        goto out;
    }
    next = timpani_data_source_word(timpani_data_ready_sequence(old),
                                    TIMPANI_DATA_SOURCE_STATE_CLAIMED);
    if (!timpani_data_cas64(&slot->ready_state, &old, next)) {
        result = data_fail(EAGAIN);
        goto out;
    }
    if (data_pair_alive(data_gen, inst, snap.generation) != 0) {
        result = -1;
        goto out;
    }
    *job_token = timpani_data_ready_sequence(next);
    result = 0;
out:
    data_guard_exit((struct timpani_data_shm*)g_data_shm);
    return result;
}

struct data_wake {
    uint32_t slot;
    int needed;
};

int ttsched_signal_ready(uint32_t job_token)
{
    volatile struct timpani_data_slot* own;
    struct ttsched_snapshot snap;
    struct data_wake wakes[TIMPANI_DATA_MAX_OUT_EDGES] = {{0, 0}};
    uint64_t data_gen;
    uint64_t inst;
    uint32_t idx;
    uint16_t edge_count;
    uint16_t e;
    int result = -1;
    int wake_count = 0;
    int edge_converged[TIMPANI_DATA_MAX_OUT_EDGES] = {0};

    if (!g_data_writable) return data_fail(EACCES);
    if (data_guard_enter(&snap, &idx, &data_gen, &inst) != 0) return -1;
    own = &g_data_shm->pipeline[idx];
    edge_count = own->num_out_edges;
    if (edge_count > TIMPANI_DATA_MAX_OUT_EDGES) {
        result = data_fail(EINVAL);
        goto out;
    }

    if (edge_count == 0U) {
        if (!g_data_has_consumed_token || g_data_consumed_token != job_token) {
            result = data_fail(EAGAIN);
            goto out;
        }
        result = 0;
        goto out;
    }

    if (own->required_mask == 0U) {
        uint64_t state = timpani_data_ld64(&own->ready_state);
        uint32_t state_kind = timpani_data_source_state(state);
        uint32_t state_token = timpani_data_ready_sequence(state);

        if (state_kind == TIMPANI_DATA_SOURCE_STATE_PUBLISHED) {
            result = data_fail(EAGAIN);
            goto out;
        }
        if (state_kind != TIMPANI_DATA_SOURCE_STATE_CLAIMED ||
            state_token != job_token) {
            result = data_fail(ESTALE);
            goto out;
        }
    } else {
        if (!g_data_has_consumed_token) {
            result = data_fail(EAGAIN);
            goto out;
        }
        if (g_data_consumed_token != job_token) {
            result = data_fail(ESTALE);
            goto out;
        }
    }

    /* Preflight the whole fan-out before the first destination mutation. */
    for (e = 0; e < edge_count; ++e) {
        const struct timpani_data_out_edge edge = own->out_edges[e];
        volatile struct timpani_data_slot* dest;
        uint64_t state;
        uint32_t ready_seq;
        uint32_t bit;

        if (edge.dst_slot_idx >= g_data_shm->header.n_pipeline_tasks ||
            edge.dst_slot_idx == idx || edge.bit_idx >= 16U) {
            result = data_fail(EINVAL);
            goto out;
        }
        dest = &g_data_shm->pipeline[edge.dst_slot_idx];
        if (dest->trigger_mode != TIMPANI_DATA_TRIG_ALL ||
            (dest->execution_model != TIMPANI_DATA_EXEC_TT &&
             dest->execution_model != TIMPANI_DATA_EXEC_CBS)) {
            result = data_fail(EINVAL);
            goto out;
        }
        state = timpani_data_ld64(&dest->ready_state);
        ready_seq = timpani_data_ready_sequence(state);
        bit = 1U << edge.bit_idx;
        if ((dest->required_mask & ~(uint32_t)TIMPANI_DATA_READY_MASK) != 0U) {
            result = data_fail(EINVAL);
            goto out;
        }
        if ((dest->required_mask & bit) == 0U) {
            result = data_fail(EINVAL);
            goto out;
        }
        if (ready_seq == (uint32_t)(job_token + 1U)) {
            edge_converged[e] = 1;
            if (timpani_data_ld64(&dest->ready_state) >>
                        TIMPANI_DATA_READY_SEQUENCE_SHIFT ==
                    (uint64_t)(job_token + 1U) &&
                dest->execution_model == TIMPANI_DATA_EXEC_CBS) {
                wakes[wake_count].slot = edge.dst_slot_idx;
                wakes[wake_count].needed = 1;
                ++wake_count;
            }
            continue;
        }
        if (ready_seq != job_token) {
            result = data_fail(ESTALE);
            goto out;
        }
        if ((((uint32_t)state) & bit) != 0U) {
            result = data_fail(EALREADY);
            goto out;
        }
        if (dest->execution_model == TIMPANI_DATA_EXEC_TT &&
            timpani_data_counter_ahead(
                ready_seq, timpani_data_ld32(&dest->dispatch_counter))) {
            result = data_fail(EOVERFLOW);
            goto out;
        }
        for (uint16_t prior = 0; prior < e; ++prior) {
            if (own->out_edges[prior].dst_slot_idx == edge.dst_slot_idx) {
                result = data_fail(EINVAL);
                goto out;
            }
        }
    }

    if (data_pair_alive(data_gen, inst, snap.generation) != 0) {
        result = -1;
        goto out;
    }
    for (e = 0; e < edge_count; ++e) {
        const struct timpani_data_out_edge edge = own->out_edges[e];
        volatile struct timpani_data_slot* dest;
        const uint32_t bit = 1U << edge.bit_idx;
        uint64_t state;
        int sequence_converged = 0;

        if (edge_converged[e]) continue;
        dest = &g_data_shm->pipeline[edge.dst_slot_idx];
#ifdef TIMPANI_TEST_HOOKS
        if (g_test_fanout_before_mutation_hook)
            g_test_fanout_before_mutation_hook(
                g_test_fanout_before_mutation_context);
#endif
        state = timpani_data_ld64(&dest->ready_state);

        for (;;) {
            uint64_t updated;
            uint32_t seq = timpani_data_ready_sequence(state);

            if (seq == (uint32_t)(job_token + 1U)) {
                /* A concurrent identical fan-out completed this token.
                 * Bits observed with sequence job_token+1 belong to the
                 * next cycle's caller: converged state is never a base
                 * for completing ALL. */
                sequence_converged = 1;
                state = timpani_data_ld64(&dest->ready_state);
                if (dest->execution_model == TIMPANI_DATA_EXEC_CBS) {
                    wakes[wake_count].slot = edge.dst_slot_idx;
                    wakes[wake_count].needed = 1;
                    ++wake_count;
                }
                break;
            }
            if (seq != job_token) {
                result = data_fail(ESTALE);
                goto out;
            }
            if ((((uint32_t)state) & bit) != 0U) break;
            updated = state | bit;
            if (timpani_data_cas64(&dest->ready_state, &state, updated)) {
                state = updated;
                break;
            }
        }

        if (!sequence_converged &&
            ((uint32_t)state & dest->required_mask) == dest->required_mask) {
            const uint64_t next = ((uint64_t)(job_token + 1U)
                                   << TIMPANI_DATA_READY_SEQUENCE_SHIFT) |
                                  TIMPANI_DATA_SLOT_ACTIVATED;
            if (timpani_data_cas64(&dest->ready_state, &state, next)) {
                if (dest->execution_model == TIMPANI_DATA_EXEC_CBS) {
                    wakes[wake_count].slot = edge.dst_slot_idx;
                    wakes[wake_count].needed = 1;
                    ++wake_count;
#ifdef TIMPANI_TEST_HOOKS
                    if (g_test_fanout_before_publish_hook)
                        g_test_fanout_before_publish_hook(
                            g_test_fanout_before_publish_context);
#endif
                }
            } else {
                /* A concurrent identical fan-out completed the sequence. It
                 * owns the corresponding wake; this caller must converge
                 * without publishing a duplicate dispatch. */
                uint64_t observed = timpani_data_ld64(&dest->ready_state);
                if (timpani_data_ready_sequence(observed) !=
                    (uint32_t)(job_token + 1U)) {
                    result = data_fail(ESTALE);
                    goto out;
                }
                if (dest->execution_model == TIMPANI_DATA_EXEC_CBS) {
                    wakes[wake_count].slot = edge.dst_slot_idx;
                    wakes[wake_count].needed = 1;
                    ++wake_count;
                }
            }
        }
    }

    if (data_pair_alive(data_gen, inst, snap.generation) != 0) {
        result = -1;
        goto out;
    }
    for (int wake = 0; wake < wake_count; ++wake) {
        volatile uint32_t* counter =
            &g_data_shm->pipeline[wakes[wake].slot].dispatch_counter;
        uint32_t observed = job_token;

        if (__atomic_compare_exchange_n((uint32_t*)counter, &observed,
                                        (uint32_t)(job_token + 1U), 0,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            timpani_data_wake((uint32_t*)counter, wakes[wake].needed);
        } else if (observed != (uint32_t)(job_token + 1U)) {
            result = data_fail(EOVERFLOW);
            goto out;
        }
    }

    if (own->required_mask == 0U) {
        uint64_t source = timpani_data_ld64(&own->ready_state);
        uint64_t freed =
            timpani_data_source_word(job_token, TIMPANI_DATA_SOURCE_STATE_FREE);
        if (timpani_data_ready_sequence(source) != job_token ||
            (timpani_data_source_state(source) !=
                 TIMPANI_DATA_SOURCE_STATE_CLAIMED &&
             timpani_data_source_state(source) !=
                 TIMPANI_DATA_SOURCE_STATE_FREE) ||
            (timpani_data_source_state(source) ==
                 TIMPANI_DATA_SOURCE_STATE_CLAIMED &&
             !timpani_data_cas64(&own->ready_state, &source, freed))) {
            if (timpani_data_source_state(source) ==
                    TIMPANI_DATA_SOURCE_STATE_FREE &&
                timpani_data_ready_sequence(source) == job_token) {
                result = 0;
                goto out_done;
            }
            result = data_fail(ESTALE);
            goto out;
        }
    }

    result = 0;
out_done:
out:
    data_guard_exit((struct timpani_data_shm*)g_data_shm);
    return result;
}

int ttsched_wait_data(uint32_t* job_token)
{
    static const struct timespec recheck = {0, TTSCHED_WAIT_RECHECK_NS};
    volatile struct timpani_data_slot* slot;
    struct ttsched_snapshot snap;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t idx;
    uint32_t current;
    uint32_t gap;
    uint64_t deadline_ns = 0;

    if (!job_token) return data_fail(EINVAL);
    if (g_job.deadline_ns) {
        syscall(SYS_futex, &g_job, TIMPANI_TT_COMPLETE_OP, 1, NULL, NULL,
                TIMPANI_TT_COMPLETE_BITSET);
        g_job.deadline_ns = 0;
    }
    if (data_read_stable_pair(&snap, &idx, &data_gen, &inst) != 0) return -1;
    slot = &g_data_shm->pipeline[idx];

    if (!g_data_dispatch_synced) {
        g_data_dispatch_cursor = 0U;
        g_data_dispatch_synced = 1;
    }

    for (;;) {
        if (timpani_event_probe_active(&g_event_probe))
            return data_fail(EEXIST);
        if (data_read_stable_pair(&snap, &idx, &data_gen, &inst) != 0)
            return -1;
        slot = &g_data_shm->pipeline[idx];
        current = timpani_data_ld32(&slot->dispatch_counter);
        gap = (uint32_t)(current - g_data_dispatch_cursor);
        if (!timpani_data_counter_ahead(current, g_data_dispatch_cursor)) {
            if (gap != 0U) return data_fail(ESTALE);
        } else {
            uint32_t token = g_data_dispatch_cursor;

            if (gap != 1U) return data_fail(EOVERFLOW);
            if (slot->execution_model == TIMPANI_DATA_EXEC_TT &&
                data_read_exact_release(idx, token, &deadline_ns) != 0) {
                if (errno != EAGAIN) return -1;
                (void)nanosleep(&recheck, NULL);
                continue;
            }
            if (data_pair_alive(data_gen, inst, snap.generation) != 0)
                return -1;
            if (slot->execution_model == TIMPANI_DATA_EXEC_TT)
                g_job.deadline_ns = deadline_ns;
            *job_token = token;
            g_data_dispatch_cursor = (uint32_t)(token + 1U);
            g_data_has_consumed_token = 1;
            g_data_consumed_token = token;
            return 0;
        }
        if (syscall(SYS_futex, (uint32_t*)&slot->dispatch_counter, FUTEX_WAIT,
                    current, &recheck, NULL, 0) < 0 &&
            errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT) {
            return data_fail(ESTALE);
        }
    }
}

int ttsched_wait_data_until(uint32_t* job_token, uint64_t deadline_monotonic_ns)
{
    struct ttsched_snapshot snap;
    volatile struct timpani_data_slot* slot;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t idx;
    uint64_t deadline_ns = 0;

    if (!job_token) return data_fail(EINVAL);
    if (g_job.deadline_ns) {
        syscall(SYS_futex, &g_job, TIMPANI_TT_COMPLETE_OP, 1, NULL, NULL,
                TIMPANI_TT_COMPLETE_BITSET);
        g_job.deadline_ns = 0;
    }
    if (!g_data_dispatch_synced) {
        g_data_dispatch_cursor = 0U;
        g_data_dispatch_synced = 1;
    }

    for (;;) {
        uint32_t current;
        uint32_t gap;
        uint32_t token;
        uint64_t now;
        struct timespec timeout;

        if (timpani_event_probe_active(&g_event_probe))
            return data_fail(EEXIST);
        if (data_read_stable_pair(&snap, &idx, &data_gen, &inst) != 0)
            return -1;
        slot = &g_data_shm->pipeline[idx];
        current = timpani_data_ld32(&slot->dispatch_counter);
        gap = (uint32_t)(current - g_data_dispatch_cursor);
        if (!timpani_data_counter_ahead(current, g_data_dispatch_cursor)) {
            if (gap != 0U) return data_fail(ESTALE);
        } else {
            if (gap != 1U) return data_fail(EOVERFLOW);
            token = g_data_dispatch_cursor;
            if (slot->execution_model == TIMPANI_DATA_EXEC_TT &&
                data_read_exact_release(idx, token, &deadline_ns) != 0) {
                struct timespec retry;
                uint64_t remaining;
                if (errno != EAGAIN) return -1;
                now = monotonic_ns();
                if (now >= deadline_monotonic_ns) return data_fail(EAGAIN);
                remaining = deadline_monotonic_ns - now;
                retry.tv_sec = 0;
                retry.tv_nsec = remaining < TTSCHED_WAIT_RECHECK_NS
                                    ? (long)remaining
                                    : TTSCHED_WAIT_RECHECK_NS;
                (void)nanosleep(&retry, NULL);
                continue;
            }
            if (data_pair_alive(data_gen, inst, snap.generation) != 0)
                return -1;
            if (slot->execution_model == TIMPANI_DATA_EXEC_TT)
                g_job.deadline_ns = deadline_ns;
            *job_token = token;
            g_data_dispatch_cursor = (uint32_t)(token + 1U);
            g_data_has_consumed_token = 1;
            g_data_consumed_token = token;
            return 0;
        }

        now = monotonic_ns();
        if (now >= deadline_monotonic_ns) return data_fail(EAGAIN);
        if (deadline_monotonic_ns - now < TTSCHED_WAIT_RECHECK_NS) {
            timeout.tv_sec =
                (time_t)((deadline_monotonic_ns - now) / TTSCHED_NS_PER_SEC);
            timeout.tv_nsec =
                (long)((deadline_monotonic_ns - now) % TTSCHED_NS_PER_SEC);
        } else {
            timeout.tv_sec = 0;
            timeout.tv_nsec = TTSCHED_WAIT_RECHECK_NS;
        }
        if (syscall(SYS_futex, (uint32_t*)&slot->dispatch_counter, FUTEX_WAIT,
                    current, &timeout, NULL, 0) < 0 &&
            errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT)
            return data_fail(ESTALE);
    }
}

int ttsched_data_metadata(uint16_t* execution_model, uint64_t* deadline_ns)
{
    struct ttsched_snapshot snap;
    uint64_t data_gen;
    uint64_t inst;
    uint32_t idx;
    const volatile struct timpani_data_slot* slot;
    const volatile struct timpani_tt_release* release;

    if (!execution_model) return data_fail(EINVAL);
    g_data_allow_attach_retry = 1;
    if (data_read_stable_pair(&snap, &idx, &data_gen, &inst) != 0) {
        g_data_allow_attach_retry = 0;
        return -1;
    }
    g_data_allow_attach_retry = 0;
    slot = &g_data_shm->pipeline[idx];
    *execution_model =
        __atomic_load_n(&slot->execution_model, __ATOMIC_ACQUIRE);
    if (deadline_ns) *deadline_ns = 0;
    if (*execution_model == TIMPANI_DATA_EXEC_TT && deadline_ns) {
        unsigned attempt;
        release = &g_shm->releases[idx];
        for (attempt = 0; attempt < 1000; ++attempt) {
            const uint32_t version_before =
                __atomic_load_n(&release->version, __ATOMIC_SEQ_CST);
            const uint64_t observed_deadline =
                __atomic_load_n(&release->deadline_ns, __ATOMIC_SEQ_CST);
            const uint32_t version_after =
                __atomic_load_n(&release->version, __ATOMIC_SEQ_CST);

            if ((version_before & 1U) == 0U && version_before != 0U &&
                version_before == version_after) {
                *deadline_ns = observed_deadline;
                break;
            }
            if (attempt < 8)
                sched_yield();
            else
                usleep(1);
        }
    }
    return 0;
}
