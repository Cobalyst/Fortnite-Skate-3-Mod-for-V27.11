#include "RawInputGuard.h"
#include "Common.h"
#include "MinHook.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace
{
    HHOOK Hook = nullptr;
    std::map<UINT, long long> Counts;          // message id -> count since the last log
    long long RawByType[3] = {};               // WM_INPUT by device: mouse, keyboard, HID
    ULONGLONG LastLog = 0;
    std::vector<RAWINPUTDEVICE> Removed;       // registrations taken out while skating
    long long Dropped = 0;                     // Xbox HID messages kept from Fortnite since the last log

    // ---- skate controls only: keys kept from Fortnite ----
    ULONGLONG KeysKeptUntil = 0;
    // What Fortnite knows of each key, by the way it hears of it (window messages, raw input) and the key's
    // place on the keyboard. The release of a key goes where its press went: switching the mode with a key
    // held down leaves nothing stuck, in Fortnite or here.
    enum : uint8_t { KeyFree, KeyInGame, KeyKept };
    uint8_t KeyKnown[2][1024] = {};
    long long KeysKept = 0;

    bool KeepingKeys() { return KeysKeptUntil && GetTickCount64() < KeysKeptUntil; }

    // A key went down or up: true = Fortnite must not hear of it.
    bool KeepKey(int Way, UINT Vk, UINT Scan, bool bExtended, bool bUp, bool bAlt)
    {
        uint8_t& Known = KeyKnown[Way][(Scan & 0xFF) ? ((Scan & 0xFF) | (bExtended ? 0x100u : 0u)) : (0x200u | (Vk & 0xFF))];
        if (bUp)
        {
            const bool bKeep = Known == KeyKept;
            Known = KeyFree;
            return bKeep;
        }
        // Esc and Alt+F4 always reach the game; volume, media and browser keys are Windows' own.
        if (!KeepingKeys() || Vk == VK_ESCAPE || (Vk == VK_F4 && bAlt) || (Vk >= VK_BROWSER_BACK && Vk <= VK_LAUNCH_APP2))
        {
            Known = KeyInGame;
            return false;
        }
        if (Known != KeyInGame) Known = KeyKept;   // (a held key repeating: Fortnite still gets its release)
        KeysKept++;
        return true;
    }

    void Drop(MSG* M)
    {
        M->message = WM_NULL;
        M->wParam = 0;
        M->lParam = 0;
    }

    // ---- typing into an overlay ----
    // ATLAS's console and menu put their own window procedure in front of the game's and keep every key press while one
    // of them is open. The mod reads its keys straight from Windows, so the 0 of a typed "fly 40" reset the skate
    // engine. Therefore it is noted who got each press: a press that came off the queue for the game's window but never
    // arrived at the game's own window procedure is the overlay's.
    enum : uint8_t { NotSeen, Control, Text };
    WNDPROC GameCode = nullptr, GameNext = nullptr;   // the game's window procedure, and the way on into it
    bool bWatching = false;                // messages do come through it
    int PressOut = 0;                      // the key of a press that has come off the queue and not arrived yet
    uint8_t Went[256] = {};                // each key that is down: who got its press
    bool bTyping = false;                  // who got the last press of all
    int Presses = 0, TypingLogs = 0;

    void PressWent(int Vk, uint8_t To)
    {
        Went[Vk] = To;
        if (To == Text) Presses++;
        if (bTyping == (To == Text)) return;
        bTyping = To == Text;
        if (TypingLogs++ < 60)
        {
            if (bTyping) Log("[keys] an overlay (ATLAS's console or menu) has the keyboard: what is typed there does not work the mod");
            else Log("[keys] the keyboard is back (%d key presses went to the overlay)", Presses);
        }
        if (!bTyping) Presses = 0;
    }

    // The message loop is past the last press: if that were the game's, it would have arrived by now.
    void Settle()
    {
        if (PressOut) PressWent(PressOut, Text);
        PressOut = 0;
    }

    // Messages name Shift, Ctrl and Alt without their side.
    int KeyOf(WPARAM Vk, LPARAM L)
    {
        const bool bExtended = (L >> 24) & 1;
        if (Vk == VK_SHIFT) return ((L >> 16) & 0xFF) == 0x36 ? VK_RSHIFT : VK_LSHIFT;
        if (Vk == VK_CONTROL) return bExtended ? VK_RCONTROL : VK_LCONTROL;
        if (Vk == VK_MENU) return bExtended ? VK_RMENU : VK_LMENU;
        return int(Vk & 0xFF);
    }

    // A press on its way to the game's window, with something in front of the game that could keep it?
    bool CanBeKept(HWND W)
    {
        return bWatching && reinterpret_cast<WNDPROC>(GetClassLongPtrW(W, GCLP_WNDPROC)) == GameCode &&
               reinterpret_cast<WNDPROC>(GetWindowLongPtrW(W, GWLP_WNDPROC)) != GameCode;
    }

    LRESULT CALLBACK OnGameWindow(HWND W, UINT Message, WPARAM A, LPARAM B)
    {
        bWatching = true;
        if (Message == WM_KEYDOWN || Message == WM_SYSKEYDOWN)
        {
            // (the overlay may hand on another key than was pressed: F8 as the game's own console key)
            const int Vk = PressOut ? PressOut : KeyOf(A, B);
            PressOut = 0;
            PressWent(Vk, Control);
        }
        else if (Message == WM_KILLFOCUS) memset(Went, NotSeen, sizeof(Went));   // releases go to another window now
        return GameNext(W, Message, A, B);
    }

    void Watch(HWND W)
    {
        wchar_t Name[64] = {};
        GetClassNameW(W, Name, 64);
        GameCode = reinterpret_cast<WNDPROC>(GetClassLongPtrW(W, GCLP_WNDPROC));
        void* Target = reinterpret_cast<void*>(GameCode);
        const bool bOk = Target && MH_CreateHook(Target, reinterpret_cast<void*>(&OnGameWindow), reinterpret_cast<void**>(&GameNext)) == MH_OK &&
                         MH_EnableHook(Target) == MH_OK;
        Log("[keys] typing in ATLAS's console is kept apart from the mod's keys: %s (window \"%ls\")", bOk ? "yes" : "NO", Name);
    }

    void WatchGameWindow()
    {
        HWND Found = nullptr;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND W, LPARAM Out) -> BOOL
        {
            wchar_t Name[64] = {};
            if (!GetClassNameW(W, Name, 64) || wcscmp(Name, L"UnrealWindow") != 0) return TRUE;
            *reinterpret_cast<HWND*>(Out) = W;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&Found));
        if (Found) Watch(Found);
        else Log("[keys] no game window yet: the first key press shows which one it is");
    }

    const char* MessageName(UINT M)
    {
        switch (M)
        {
        case WM_INPUT: return "WM_INPUT";
        case WM_INPUT_DEVICE_CHANGE: return "WM_INPUT_DEVICE_CHANGE";
        case WM_MOUSEMOVE: return "WM_MOUSEMOVE";
        case WM_TIMER: return "WM_TIMER";
        case WM_PAINT: return "WM_PAINT";
        case WM_KEYDOWN: return "WM_KEYDOWN";
        case WM_KEYUP: return "WM_KEYUP";
        case WM_CHAR: return "WM_CHAR";
        case WM_SETCURSOR: return "WM_SETCURSOR";
        case WM_NCHITTEST: return "WM_NCHITTEST";
        case WM_DEVICECHANGE: return "WM_DEVICECHANGE";
        case WM_SYSKEYDOWN: return "WM_SYSKEYDOWN";
        case WM_USER: return "WM_USER";
        default: return nullptr;
        }
    }

    void LogCounts()
    {
        std::vector<std::pair<long long, UINT>> V;
        long long Total = 0;
        for (auto& [M, N] : Counts) { V.push_back({ N, M }); Total += N; }
        std::sort(V.rbegin(), V.rend());
        std::string Line;
        char Buf[96];
        for (size_t i = 0; i < V.size() && i < 10; i++)
        {
            const char* Name = MessageName(V[i].second);
            if (Name) snprintf(Buf, sizeof(Buf), "%s %lld, ", Name, V[i].first);
            else snprintf(Buf, sizeof(Buf), "0x%04X %lld, ", V[i].second, V[i].first);
            Line += Buf;
        }
        Log("[messages] last minute: %lld messages (%.0f a second) | raw input: mouse %lld, keyboard %lld, controller/HID %lld (%lld kept from Fortnite) | key presses kept from Fortnite %lld | %s",
            Total, double(Total) / 60.0, RawByType[0], RawByType[1], RawByType[2], Dropped, KeysKept, Line.c_str());
        Dropped = 0;
        KeysKept = 0;
        Counts.clear();
        RawByType[0] = RawByType[1] = RawByType[2] = 0;
    }

    bool bSkatingNow = false;
    std::map<HANDLE, bool> XboxDevice;   // raw input device handle -> a Microsoft (Xbox) HID controller

    bool IsXbox(HANDLE Device)
    {
        auto It = XboxDevice.find(Device);
        if (It != XboxDevice.end()) return It->second;
        RID_DEVICE_INFO Info{};
        Info.cbSize = sizeof(Info);
        UINT Size = sizeof(Info);
        bool bXbox = false;
        if (GetRawInputDeviceInfoW(Device, RIDI_DEVICEINFO, &Info, &Size) != UINT(-1) && Info.dwType == RIM_TYPEHID)
            bXbox = Info.hid.dwVendorId == 0x045E;
        if (XboxDevice.size() > 64) XboxDevice.clear();
        XboxDevice[Device] = bXbox;
        Log("[messages] controller raw input from device %p: vendor 0x%04lX product 0x%04lX%s", Device, Info.hid.dwVendorId, Info.hid.dwProductId,
            bXbox ? " (Xbox: kept from Fortnite while skating)" : "");
        return bXbox;
    }

    LRESULT CALLBACK OnMessage(int Code, WPARAM W, LPARAM L)
    {
        if (Code == HC_ACTION && L && W == PM_REMOVE)
        {
            MSG* M = reinterpret_cast<MSG*>(L);
            Counts[M->message]++;
            Settle();
            if (M->message == WM_INPUT)
            {
                RAWINPUTHEADER H{};
                UINT Size = sizeof(H);
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(M->lParam), RID_HEADER, &H, &Size, sizeof(RAWINPUTHEADER)) == sizeof(H) && H.dwType <= 2)
                {
                    RawByType[H.dwType]++;
                    // While skating, the Xbox pad's raw HID messages never reach Fortnite's window: its
                    // generic-HID controller path handled each one slowly (game thread stuck in the
                    // message pump while the pad was used: 12-28 fps lows, fine on keyboard). The skate
                    // engine and Fortnite read the pad through XInput. Windows still gets the message
                    // for its own clean-up (DefWindowProc), then the window sees WM_NULL.
                    if (bSkatingNow && H.dwType == RIM_TYPEHID && IsXbox(H.hDevice))
                    {
                        DefWindowProcW(M->hwnd, WM_INPUT, M->wParam, M->lParam);
                        Drop(M);
                        Dropped++;
                    }
                    else if (H.dwType == RIM_TYPEKEYBOARD)
                    {
                        RAWINPUT R{};
                        UINT RSize = sizeof(R);
                        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(M->lParam), RID_INPUT, &R, &RSize, sizeof(RAWINPUTHEADER)) != UINT(-1))
                        {
                            const RAWKEYBOARD& K = R.data.keyboard;
                            if (KeepKey(1, K.VKey, K.MakeCode, (K.Flags & RI_KEY_E0) != 0, (K.Flags & RI_KEY_BREAK) != 0, (GetKeyState(VK_MENU) & 0x8000) != 0))
                            {
                                DefWindowProcW(M->hwnd, WM_INPUT, M->wParam, M->lParam);
                                Drop(M);
                            }
                        }
                    }
                }
            }
            else if (M->message == WM_KEYDOWN || M->message == WM_SYSKEYDOWN || M->message == WM_KEYUP || M->message == WM_SYSKEYUP)
            {
                const bool bUp = M->message == WM_KEYUP || M->message == WM_SYSKEYUP;
                const int Vk = KeyOf(M->wParam, M->lParam);
                if (!bUp && !GameCode && M->hwnd) Watch(M->hwnd);
                const bool bKept = KeepKey(0, UINT(M->wParam), UINT(M->lParam >> 16) & 0xFF, ((M->lParam >> 24) & 1) != 0, bUp, ((M->lParam >> 29) & 1) != 0);
                if (bUp) Went[Vk] = NotSeen;
                else if (!bKept && CanBeKept(M->hwnd)) PressOut = Vk;
                else PressWent(Vk, Control);
                if (bKept) Drop(M);
            }
            else if (M->message == WM_CHAR || M->message == WM_SYSCHAR || M->message == WM_DEADCHAR || M->message == WM_SYSDEADCHAR || M->message == WM_UNICHAR)
            {
                if (KeepingKeys() && M->wParam != VK_ESCAPE) Drop(M);
            }
            const ULONGLONG Now = GetTickCount64();
            if (!LastLog) LastLog = Now;
            if (Now - LastLog >= 60000) { LastLog = Now; LogCounts(); }
        }
        return CallNextHookEx(Hook, Code, W, L);
    }

    std::vector<RAWINPUTDEVICE> Registered()
    {
        UINT N = 0;
        GetRegisteredRawInputDevices(nullptr, &N, sizeof(RAWINPUTDEVICE));
        std::vector<RAWINPUTDEVICE> List(N);
        if (N && GetRegisteredRawInputDevices(List.data(), &N, sizeof(RAWINPUTDEVICE)) == UINT(-1)) List.clear();
        List.resize(std::min<size_t>(List.size(), N));
        return List;
    }

    std::string Describe(const std::vector<RAWINPUTDEVICE>& List)
    {
        std::string S;
        char Buf[96];
        for (auto& D : List)
        {
            snprintf(Buf, sizeof(Buf), "page 0x%02X usage 0x%02X flags 0x%X window %p; ", D.usUsagePage, D.usUsage, D.dwFlags, D.hwndTarget);
            S += Buf;
        }
        return S.empty() ? "none" : S;
    }

    // Generic desktop joystick (4), gamepad (5), multi-axis controller (8).
    bool IsController(const RAWINPUTDEVICE& D) { return D.usUsagePage == 0x01 && (D.usUsage == 0x04 || D.usUsage == 0x05 || D.usUsage == 0x08); }
}

namespace
{
    // Fortnite never gets controller raw input (by design: Fortnite is played on keyboard and
    // mouse, the controller is for skating, read by PadReader.exe). Its RegisterRawInputDevices calls
    // go through with the joystick / gamepad / multi-axis entries taken out, so Windows never queues
    // the pad's HID reports to the game window: no message to fetch and clean up on the game thread.
    using RegisterFn = BOOL(WINAPI*)(PCRAWINPUTDEVICE, UINT, UINT);
    RegisterFn OrigRegister = nullptr;
    int StripLogs = 0;

    BOOL WINAPI Register(PCRAWINPUTDEVICE Devices, UINT Count, UINT Size)
    {
        if (!Devices || Size != sizeof(RAWINPUTDEVICE)) return OrigRegister(Devices, Count, Size);
        std::vector<RAWINPUTDEVICE> Keep;
        Keep.reserve(Count);
        for (UINT i = 0; i < Count; i++)
        {
            const RAWINPUTDEVICE& D = Devices[i];
            if (IsController(D) && !(D.dwFlags & RIDEV_REMOVE))
            {
                if (StripLogs++ < 20)
                    Log("[rawinput] Fortnite asked for controller raw input (page 0x%02X usage 0x%02X, flags 0x%X): left out", D.usUsagePage, D.usUsage, D.dwFlags);
                continue;
            }
            Keep.push_back(D);
        }
        if (Keep.size() == Count) return OrigRegister(Devices, Count, Size);
        if (Keep.empty()) return TRUE;
        return OrigRegister(Keep.data(), UINT(Keep.size()), Size);
    }
}

void RawInputGuard::InstallFilter()
{
    if (OrigRegister) return;
    void* Target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "RegisterRawInputDevices"));
    const bool bOk = Target && MH_CreateHook(Target, reinterpret_cast<void*>(&Register), reinterpret_cast<void**>(&OrigRegister)) == MH_OK &&
                     MH_EnableHook(Target) == MH_OK;
    Log("[rawinput] controller raw input kept out of Fortnite: %s", bOk ? "on" : "FAILED");
}

void RawInputGuard::Install()
{
    if (Hook) return;
    Hook = SetWindowsHookExW(WH_GETMESSAGE, OnMessage, nullptr, GetCurrentThreadId());
    Log("[messages] counting the game thread's window messages: %s", Hook ? "on" : "FAILED");
    if (Hook) WatchGameWindow();
}

bool RawInputGuard::Typed(int Vk)
{
    if (Vk <= 0 || Vk > 255) return false;
    Settle();
    // Down, but its message has not come yet (or never comes): as the last press.
    return Went[Vk] == Text || (Went[Vk] == NotSeen && bTyping);
}

namespace
{
    bool bSkating = false;

    // Takes out every controller registration found (remembering the first copy of each).
    void RemoveControllers(bool bRemember)
    {
        for (const RAWINPUTDEVICE& D : Registered())
        {
            if (!IsController(D)) continue;
            RAWINPUTDEVICE R{ D.usUsagePage, D.usUsage, RIDEV_REMOVE, nullptr };
            if (!RegisterRawInputDevices(&R, 1, sizeof(R)))
            {
                Log("[rawinput] could not switch off page 0x%02X usage 0x%02X (error %lu)", D.usUsagePage, D.usUsage, GetLastError());
                continue;
            }
            bool bKnown = false;
            for (auto& K : Removed) bKnown |= K.usUsagePage == D.usUsagePage && K.usUsage == D.usUsage;
            if (bRemember && !bKnown) Removed.push_back(D);
            Log("[rawinput] controller raw input (page 0x%02X usage 0x%02X, flags 0x%X) switched off%s", D.usUsagePage, D.usUsage, D.dwFlags,
                bRemember ? " while skating; the pad is read through XInput" : "");
        }
    }
}

void RawInputGuard::Tick(bool bServer)
{
    static ULONGLONG Last = 0;
    const ULONGLONG Now = GetTickCount64();
    if (Now - Last < 2000) return;
    Last = Now;
    if (bServer)
    {
        static bool bListed = false;
        if (!bListed) { bListed = true; Log("[rawinput] server process registered: %s", Describe(Registered()).c_str()); }
        RemoveControllers(false);   // the server never needs controller input (XInputFix blinds it too)
    }
    else
    {
        // Registered before the filter was in place: taken out once (the filter keeps it out).
        static int Checks = 0;
        if (Checks < 30) { Checks++; RemoveControllers(false); }
    }
}

void RawInputGuard::KeepKeyboard(bool bOn)
{
    KeysKeptUntil = bOn ? GetTickCount64() + 1000 : 0;
}

void RawInputGuard::BeginSkating()
{
    bSkating = true;
    bSkatingNow = true;
    Log("[rawinput] registered for this process: %s", Describe(Registered()).c_str());
}

void RawInputGuard::EndSkating()
{
    bSkating = false;
    bSkatingNow = false;
    // Registrations removed by an earlier build are put back (none are removed any more).
    for (const RAWINPUTDEVICE& D : Removed) RegisterRawInputDevices(&D, 1, sizeof(D));
    Removed.clear();
}
