/*
 * Short sleeps on a 32-bit word, for Windows (qemu/idle-wait.h)
 *
 * Sleep() and WaitOnAddress() count in milliseconds and take one or two
 * even for the shortest timeout; a high resolution timer takes about half
 * a millisecond.  A waker ends the sleep at once through an event, one for
 * each word.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/idle-wait.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 2
#endif

/* as many words as are ever waited on: a few vCPUs and device threads */
static struct {
    uint32_t *addr;
    HANDLE event;
} slots[64];

static HANDLE idle_event(uint32_t *addr, bool add)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    HANDLE event = NULL;

    for (int i = 0; i < ARRAY_SIZE(slots); i++) {
        uint32_t *a = qatomic_load_acquire(&slots[i].addr);

        if (a == addr) {
            return slots[i].event;
        }
        if (!a) {
            break;
        }
    }
    if (!add) {
        return NULL;
    }
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < ARRAY_SIZE(slots); i++) {
        if (!slots[i].addr) {
            slots[i].event = CreateEventW(NULL, FALSE, FALSE, NULL);
            qatomic_store_release(&slots[i].addr, addr);
        }
        if (slots[i].addr == addr) {
            event = slots[i].event;
            break;
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return event;
}

void qemu_idle_wait(uint32_t *addr, uint32_t val, uint64_t timeout_ns)
{
    static __thread HANDLE timer;
    LARGE_INTEGER due = { .QuadPart = -(int64_t)MAX(timeout_ns / 100, 1) };
    HANDLE h[2];
    DWORD n = 0;

    if (!timer) {
        timer = CreateWaitableTimerExW(NULL, NULL,
                                       CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS);
        if (!timer) {                       /* before Windows 10 1803 */
            timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
        }
    }
    h[n] = idle_event(addr, true);
    n += h[n] != NULL;
    if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
        Sleep(1);
        return;
    }
    h[n++] = timer;
    /* a wake from here on sets the event; one before changed the word */
    if (qatomic_load_acquire(addr) == val) {
        WaitForMultipleObjects(n, h, FALSE, INFINITE);
    }
}

void qemu_idle_wake(uint32_t *addr)
{
    HANDLE event = idle_event(addr, false);

    if (event) {
        SetEvent(event);
    }
}
