/*
 * Xbox 360 controller emulation: host input from XInput (Windows): Xbox
 * 360, One and Series controllers, wired or wireless, and anything that
 * presents itself as one.  A thread polls the first connected controller
 * and stores a snapshot that the USB device reads under a lock, because
 * asking XInput about an empty slot can take milliseconds.  As on macOS,
 * input counts whether or not the window has the focus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <xinput.h>
#include "x360pad.h"

/*
 * XINPUT_GAMEPAD has the layout of the wired controller's report, so the
 * button bits are the X360PAD_* ones.  XInputGetState hides the guide
 * button (bit 10); ordinal 100 of xinput1_3/1_4 is the same call with it.
 */
typedef DWORD WINAPI XInputGetStateFn(DWORD user, XINPUT_STATE *state);
typedef DWORD WINAPI XInputSetStateFn(DWORD user, XINPUT_VIBRATION *vib);

QEMU_BUILD_BUG_ON(X360PAD_A != XINPUT_GAMEPAD_A);
QEMU_BUILD_BUG_ON(X360PAD_START != XINPUT_GAMEPAD_START);
QEMU_BUILD_BUG_ON(X360PAD_RB != XINPUT_GAMEPAD_RIGHT_SHOULDER);

static XInputGetStateFn *get_state;
static XInputSetStateFn *set_state;
static SRWLOCK lock = SRWLOCK_INIT;
/* under the lock */
static X360PadInput snap;
static int user = -1;                   /* the controller's slot, or -1 */
static uint8_t rumble[2];               /* big (left), small (right) motor */

static void apply_rumble(int slot, const uint8_t m[2])
{
    XINPUT_VIBRATION v = { m[0] * 257, m[1] * 257 };

    if (set_state) {
        set_state(slot, &v);
    }
}

static void publish(int slot, const X360PadInput *in)
{
    AcquireSRWLockExclusive(&lock);
    user = slot;
    snap = *in;
    ReleaseSRWLockExclusive(&lock);
}

/* one poll; returns the slot in use (-1: none connected) */
static int poll_once(int slot, uint8_t applied[2])
{
    XINPUT_STATE st = { 0 };
    X360PadInput in = { 0 };
    uint8_t want[2];

    if (slot < 0 || get_state(slot, &st) != ERROR_SUCCESS) {
        for (slot = 0; slot < XUSER_MAX_COUNT; slot++) {
            if (get_state(slot, &st) == ERROR_SUCCESS) {
                break;
            }
        }
        applied[0] = applied[1] = 0;
        if (slot == XUSER_MAX_COUNT) {
            publish(-1, &in);
            return -1;
        }
    }
    in.buttons = st.Gamepad.wButtons & ~(1u << 11);     /* reserved bit */
    in.lt = st.Gamepad.bLeftTrigger;
    in.rt = st.Gamepad.bRightTrigger;
    in.lx = st.Gamepad.sThumbLX;
    in.ly = st.Gamepad.sThumbLY;
    in.rx = st.Gamepad.sThumbRX;
    in.ry = st.Gamepad.sThumbRY;
    publish(slot, &in);

    AcquireSRWLockShared(&lock);
    memcpy(want, rumble, 2);
    ReleaseSRWLockShared(&lock);
    if (memcmp(want, applied, 2)) {
        apply_rumble(slot, want);
        memcpy(applied, want, 2);
    }
    return slot;
}

static DWORD WINAPI poll_thread(void *arg)
{
    uint8_t applied[2] = { 0, 0 };
    int slot = -1;

    for (;;) {
        slot = poll_once(slot, applied);
        Sleep(slot < 0 ? 1000 : 4);     /* the USB endpoint's interval */
    }
    return 0;
}

static void stop_rumble(void)
{
    static const uint8_t off[2];

    if (user >= 0 && (rumble[0] || rumble[1])) {
        apply_rumble(user, off);
    }
}

void x360pad_host_init(void)
{
    static const char *const dlls[] = { "xinput1_4.dll", "xinput1_3.dll",
                                        "xinput9_1_0.dll" };
    static bool done;
    HMODULE m = NULL;
    HANDLE t;

    if (done) {
        return;
    }
    done = true;
    for (int i = 0; i < ARRAY_SIZE(dlls) && !m; i++) {
        m = LoadLibraryExA(dlls[i], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!m) {
        return;
    }
    get_state = (XInputGetStateFn *)(void *)GetProcAddress(
        m, (LPCSTR)MAKEINTRESOURCE(100));
    if (!get_state) {
        get_state = (XInputGetStateFn *)(void *)GetProcAddress(
            m, "XInputGetState");
    }
    set_state = (XInputSetStateFn *)(void *)GetProcAddress(m,
                                                           "XInputSetState");
    if (!get_state) {
        return;
    }
    atexit(stop_rumble);
    t = CreateThread(NULL, 0, poll_thread, NULL, 0, NULL);
    if (t) {
        CloseHandle(t);
    }
}

bool x360pad_host_poll(X360PadInput *in)
{
    bool ok;

    AcquireSRWLockShared(&lock);
    ok = user >= 0;
    *in = snap;
    ReleaseSRWLockShared(&lock);
    return ok;
}

const char *x360pad_host_name(void)
{
    static const char *const names[] = {
        "XInput controller 1", "XInput controller 2",
        "XInput controller 3", "XInput controller 4",
    };
    int u = user;

    return u >= 0 ? names[u] : "";
}

void x360pad_host_rumble(uint8_t big, uint8_t small_)
{
    AcquireSRWLockExclusive(&lock);
    rumble[0] = big;
    rumble[1] = small_;
    ReleaseSRWLockExclusive(&lock);
}