#pragma once
#include <windows.h>
#include <powrprof.h>

#pragma comment(lib, "PowrProf.lib")

namespace hfl_display
{
// Unknown covers a failed subscription and the moment before the first
// notification. Callers must treat it as lit so sign-in is never blocked.
enum class State { Unknown, Off, On };

struct Snapshot
{
    State state = State::Unknown;
    // Edge counts, so a change survives message coalescing. A repeated "off"
    // also counts: it means the "on" in between was lost.
    ULONG wakes = 0;
    ULONG offs = 0;

    bool operator==(const Snapshot& other) const
    {
        return state == other.state && wakes == other.wakes && offs == other.offs;
    }
};

// Follows this session's display power with a powrprof callback, the mechanism
// Windows' own LogonController.dll uses inside LogonUI. It needs no window
// broadcast. The callback runs on a thread-pool thread and only records the
// state and posts `message`; the owner reads the state on its own thread.
class DisplayWatch
{
public:
    DisplayWatch() = default;
    ~DisplayWatch() { Stop(); }
    DisplayWatch(const DisplayWatch&) = delete;
    DisplayWatch& operator=(const DisplayWatch&) = delete;

    DWORD Start(HWND window, UINT message)
    {
        Stop();
        // Unregistering was measured to wait for a running callback, but that is
        // undocumented. Keep the code mapped so a late one cannot crash LogonUI.
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(&DisplayWatch::OnChange), &module))
            return GetLastError();

        AcquireSRWLockExclusive(&Lock());
        static ULONG_PTR lastId = 0;
        _id = ++lastId;
        _window = window;
        _message = message;
        _snapshot = {};
        _next = Head();
        Head() = this;
        ReleaseSRWLockExclusive(&Lock());

        // The first notification may arrive before this call returns.
        DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS parameters = { &DisplayWatch::OnChange, reinterpret_cast<PVOID>(_id) };
        const DWORD error = PowerSettingRegisterNotification(&GUID_SESSION_DISPLAY_STATUS,
            DEVICE_NOTIFY_CALLBACK, &parameters, &_registration);
        if (error != ERROR_SUCCESS)
        {
            _registration = nullptr;
            Stop();
        }
        return error;
    }

    void Stop()
    {
        AcquireSRWLockExclusive(&Lock());
        for (DisplayWatch** link = &Head(); *link; link = &(*link)->_next)
        {
            if (*link == this) { *link = _next; break; }
        }
        _next = nullptr;
        _snapshot = {};
        ReleaseSRWLockExclusive(&Lock());
        // Never hold the lock here: this call can wait for a callback that needs it.
        if (_registration) PowerSettingUnregisterNotification(_registration);
        _registration = nullptr;
    }

    Snapshot Read() const
    {
        AcquireSRWLockShared(&Lock());
        const Snapshot snapshot = _snapshot;
        ReleaseSRWLockShared(&Lock());
        return snapshot;
    }

private:
    static SRWLOCK& Lock() { static SRWLOCK lock = SRWLOCK_INIT; return lock; }
    static DisplayWatch*& Head() { static DisplayWatch* head = nullptr; return head; }

    // The context is an id, not a pointer, so a callback that outlives its
    // subscription finds no watch instead of freed memory.
    static ULONG CALLBACK OnChange(PVOID context, ULONG type, PVOID setting)
    {
        const auto change = static_cast<const POWERBROADCAST_SETTING*>(setting);
        if (type != PBT_POWERSETTINGCHANGE || !change || change->DataLength < sizeof(DWORD) ||
            !IsEqualGUID(change->PowerSetting, GUID_SESSION_DISPLAY_STATUS)) return ERROR_SUCCESS;
        DWORD value = 0;
        CopyMemory(&value, change->Data, sizeof(value));
        const State state = value == 0 ? State::Off : State::On; // 2 (dimmed) is still visible.

        AcquireSRWLockExclusive(&Lock());
        for (DisplayWatch* watch = Head(); watch; watch = watch->_next)
        {
            if (watch->_id != reinterpret_cast<ULONG_PTR>(context)) continue;
            Snapshot& snapshot = watch->_snapshot;
            if (state == State::On && snapshot.state == State::On) break; // Still lit, e.g. dimmed.
            if (state == State::Off) ++snapshot.offs;
            else if (snapshot.state == State::Off) ++snapshot.wakes;
            snapshot.state = state;
            PostMessageW(watch->_window, watch->_message, 0, 0);
            break;
        }
        ReleaseSRWLockExclusive(&Lock());
        return ERROR_SUCCESS;
    }

    DisplayWatch* _next = nullptr;
    ULONG_PTR _id = 0;
    HWND _window = nullptr;
    UINT _message = 0;
    HPOWERNOTIFY _registration = nullptr;
    Snapshot _snapshot;
};
}
