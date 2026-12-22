/* The graphics card for the Resource Monitor.
 *
 * - NVIDIA: NVML, the library that comes with the driver (what nvidia-smi uses). It is opened with dlopen() on
 *   the first reading, so the monitor needs no NVIDIA package to build or run and loads nothing while the GPU
 *   values are turned off. Once open it costs about 20 MB (the driver's own state), but a reading takes a
 *   twentieth of a millisecond; running nvidia-smi for each reading would cost 10 to 30 ms of processor time.
 * - AMD: amdgpu's gpu_busy_percent and mem_info_vram_* files in sysfs.
 * - Intel: i915 and xe report no overall load in sysfs, so the monitor adds up what each program's DRM file
 *   descriptor says it used (/proc/PID/fdinfo, as intel_gpu_top and nvtop do). Only the user's own programs
 *   can be read, which on Xorg leaves out the X server's share; the busiest engine gives the value.
 *
 * A laptop's discrete card that is powered down reads as idle: asking it would wake it and cost battery. */
#include "monitor-gpu.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef enum { GPU_NONE, GPU_INTEL, GPU_AMD, GPU_NVIDIA } GpuKind;

static GpuKind kind;
static char *device; /* /sys/class/drm/cardN/device */
static char *pci;    /* its PCI address, such as 0000:01:00.0 */

/* ---- Finding the card ---- */

static char *read_text(const char *dir, const char *name) {
    g_autofree char *path = g_build_filename(dir, name, NULL);
    char *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) return NULL;
    return g_strstrip(text);
}

static guint64 read_number(const char *dir, const char *name) {
    g_autofree char *text = read_text(dir, name);
    return text ? g_ascii_strtoull(text, NULL, 10) : 0;
}

void gpu_find(void) {
    kind = GPU_NONE;
    g_clear_pointer(&device, g_free);
    g_clear_pointer(&pci, g_free);
    guint64 best_memory = 0;
    g_autoptr(GDir) dir = g_dir_open("/sys/class/drm", 0, NULL);
    const char *entry;
    while (dir && (entry = g_dir_read_name(dir))) {
        /* cardN only: cardN-HDMI-A-1 and the like are its connectors. */
        if (!g_str_has_prefix(entry, "card") || strchr(entry, '-')) continue;
        g_autofree char *dev = g_build_filename("/sys/class/drm", entry, "device", NULL);
        g_autofree char *driver_link = g_build_filename(dev, "driver", NULL);
        g_autofree char *driver_path = g_file_read_link(driver_link, NULL);
        if (!driver_path) continue;
        g_autofree char *driver = g_path_get_basename(driver_path);
        GpuKind found = GPU_NONE;
        guint64 memory = 0;
        if (g_str_equal(driver, "nvidia")) found = GPU_NVIDIA; /* nouveau reports no load */
        else if (g_str_equal(driver, "amdgpu")) {
            g_autofree char *busy = g_build_filename(dev, "gpu_busy_percent", NULL);
            if (g_file_test(busy, G_FILE_TEST_EXISTS)) found = GPU_AMD;
            memory = read_number(dev, "mem_info_vram_total");
        } else if (g_str_equal(driver, "i915") || g_str_equal(driver, "xe")) found = GPU_INTEL;
        /* The better kind wins; between two AMD cards (an APU and a discrete one), the one with more memory. */
        if (found < kind || found == GPU_NONE || (found == kind && memory <= best_memory)) continue;
        g_autofree char *target = g_file_read_link(dev, NULL); /* ../../../0000:01:00.0 */
        kind = found;
        best_memory = memory;
        g_free(device);
        device = g_steal_pointer(&dev);
        g_free(pci);
        pci = target ? g_path_get_basename(target) : NULL;
    }
}

gboolean gpu_available(void) { return kind != GPU_NONE; }

gboolean gpu_has_memory(void) { return kind == GPU_NVIDIA || kind == GPU_AMD; }

/* A card under runtime power management that is asleep. Reading it would wake it. */
static gboolean asleep(void) {
    g_autofree char *status = read_text(device, "power/runtime_status");
    return status && g_str_equal(status, "suspended");
}

/* ---- NVIDIA ---- */

typedef struct nvmlDevice_st *nvmlDevice_t;
typedef struct { unsigned int gpu, memory; } nvmlUtilization_t;
typedef struct { unsigned long long total, free, used; } nvmlMemory_t;
/* Version 2 leaves out the memory the driver reserves for itself, as nvidia-smi does. */
typedef struct { unsigned int version; unsigned long long total, reserved, free, used; } nvmlMemory_v2_t;

static struct {
    void *library;
    nvmlDevice_t handle;
    int (*init)(void);
    int (*by_bus)(const char *, nvmlDevice_t *);
    int (*by_index)(unsigned int, nvmlDevice_t *);
    int (*utilization)(nvmlDevice_t, nvmlUtilization_t *);
    int (*memory)(nvmlDevice_t, nvmlMemory_t *);
    int (*memory2)(nvmlDevice_t, nvmlMemory_v2_t *);
} nvml;

static gboolean nvml_open(void) {
    if (nvml.handle) return TRUE;
    if (nvml.library) return FALSE; /* tried before and failed */
    nvml.library = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!nvml.library) return FALSE;
    nvml.init = (int (*)(void))dlsym(nvml.library, "nvmlInit_v2");
    nvml.by_bus = (int (*)(const char *, nvmlDevice_t *))dlsym(nvml.library, "nvmlDeviceGetHandleByPciBusId_v2");
    nvml.by_index = (int (*)(unsigned int, nvmlDevice_t *))dlsym(nvml.library, "nvmlDeviceGetHandleByIndex_v2");
    nvml.utilization = (int (*)(nvmlDevice_t, nvmlUtilization_t *))dlsym(nvml.library, "nvmlDeviceGetUtilizationRates");
    nvml.memory = (int (*)(nvmlDevice_t, nvmlMemory_t *))dlsym(nvml.library, "nvmlDeviceGetMemoryInfo");
    nvml.memory2 = (int (*)(nvmlDevice_t, nvmlMemory_v2_t *))dlsym(nvml.library, "nvmlDeviceGetMemoryInfo_v2");
    if (!nvml.init || !nvml.utilization || !nvml.memory || nvml.init() != 0) return FALSE;
    if (!(pci && nvml.by_bus && nvml.by_bus(pci, &nvml.handle) == 0) && nvml.by_index) nvml.by_index(0, &nvml.handle);
    return nvml.handle != NULL;
}

static gboolean nvidia_read(GpuReading *r) {
    if (!nvml_open()) return FALSE;
    nvmlUtilization_t use;
    nvmlMemory_t memory;
    nvmlMemory_v2_t memory2 = {.version = sizeof memory2 | 2u << 24};
    if (nvml.utilization(nvml.handle, &use) != 0) return FALSE;
    r->busy = CLAMP(use.gpu / 100.0, 0, 1);
    if (nvml.memory2 && nvml.memory2(nvml.handle, &memory2) == 0 && memory2.total) {
        r->memory_used = memory2.used;
        r->memory_total = memory2.total;
    } else if (nvml.memory(nvml.handle, &memory) == 0 && memory.total) {
        r->memory_used = memory.used;
        r->memory_total = memory.total;
    }
    return TRUE;
}

/* ---- AMD ---- */

static gboolean amd_read(GpuReading *r) {
    g_autofree char *busy = read_text(device, "gpu_busy_percent");
    if (!busy) return FALSE;
    r->busy = CLAMP(g_ascii_strtod(busy, NULL) / 100.0, 0, 1);
    r->memory_used = read_number(device, "mem_info_vram_used");
    r->memory_total = read_number(device, "mem_info_vram_total");
    return TRUE;
}

/* ---- Intel ---- */

/* What each program's DRM client used so far, by "client-id engine" (i915: nanoseconds busy; xe: busy cycles,
 * with "client-id total engine" for the cycles that passed). A client can be open in several descriptors and
 * several programs; it counts once. */
static GHashTable *intel_before;
static gint64 intel_time;

static void intel_scan_fdinfo(const char *fdinfo, GHashTable *now) {
    g_autofree char *data = NULL;
    if (!g_file_get_contents(fdinfo, &data, NULL, NULL) || !strstr(data, "drm-client-id")) return;
    g_autofree char *client = NULL;
    gboolean ours = FALSE;
    g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
    for (guint i = 0; lines[i]; i++) {
        char key[64], value[64];
        if (sscanf(lines[i], "%63[^:]: %63s", key, value) != 2) continue;
        if (g_str_equal(key, "drm-client-id")) client = g_strdup(value);
        else if (g_str_equal(key, "drm-pdev")) ours = pci && g_str_equal(value, pci);
    }
    if (!client || !ours) return;
    for (guint i = 0; lines[i]; i++) {
        char key[64];
        unsigned long long value;
        if (sscanf(lines[i], "%63[^:]: %llu", key, &value) != 2) continue;
        const char *engine = NULL, *what = "busy";
        if (g_str_has_prefix(key, "drm-engine-") && !g_str_has_prefix(key, "drm-engine-capacity-"))
            engine = key + strlen("drm-engine-");
        else if (g_str_has_prefix(key, "drm-total-cycles-")) engine = key + strlen("drm-total-cycles-"), what = "total";
        else if (g_str_has_prefix(key, "drm-cycles-")) engine = key + strlen("drm-cycles-");
        if (!engine) continue;
        g_hash_table_insert(now, g_strdup_printf("%s %s %s", client, what, engine), g_memdup2(&value, sizeof value));
    }
}

static GHashTable *intel_scan(void) {
    GHashTable *now = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
    const char *pid;
    while (proc && (pid = g_dir_read_name(proc))) {
        if (!g_ascii_isdigit(pid[0])) continue;
        g_autofree char *fds = g_build_filename("/proc", pid, "fd", NULL);
        g_autoptr(GDir) dir = g_dir_open(fds, 0, NULL); /* other users' programs cannot be opened */
        const char *fd;
        while (dir && (fd = g_dir_read_name(dir))) {
            g_autofree char *link = g_build_filename(fds, fd, NULL);
            g_autofree char *target = g_file_read_link(link, NULL);
            if (!target || !g_str_has_prefix(target, "/dev/dri/")) continue;
            g_autofree char *fdinfo = g_build_filename("/proc", pid, "fdinfo", fd, NULL);
            intel_scan_fdinfo(fdinfo, now);
        }
    }
    return now;
}

/* The busiest engine's share of the time since the last scan; takes over now. */
static double intel_measure(GHashTable *now, gint64 time) {
    /* Per engine: i915 time busy, or xe cycles busy and cycles passed. */
    g_autoptr(GHashTable) busy = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_autoptr(GHashTable) total = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, now);
    while (intel_before && g_hash_table_iter_next(&it, &key, &value)) {
        guint64 *then = g_hash_table_lookup(intel_before, key);
        guint64 current = *(guint64 *)value;
        if (!then || current < *then) continue; /* a new client: measured from the next reading */
        const char *what = strchr(key, ' ') + 1, *engine = strchr(what, ' ') + 1;
        GHashTable *sums = g_str_has_prefix(what, "total") ? total : busy;
        double *sum = g_hash_table_lookup(sums, engine);
        if (!sum) g_hash_table_insert(sums, g_strdup(engine), sum = g_new0(double, 1));
        double delta = (double)(current - *then);
        /* Every xe client sees the same clock, so the cycles that passed are the largest of theirs. */
        if (sums == total) *sum = MAX(*sum, delta);
        else *sum += delta;
    }
    double elapsed_ns = intel_before ? (time - intel_time) * 1000.0 : 0, best = 0;
    g_hash_table_iter_init(&it, busy);
    while (elapsed_ns > 0 && g_hash_table_iter_next(&it, &key, &value)) {
        double *cycles = g_hash_table_lookup(total, key);
        double fraction = cycles ? (*cycles > 0 ? *(double *)value / *cycles : 0) : *(double *)value / elapsed_ns;
        best = MAX(best, fraction);
    }
    g_clear_pointer(&intel_before, g_hash_table_unref);
    intel_before = now;
    intel_time = time;
    return CLAMP(best, 0, 1);
}

static gboolean intel_read(GpuReading *r) {
    r->busy = intel_measure(intel_scan(), g_get_monotonic_time());
    return TRUE;
}

/* ---- Reading ---- */

gboolean gpu_read(GpuReading *r) {
    *r = (GpuReading){.memory = -1};
    if (kind == GPU_NONE) return FALSE;
    if (asleep()) { /* idle, and its memory is empty */
        g_clear_pointer(&intel_before, g_hash_table_unref);
        if (gpu_has_memory()) r->memory = 0;
        return TRUE;
    }
    gboolean ok = kind == GPU_NVIDIA ? nvidia_read(r) : kind == GPU_AMD ? amd_read(r) : intel_read(r);
    if (!ok && kind == GPU_NVIDIA && !nvml.handle) kind = GPU_NONE; /* no NVML: nothing to show */
    if (ok && r->memory_total) r->memory = CLAMP((double)r->memory_used / r->memory_total, 0, 1);
    return ok;
}
