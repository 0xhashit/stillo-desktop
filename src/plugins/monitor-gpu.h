/* The graphics card for the Resource Monitor: which one to watch and how busy it is. */
#pragma once
#include <glib.h>

typedef struct {
    double busy;   /* 0..1, how much of the time the card was working */
    double memory; /* 0..1 of its own memory in use, -1 when it has none of its own or does not say */
    guint64 memory_used, memory_total; /* bytes, 0 when unknown */
} GpuReading;

/* Picks the card to watch: NVIDIA (through NVML) or AMD before Intel, so a laptop shows its discrete card.
 * It only looks at sysfs, so it is cheap and loads no driver library. */
void gpu_find(void);
/* Whether there is a card the monitor can read. It turns FALSE when reading fails for good, for example when
 * the NVIDIA driver's library is missing. */
gboolean gpu_available(void);
/* Whether the card has memory of its own to report (NVIDIA and AMD cards do, Intel's built-in ones do not). */
gboolean gpu_has_memory(void);
/* Takes a reading. Intel cards are measured between readings, so their first reading has busy 0. A card
 * that is powered down (a laptop's discrete card at rest) reads as idle without waking it. */
gboolean gpu_read(GpuReading *reading);
