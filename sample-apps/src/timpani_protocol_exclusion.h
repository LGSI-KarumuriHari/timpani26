// SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
// SPDX-License-Identifier: MIT

#pragma once

#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "timpani_data_shm.h"
#include "timpani_data_shm_proto.h"
#include "timpani_evt_shm.h"
#include "ttsched_shm.h"

#ifndef TIMPANI_EVT_SHM_PATH
#define TIMPANI_EVT_SHM_PATH "/timpani_evt"
#endif

struct timpani_event_probe {
    struct timpani_evt_shm* shm;
    char name[TIMPANI_EVT_NAME_LEN];
    int slot;
};

struct timpani_data_probe {
    volatile struct timpani_ttsched_shm* tt;
    volatile struct timpani_data_shm* data;
    char name[TTSCHED_NAME_LEN];
    int slot;
};

static inline void timpani_event_probe_reset(struct timpani_event_probe* probe)
{
    if (probe->shm && probe->shm != MAP_FAILED)
        munmap(probe->shm, sizeof(*probe->shm));
    memset(probe, 0, sizeof(*probe));
    probe->slot = -1;
}

static inline void timpani_data_probe_reset(struct timpani_data_probe* probe)
{
    if (probe->data && probe->data != MAP_FAILED)
        munmap((void*)probe->data, sizeof(*probe->data));
    if (probe->tt && probe->tt != MAP_FAILED)
        munmap((void*)probe->tt, sizeof(*probe->tt));
    memset(probe, 0, sizeof(*probe));
    probe->slot = -1;
}

/* Non-RT attach. The caller retains this mapping for conflict reads. */
static inline int timpani_event_probe_attach(struct timpani_event_probe* probe,
                                             const char* name)
{
    struct stat status;
    struct timpani_evt_shm* shm;
    int fd;

    timpani_event_probe_reset(probe);
    if (!name || name[0] == '\0') return -1;
    fd = shm_open(TIMPANI_EVT_SHM_PATH, O_RDONLY, 0);
    if (fd < 0) return -1;
    if (fstat(fd, &status) != 0 ||
        status.st_size != (off_t)sizeof(struct timpani_evt_shm)) {
        close(fd);
        return -1;
    }
    shm = mmap(NULL, sizeof(*shm), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (shm == MAP_FAILED) return -1;
    if (!timpani_evt_shm_header_ok(shm)) {
        munmap(shm, sizeof(*shm));
        return -1;
    }
    memcpy(probe->name, name, sizeof(probe->name));
    probe->name[TIMPANI_EVT_NAME_LEN - 1] = '\0';
    probe->slot = timpani_evt_shm_find(shm, probe->name);
    probe->shm = shm;
    return probe->slot >= 0 ? 0 : -1;
}

/* Hot-path check: no VFS, allocation, or mapping operation. */
static inline int timpani_event_probe_has_binding(
    const struct timpani_event_probe* probe, const char* name)
{
    int i;

    if (!probe->shm || !name || name[0] == '\0' ||
        !timpani_evt_shm_header_ok(probe->shm))
        return 0;
    for (i = 0; i < (int)TIMPANI_EVT_SLOTS; ++i) {
        if (timpani_evt_ld32(&probe->shm->slots[i].active) != 0U &&
            timpani_evt_shm_name_is(&probe->shm->slots[i], name))
            return 1;
    }
    return 0;
}

static inline int timpani_event_probe_active(
    const struct timpani_event_probe* probe)
{
    int slot;

    if (!probe->shm || !timpani_evt_shm_header_ok(probe->shm)) return 0;
    slot = probe->slot;
    if (slot < 0 || slot >= (int)TIMPANI_EVT_SLOTS ||
        !timpani_evt_shm_name_is(&probe->shm->slots[slot], probe->name))
        slot = timpani_evt_shm_find(probe->shm, probe->name);
    if (slot < 0) return 0;
    return timpani_evt_ld32(&probe->shm->slots[slot].active) != 0U &&
           timpani_evt_shm_name_is(&probe->shm->slots[slot], probe->name);
}

/* Non-RT attach of the 011/009 pair for 008-side exclusion checks. */
static inline int timpani_data_probe_attach(struct timpani_data_probe* probe,
                                            const char* name)
{
    struct stat tt_status;
    struct stat data_status;
    struct ttsched_snapshot snap;
    volatile struct timpani_ttsched_shm* tt;
    volatile struct timpani_data_shm* data;
    int tt_fd;
    int data_fd;

    timpani_data_probe_reset(probe);
    if (!name || name[0] == '\0') return -1;
    tt_fd = shm_open(TIMPANI_TTSCHED_SHM_NAME, O_RDONLY, 0);
    if (tt_fd < 0) return -1;
    if (fstat(tt_fd, &tt_status) != 0 ||
        tt_status.st_size != (off_t)sizeof(struct timpani_ttsched_shm)) {
        close(tt_fd);
        return -1;
    }
    tt = mmap(NULL, sizeof(*tt), PROT_READ, MAP_SHARED, tt_fd, 0);
    close(tt_fd);
    if (tt == MAP_FAILED) return -1;
    data_fd = shm_open(TIMPANI_DATA_NAME, O_RDONLY, 0);
    if (data_fd < 0) {
        munmap((void*)tt, sizeof(*tt));
        return -1;
    }
    if (fstat(data_fd, &data_status) != 0 ||
        data_status.st_size != (off_t)sizeof(struct timpani_data_shm)) {
        close(data_fd);
        munmap((void*)tt, sizeof(*tt));
        return -1;
    }
    data = mmap(NULL, sizeof(*data), PROT_READ, MAP_SHARED, data_fd, 0);
    close(data_fd);
    if (data == MAP_FAILED) {
        munmap((void*)tt, sizeof(*tt));
        return -1;
    }
    memcpy(probe->name, name, sizeof(probe->name));
    probe->name[TTSCHED_NAME_LEN - 1] = '\0';
    probe->tt = tt;
    probe->data = data;
    if (!ttsched_shm_read(tt, probe->name, &snap) || !snap.valid ||
        snap.idx < 0)
        return -1;
    probe->slot = snap.idx;
    return 0;
}

/* Hot-path check: all work is atomic reads of retained mappings. */
static inline int timpani_data_probe_active(
    const struct timpani_data_probe* probe)
{
    struct ttsched_snapshot snap;
    uint64_t data_gen;
    uint64_t instance;
    int slot;

    if (!probe->tt || !probe->data) return 0;
    if (!ttsched_shm_read(probe->tt, probe->name, &snap) || !snap.valid ||
        snap.idx < 0)
        return 0;
    slot = snap.idx;
    if (timpani_data_ld32(&probe->data->header.magic) != TIMPANI_DATA_MAGIC ||
        __atomic_load_n(&probe->data->header.abi_version, __ATOMIC_ACQUIRE) !=
            TIMPANI_DATA_ABI_VERSION ||
        timpani_data_ld32(&probe->data->header.abi_size) !=
            sizeof(*probe->data))
        return 0;
    data_gen = timpani_data_ld64(&probe->data->header.publication_generation);
    instance = timpani_data_ld64(&probe->data->header.instance_id);
    return data_gen != 0ULL && (data_gen & 1ULL) == 0ULL && instance != 0ULL &&
           timpani_data_ld64(&probe->data->header.schedule_generation) ==
               (uint64_t)snap.generation &&
           (uint32_t)slot <
               __atomic_load_n(&probe->data->header.n_pipeline_tasks,
                               __ATOMIC_ACQUIRE);
}
