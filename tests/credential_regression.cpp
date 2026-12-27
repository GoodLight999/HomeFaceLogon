#include <ntstatus.h>
#define WIN32_NO_STATUS
#include <windows.h>
#include <powrprof.h>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <functional>
#include "../src/provider/config.h"
#include "../src/setup/credential_input.h"
#include "../src/common/camera_preference.h"

static ULONGLONG testAwakeMs = 0;
static ULONGLONG testUptimeMs = 0;
static BOOL WINAPI TestUnbiasedClock(PULONGLONG ticks) { *ticks = testAwakeMs * 10000ULL; return TRUE; }
static ULONGLONG WINAPI TestUptimeClock() { return testUptimeMs; }
#define QueryUnbiasedInterruptTime TestUnbiasedClock
#define GetTickCount64 TestUptimeClock
#include "../src/common/scan_timeout.h"
#undef GetTickCount64
#undef QueryUnbiasedInterruptTime

static int pinChecks = 0;
static int hostLaunches = 0;
static bool decryptFails = false;
static BOOL WINAPI TestCreateProcessW(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
    BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION)
{
    ++hostLaunches;
    SetLastError(ERROR_FILE_NOT_FOUND);
    return FALSE; // Unit tests never start the installed camera host.
}
// Display power is driven by the tests, through the callback the provider registers.
static DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS displayCallback = {};
static int displayRegistrations = 0;
static DWORD displayRegisterError = ERROR_SUCCESS;
static constexpr DWORD NO_INITIAL_STATE = 99;
static DWORD displayInitial = 1;
static bool useRealDisplayApi = false;
static DWORD testInputTick = 0;
static ULONG sendDisplay(const DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS& target, DWORD value) {
    BYTE raw[sizeof(POWERBROADCAST_SETTING) + sizeof(DWORD)] = {};
    auto setting = reinterpret_cast<POWERBROADCAST_SETTING*>(raw);
    setting->PowerSetting = GUID_SESSION_DISPLAY_STATUS;
    setting->DataLength = sizeof(DWORD);
    memcpy(setting->Data, &value, sizeof(value));
    return target.Callback(target.Context, PBT_POWERSETTINGCHANGE, setting);
}
static const auto realRegister = &PowerSettingRegisterNotification;
static const auto realUnregister = &PowerSettingUnregisterNotification;
static DWORD WINAPI TestRegisterDisplay(LPCGUID setting, DWORD flags, HANDLE recipient, PHPOWERNOTIFY handle) {
    if (useRealDisplayApi) return realRegister(setting, flags, recipient, handle);
    if (displayRegisterError != ERROR_SUCCESS) return displayRegisterError;
    if (!IsEqualGUID(*setting, GUID_SESSION_DISPLAY_STATUS) || flags != DEVICE_NOTIFY_CALLBACK) return ERROR_INVALID_PARAMETER;
    displayCallback = *static_cast<DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS*>(recipient);
    ++displayRegistrations;
    *handle = reinterpret_cast<HPOWERNOTIFY>(static_cast<ULONG_PTR>(1));
    if (displayInitial != NO_INITIAL_STATE) sendDisplay(displayCallback, displayInitial);
    return ERROR_SUCCESS;
}
static DWORD WINAPI TestUnregisterDisplay(HPOWERNOTIFY handle) {
    if (useRealDisplayApi) return realUnregister(handle);
    // Windows waits here for a running callback, so holding a lock the callback
    // needs would hang LogonUI. Deliver one last change from another thread.
    std::thread(sendDisplay, displayCallback, 0).join();
    --displayRegistrations;
    return ERROR_SUCCESS;
}
static BOOL WINAPI TestGetLastInputInfo(PLASTINPUTINFO input) { input->dwTime = testInputTick; return TRUE; }
static HRESULT TestRetrieveNegotiateAuthPackage(ULONG* package);
#define PowerSettingRegisterNotification TestRegisterDisplay
#define PowerSettingUnregisterNotification TestUnregisterDisplay
#define GetLastInputInfo TestGetLastInputInfo
#define CreateProcessW TestCreateProcessW
#define RetrieveNegotiateAuthPackage TestRetrieveNegotiateAuthPackage
#include "../src/provider/CSampleCredential.cpp"
#undef CreateProcessW
#undef PowerSettingRegisterNotification
#undef PowerSettingUnregisterNotification
#undef GetLastInputInfo
#undef RetrieveNegotiateAuthPackage

HINSTANCE g_hinst = GetModuleHandleW(nullptr);
static int liveObjects = 0; // Every COM object holds one DLL reference until its destructor.
void DllAddRef() { ++liveObjects; }
void DllRelease() { --liveObjects; }
void LogInit() {}
void LogShutdown() {}
void LogInfo(const wchar_t*, ...) {}
void LogError(const wchar_t*, ...) {}
std::wstring MaskQualifiedUserName(const std::wstring&) { return L"masked"; }
std::wstring MaskSid(const std::wstring&) { return L"masked"; }
bool LoadAppConfig(AppConfig* config) { *config = {}; config->scanTimeoutMs = 10000; return true; }
bool VerifyPin(PCWSTR pin) { ++pinChecks; return wcscmp(pin, L"1234") == 0; }
bool LoadAndDecryptPassword(PWSTR* password) {
    if (decryptFails) return false;
    return SUCCEEDED(SHStrDupW(L"Dummy-Regression-Password", password));
}
static HRESULT TestRetrieveNegotiateAuthPackage(ULONG* package) { *package = 0x55; return S_OK; }

static void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
class CredentialTestAccess {
public:
    static HWND powerWindow(CSampleCredential* c) {
        check(SUCCEEDED(c->_CreateMessageWindow()), "resume timer window failed");
        check(c->_resumeTimerId != 0, "resume timer registration failed");
        return c->_hMessageWindow;
    }
    static void pump(CSampleCredential* c) {
        MSG message;
        while (PeekMessageW(&message, c->_hMessageWindow, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    }
    static void fakeActiveScan(CSampleCredential* c) { c->_fScanning = true; }
    static bool scanning(CSampleCredential* c) { return c->_fScanning; }
    static void finishNoMatch(CSampleCredential* c) { c->_HandlePipeMessage(5); }
    static void enableRetry(CSampleCredential* c) { c->_rgCredProvFieldDescriptors[SFI_LAUNCHWINDOW_LINK].cpft = CPFT_COMMAND_LINK; }
    static void submit(CSampleCredential* c) { c->_fSubmitting = true; }
    static void ageWake(CSampleCredential* c) { if (c->_displayWokeAt) c->_displayWokeAt -= UNATTENDED_WAKE_MS; }
    static void ageInput(CSampleCredential* c) { if (c->_inputSinceDisplayOffAt) c->_inputSinceDisplayOffAt -= DISPLAY_OFF_DISTRUST_MS; }
    static bool scanStarted(CSampleCredential* c, int& launches) {
        // Launches are stubbed, so mark the session running as a real one would be.
        const bool once = hostLaunches == launches + 1;
        launches = hostLaunches;
        c->_fScanning = true;
        return once;
    }
    static void ageCooldown(CSampleCredential* c) { c->_inputScanNotBefore -= INPUT_SCAN_COOLDOWN_MS; }
    static void finishCameraError(CSampleCredential* c) { c->_HandlePipeMessage(6); }
    static bool hasWindow(CSampleCredential* c) { return c->_hMessageWindow != nullptr; }
    static void queueNoMatch(CSampleCredential* c) {
        PostMessageW(c->_hMessageWindow, WM_HOST_MESSAGE, c->_scanGeneration, 5);
    }
    static PCWSTR pin(CSampleCredential* c) { return c->_rgFieldStrings[SFI_PASSWORD]; }
    static void tick(CSampleCredential* c) { SendMessageW(c->_hMessageWindow, WM_TIMER, RESUME_TIMER, 0); pump(c); }
    static void display(CSampleCredential* c, DWORD value) { // delivered off the UI thread, as Windows does
        std::thread(sendDisplay, displayCallback, value).join();
        pump(c);
    }
    static void displayOffStopsRunningHost(CSampleCredential* c) {
        wchar_t name[128];
        swprintf_s(name, L"\\\\.\\pipe\\HflDisplayRegression-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        c->_hPipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 1024, 1024, 0, nullptr);
        c->_hPipeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        wchar_t executable[MAX_PATH]; GetModuleFileNameW(nullptr, executable, MAX_PATH);
        std::wstring command = L"\"" + std::wstring(executable) + L"\" --idle-host";
        STARTUPINFOW startup = {sizeof(startup)}; PROCESS_INFORMATION process = {};
        check(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &process) != FALSE, "test host failed");
        CloseHandle(process.hThread);
        HANDLE watched = nullptr;
        DuplicateHandle(GetCurrentProcess(), process.hProcess, GetCurrentProcess(), &watched, SYNCHRONIZE, FALSE, 0);
        c->_hHostProcess = process.hProcess;
        c->_fScanning = true;
        c->_hPipeReadThread = CreateThread(nullptr, 0, c->_PipeReadThreadProc, c, 0, nullptr);
        Sleep(20);
        const auto started = GetTickCount64();
        display(c, 0);
        check(GetTickCount64() - started < 1000, "display-off blocked the UI thread");
        check(WaitForSingleObject(watched, 2000) == WAIT_OBJECT_0, "camera host kept running in the dark");
        check(!c->_fScanning && c->_hPipeReadThread == INVALID_HANDLE_VALUE && c->_hPipe == INVALID_HANDLE_VALUE,
            "display-off left scan resources open");
        CloseHandle(watched);
    }
    static void queueOldMatch(CSampleCredential* c) {
        PostMessageW(c->_hMessageWindow, WM_HOST_MESSAGE, c->_scanGeneration, 4);
    }
    static CSampleCredential* create() {
        auto c = new CSampleCredential;
        c->_cpus = CPUS_LOGON;
        c->_fIsLocalUser = true;
        SHStrDupW(L".\\DummyRegressionUser", &c->_pszQualifiedUserName);
        c->_rgCredProvFieldDescriptors[SFI_PASSWORD].cpft = CPFT_PASSWORD_TEXT;
        SHStrDupW(L"", &c->_rgFieldStrings[SFI_PASSWORD]);
        return c;
    }
    static void match(CSampleCredential* c) { c->_fFaceAuthSuccess = true; c->_faceMatchedAt = GetTickCount64(); }
    static void expireMatch(CSampleCredential* c) { c->_faceMatchedAt = GetTickCount64() - 10001; }
    static bool pending(CSampleCredential* c) { return c->_fFaceAuthSuccess || c->_fSubmitting; }
    static CSampleProvider* attachProvider(CSampleCredential* c) {
        auto p = new CSampleProvider;
        p->_pCredential = c;
        c->AddRef();
        c->SetProvider(p);
        return p;
    }
    static bool autoLogon(CSampleProvider* p) { return p->_fAutoLogon; }
    static void nonLocal(CSampleCredential* c) {
        c->_fIsLocalUser = false;
        CoTaskMemFree(c->_pszQualifiedUserName);
        SHStrDupW(L"MicrosoftAccount\\" L"dummy@example.invalid", &c->_pszQualifiedUserName);
    }
    static void staleMessage(CSampleCredential* c) {
        check(SUCCEEDED(c->_CreateMessageWindow()), "event window failed");
        c->_fScanning = true;
        PostMessageW(c->_hMessageWindow, WM_HOST_MESSAGE, c->_scanGeneration, 4);
        c->_StopHostProcess();
        MSG message;
        while (PeekMessageW(&message, c->_hMessageWindow, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        check(!c->_fFaceAuthSuccess, "cancelled result was accepted");
    }
    static void queuedMatch(CSampleCredential* c) {
        check(SUCCEEDED(c->_CreateMessageWindow()), "event window failed");
        c->_fScanning = true;
        const UINT_PTR generation = c->_scanGeneration;
        std::thread producer([=] { PostMessageW(c->_hMessageWindow, WM_HOST_MESSAGE, generation, 4); });
        producer.join();
        check(!c->_fFaceAuthSuccess, "worker modified credential before UI delivery");
        MSG message;
        while (PeekMessageW(&message, c->_hMessageWindow, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        check(c->_fFaceAuthSuccess, "current match was not delivered");
    }
    static void cancelPendingRead(CSampleCredential* c, bool connected) {
        check(SUCCEEDED(c->_CreateMessageWindow()), "event window failed");
        wchar_t name[128];
        swprintf_s(name, L"\\\\.\\pipe\\HflRegression-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        c->_hPipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 1024, 1024, 0, nullptr);
        check(c->_hPipe != INVALID_HANDLE_VALUE, "test pipe failed");
        c->_hPipeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        c->_hHostProcess = OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId());
        c->_fScanning = true;
        c->_hPipeReadThread = CreateThread(nullptr, 0, c->_PipeReadThreadProc, c, 0, nullptr);
        HANDLE client = INVALID_HANDLE_VALUE;
        if (connected) {
            for (int i = 0; i < 100 && client == INVALID_HANDLE_VALUE; ++i) {
                client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                if (client == INVALID_HANDLE_VALUE) Sleep(10);
            }
            check(client != INVALID_HANDLE_VALUE, "test client failed");
        }
        Sleep(20);
        auto started = GetTickCount64();
        c->_StopHostProcess();
        check(GetTickCount64() - started < 1000, "pipe cancellation did not finish promptly");
        if (client != INVALID_HANDLE_VALUE) CloseHandle(client);
    }
    static void adviseDuringScan(CSampleCredential* c, ICredentialProviderCredentialEvents* events) {
        check(SUCCEEDED(c->_CreateMessageWindow()), "event window failed");
        c->_fScanning = true;
        const UINT_PTR generation = c->_scanGeneration;
        c->Advise(events); // LogonUI may (re)issue Advise after SetSelected started the camera.
        check(c->_fScanning && c->_scanGeneration == generation, "Advise stopped the running camera session");
        PostMessageW(c->_hMessageWindow, WM_HOST_MESSAGE, generation, 4);
        MSG message;
        while (PeekMessageW(&message, c->_hMessageWindow, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        check(c->_fFaceAuthSuccess, "match after Advise was not delivered");
    }
    static void childExit(CSampleCredential* c) {
        check(SUCCEEDED(c->_CreateMessageWindow()), "event window failed");
        wchar_t name[128];
        swprintf_s(name, L"\\\\.\\pipe\\HflExitRegression-%lu-%llu", GetCurrentProcessId(), GetTickCount64());
        c->_hPipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 1024, 1024, 0, nullptr);
        check(c->_hPipe != INVALID_HANDLE_VALUE, "test pipe failed");
        c->_hPipeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        c->_sessionNonceHi = 11; c->_sessionNonceLo = 22;
        wchar_t executable[MAX_PATH]; GetModuleFileNameW(nullptr, executable, MAX_PATH);
        std::wstring command = L"\"" + std::wstring(executable) + L"\" --pipe-client " + name;
        STARTUPINFOW startup = {sizeof(startup)}; PROCESS_INFORMATION process = {};
        check(CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &process) != FALSE, "test child failed");
        CloseHandle(process.hThread);
        c->_hHostProcess = process.hProcess;
        c->_fScanning = true;
        c->_hPipeReadThread = CreateThread(nullptr, 0, c->_PipeReadThreadProc, c, 0, nullptr);
        check(WaitForSingleObject(c->_hPipeReadThread, 3000) == WAIT_OBJECT_0, "final pipe message was not read");
        MSG message;
        while (PeekMessageW(&message, c->_hMessageWindow, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
        check(c->_fFaceAuthSuccess, "final match was lost when child exited");
    }
};

// Minimal LogonUI callback: only identity matters for Advise ordering tests.
class TestEvents : public ICredentialProviderCredentialEvents2 {
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == __uuidof(ICredentialProviderCredentialEvents) ||
            riid == __uuidof(ICredentialProviderCredentialEvents2)) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return 1; }
    IFACEMETHODIMP_(ULONG) Release() override { return 1; }
    IFACEMETHODIMP SetFieldState(ICredentialProviderCredential*, DWORD, CREDENTIAL_PROVIDER_FIELD_STATE) override { return S_OK; }
    IFACEMETHODIMP SetFieldInteractiveState(ICredentialProviderCredential*, DWORD, CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE) override { return S_OK; }
    IFACEMETHODIMP SetFieldString(ICredentialProviderCredential*, DWORD, LPCWSTR text) override {
        if (auto hook = std::move(onFieldString)) { onFieldString = nullptr; hook(text); }
        return S_OK;
    }
    std::function<void(LPCWSTR)> onFieldString; // Runs once, as re-entrant LogonUI code would.
    IFACEMETHODIMP SetFieldCheckbox(ICredentialProviderCredential*, DWORD, BOOL, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP SetFieldBitmap(ICredentialProviderCredential*, DWORD, HBITMAP) override { return S_OK; }
    IFACEMETHODIMP SetFieldComboBoxSelectedItem(ICredentialProviderCredential*, DWORD, DWORD) override { return S_OK; }
    IFACEMETHODIMP DeleteFieldComboBoxItem(ICredentialProviderCredential*, DWORD, DWORD) override { return S_OK; }
    IFACEMETHODIMP AppendFieldComboBoxItem(ICredentialProviderCredential*, DWORD, LPCWSTR) override { return S_OK; }
    IFACEMETHODIMP SetFieldSubmitButton(ICredentialProviderCredential*, DWORD, DWORD) override { return S_OK; }
    IFACEMETHODIMP OnCreatingWindow(HWND* hwnd) override { *hwnd = nullptr; return S_OK; }
    IFACEMETHODIMP BeginFieldUpdates() override { return S_OK; }
    IFACEMETHODIMP EndFieldUpdates() override { return S_OK; }
    IFACEMETHODIMP SetFieldOptions(ICredentialProviderCredential*, DWORD, CREDENTIAL_PROVIDER_CREDENTIAL_FIELD_OPTIONS) override { return S_OK; }
};

// Shared by the display and follow-up tests: a tile advised on a display state,
// with the last input a minute old.
static CSampleCredential* beginTile(TestEvents& events, DWORD initial) {
    displayInitial = initial;
    testInputTick = GetTickCount() - 60000;
    auto c = CredentialTestAccess::create();
    check(SUCCEEDED(c->Advise(&events)), "display test advise failed");
    return c;
}
static void endTile(CSampleCredential* c) { c->UnAdvise(); c->Release(); }

static void testScanFollowUps() {
    using T = CredentialTestAccess;
    TestEvents events;
    BOOL autoLogon = FALSE;
    int launches;

    // The display woke, the scan timed out, and only later does someone sit down.
    auto c = beginTile(events, 1);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "first scan did not start");
    testInputTick += 10000;
    T::tick(c);
    check(hostLaunches == launches, "input restarted a running scan");
    T::finishNoMatch(c);
    T::tick(c);
    check(hostLaunches == launches, "input from before the timeout restarted the scan");
    for (int i = 0; i < 8; ++i) { testInputTick += 500; T::tick(c); }
    check(hostLaunches == launches, "continuous input counted as someone returning");
    testInputTick -= 200; // Windows does not guarantee that this tick only increases.
    T::tick(c);
    check(hostLaunches == launches, "input tick stepping back counted as someone returning");
    testInputTick += 30000;
    T::tick(c);
    check(T::scanStarted(c, launches), "returning user on a lit lock screen was not scanned");
    T::finishNoMatch(c);
    testInputTick += 4000;
    T::tick(c); T::tick(c);
    check(hostLaunches == launches, "input scans ignored their cooldown");
    T::ageCooldown(c);
    T::tick(c);
    check(T::scanStarted(c, launches), "return during the cooldown was forgotten");
    T::finishNoMatch(c);
    T::ageCooldown(c);
    T::tick(c);
    check(hostLaunches == launches, "one return kept restarting scans");
    T::display(c, 0);
    testInputTick += 30000;
    T::tick(c);
    check(hostLaunches == launches, "return watch survived display-off");
    T::display(c, 1); T::ageWake(c); T::tick(c);
    check(T::scanStarted(c, launches), "wake after a return watch did not scan");
    T::finishNoMatch(c);
    c->SetDeselected();
    testInputTick += 30000;
    T::tick(c);
    check(hostLaunches == launches, "return watch survived deselection");
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "reselection did not scan");
    T::finishNoMatch(c);
    c->UnAdvise();
    check(SUCCEEDED(c->Advise(&events)), "re-advise failed");
    testInputTick += 30000;
    T::tick(c);
    check(hostLaunches == launches, "return watch survived UnAdvise");
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "scan after re-advise did not start");
    T::finishNoMatch(c);
    T::match(c);
    testInputTick += 30000;
    T::tick(c);
    check(hostLaunches == launches && T::pending(c), "returning input disturbed a face match");
    endTile(c);
    std::cout << "PASS someone returning to a lit, timed-out lock screen is scanned, with a cooldown\n";

    // The display wakes while a scan begun in the dark is still running.
    for (bool cameraError : {false, true}) {
        c = beginTile(events, 0);
        T::enableRetry(c);
        launches = hostLaunches;
        c->SetSelected(&autoLogon);
        c->CommandLinkClicked(SFI_LAUNCHWINDOW_LINK);
        check(T::scanStarted(c, launches), "manual scan in the dark did not start");
        testInputTick = GetTickCount();
        T::display(c, 1);
        check(hostLaunches == launches && T::scanning(c), "display wake interrupted a running scan");
        if (cameraError) T::finishCameraError(c); else T::finishNoMatch(c);
        check(T::scanStarted(c, launches), "display wake during a scan was dropped");
        if (cameraError) T::finishCameraError(c); else T::finishNoMatch(c);
        T::tick(c);
        check(hostLaunches == launches, "display wake during a scan repeated more than once");
        endTile(c);
    }
    c = beginTile(events, 0);
    T::enableRetry(c);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    c->CommandLinkClicked(SFI_LAUNCHWINDOW_LINK);
    check(T::scanStarted(c, launches), "second manual scan did not start");
    testInputTick = GetTickCount();
    T::display(c, 1);
    T::display(c, 0);
    check(!T::scanning(c), "display-off left the follow-up scan running");
    T::tick(c);
    check(hostLaunches == launches, "follow-up scan survived display-off");
    endTile(c);
    std::cout << "PASS display wake during a running scan is kept for exactly one follow-up\n";

    // Windows reports "off" twice: the wake in between was lost.
    c = beginTile(events, 0);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    testInputTick = GetTickCount();
    T::tick(c); // Input noticed; the distrust period is running.
    T::display(c, 0);
    T::ageInput(c);
    T::tick(c); T::ageInput(c); T::tick(c);
    check(hostLaunches == launches, "input older than the latest display-off caused a dark scan");
    testInputTick += 100;
    T::tick(c); T::ageInput(c); T::tick(c);
    check(T::scanStarted(c, launches), "repeated display-off disabled the stale-report escape");
    endTile(c);
    std::cout << "PASS repeated display-off restarts the input baseline\n";

    // Tick arithmetic across the DWORD sign bit and small clock skew.
    for (DWORD days : {1, 25, 30, 49}) {
        c = beginTile(events, 0);
        launches = hostLaunches;
        c->SetSelected(&autoLogon);
        testInputTick = GetTickCount() - days * 24 * 3600 * 1000;
        T::display(c, 1);
        check(hostLaunches == launches, "weeks without input looked like recent input");
        testInputTick = GetTickCount() + 300;
        T::tick(c);
        check(T::scanStarted(c, launches), "input slightly ahead of the clock was not recent");
        T::finishNoMatch(c);
        testInputTick += days * 24 * 3600 * 1000;
        T::tick(c);
        check(T::scanStarted(c, launches), "return after weeks of idleness was not recognized");
        endTile(c);
    }
    std::cout << "PASS idle times from one day to 49 days are measured correctly\n";
}

static void testReentrantTeardown() {
    using T = CredentialTestAccess;
    TestEvents events;
    BOOL autoLogon = FALSE;
    const int liveBefore = liveObjects;

    // LogonUI releases the tile while the scan is being started from the timer.
    auto c = beginTile(events, 0);
    c->SetSelected(&autoLogon);
    int launches = hostLaunches;
    bool aliveInCallback = false;
    const HWND window = T::powerWindow(c);
    std::thread(sendDisplay, displayCallback, 1).join();
    testInputTick = GetTickCount();
    events.onFieldString = [&](LPCWSTR text) {
        c->UnAdvise();
        c->Release(); // LogonUI's last reference
        aliveInCallback = liveObjects == liveBefore + 1 && wcslen(text) > 0;
    };
    SendMessageW(window, WM_TIMER, RESUME_TIMER, 0);
    check(aliveInCallback, "tile was destroyed while its own window procedure was running");
    check(liveObjects == liveBefore, "tile leaked or was destroyed twice after re-entrant release");
    check(hostLaunches == launches && !IsWindow(window), "camera host was launched for a released tile");
    check(displayRegistrations == 0, "re-entrant release leaked the display subscription");

    // The same while a finished scan reports its result, with a follow-up due.
    c = beginTile(events, 0);
    T::enableRetry(c);
    c->SetSelected(&autoLogon);
    launches = hostLaunches;
    c->CommandLinkClicked(SFI_LAUNCHWINDOW_LINK);
    check(T::scanStarted(c, launches), "scan before re-entrant release did not start");
    testInputTick = GetTickCount();
    T::display(c, 1);
    T::queueNoMatch(c);
    events.onFieldString = [&](LPCWSTR) { c->UnAdvise(); };
    T::pump(c);
    check(hostLaunches == launches && !T::hasWindow(c), "follow-up scan ran after re-entrant UnAdvise");
    c->Release();

    // Re-entrant replacement: the nested launch wins and only one host starts.
    c = beginTile(events, 0);
    c->SetSelected(&autoLogon);
    launches = hostLaunches;
    std::thread(sendDisplay, displayCallback, 1).join();
    testInputTick = GetTickCount();
    displayInitial = 1;
    events.onFieldString = [&](LPCWSTR) {
        c->UnAdvise();
        c->Advise(&events);
        c->SetSelected(&autoLogon);
    };
    T::tick(c);
    check(hostLaunches == launches + 1, "obsolete launch continued after the tile was re-advised");
    endTile(c);

    // Ordinary final release: window teardown must not resurrect the object.
    c = beginTile(events, 1);
    c->Release();
    check(liveObjects == liveBefore && displayRegistrations == 0, "final release without UnAdvise was unbalanced");
    std::cout << "PASS LogonUI may release or replace a tile from inside its own callbacks\n";
}

static void testDisplayPower() {
    using T = CredentialTestAccess;
    TestEvents events;
    BOOL autoLogon = FALSE;
    auto begin = [&](DWORD initial) { return beginTile(events, initial); };
    auto touch = [] { testInputTick = GetTickCount(); };
    auto end = endTile;
    int launches;

    // A (and D): lit lock screen scans at once, times out, then hours of darkness.
    auto c = begin(1);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "lit lock screen did not scan immediately");
    T::finishNoMatch(c);
    for (int night = 0; night < 2; ++night) {
        T::display(c, 0);
        testUptimeMs += 25ULL * 3600 * 1000; testAwakeMs += 25ULL * 3600 * 1000; // S0: both clocks run.
        T::tick(c);
        check(hostLaunches == launches, "camera opened while the display was off");
        touch();
        T::display(c, 1);
        check(T::scanStarted(c, launches), "waking the display did not restart face sign-in");
        T::display(c, 1); T::display(c, 2); T::tick(c); // Repeated or dimmed reports are not wakes.
        check(hostLaunches == launches && T::scanning(c), "lit display disturbed the running scan");
        T::finishNoMatch(c);
        T::tick(c);
        check(hostLaunches == launches, "timed-out scan looped on a lit display");
    }
    // An off/on pair that the busy UI thread sees only as "on" is still a wake.
    std::thread([] { sendDisplay(displayCallback, 0); sendDisplay(displayCallback, 1); }).join();
    T::pump(c);
    check(T::scanStarted(c, launches), "coalesced display wake was lost");
    end(c);
    std::cout << "PASS display wake after a long S0 display-off restarts a timed-out scan\n";

    // B: locked in the dark.
    c = begin(0);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    T::tick(c);
    check(hostLaunches == launches && !T::scanning(c), "dark lock screen wasted a scan");
    touch();
    T::display(c, 1);
    check(T::scanStarted(c, launches), "deferred scan did not start on display wake");
    end(c);
    c = begin(NO_INITIAL_STATE); // The first notification arrives after selection.
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "unknown display state withheld the scan");
    T::display(c, 0);
    check(!T::scanning(c), "late display-off report did not release the camera");
    touch();
    T::display(c, 1);
    check(T::scanStarted(c, launches), "scan released in the dark did not restart");
    end(c);
    c = begin(0);
    launches = hostLaunches;
    T::enableRetry(c);
    c->SetSelected(&autoLogon);
    c->CommandLinkClicked(SFI_LAUNCHWINDOW_LINK);
    check(T::scanStarted(c, launches), "manual retry was refused");
    T::tick(c);
    check(T::scanning(c), "manual retry was cancelled by an old display report");
    end(c);
    std::cout << "PASS lock with the display already off waits for the wake; manual retry always works\n";

    // Fail-safe: no subscription, or an "off" report contradicted by input.
    displayRegisterError = ERROR_NOT_SUPPORTED;
    c = begin(0);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "failed display subscription blocked face sign-in");
    end(c);
    displayRegisterError = ERROR_SUCCESS;
    c = begin(0);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    touch();
    T::tick(c);
    check(hostLaunches == launches, "display-off was distrusted without waiting for the wake");
    T::ageInput(c);
    T::tick(c);
    check(T::scanStarted(c, launches), "stale display-off report blocked face sign-in");
    T::finishNoMatch(c);
    T::tick(c); T::ageInput(c); T::tick(c);
    check(hostLaunches == launches, "distrusted display-off repeated scans");
    T::display(c, 1);
    check(T::scanStarted(c, launches), "real wake after a distrusted report was ignored");
    end(c);
    std::cout << "PASS unknown, unavailable or stale display state never blocks face sign-in\n";

    // C: brief wakes with nobody there.
    c = begin(0);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    for (int i = 0; i < 20; ++i) { T::display(c, 1); T::tick(c); T::display(c, 0); T::ageWake(c); T::tick(c); }
    check(hostLaunches == launches, "brief unattended wakes cycled the camera");
    T::display(c, 1);
    touch(); // The person moves the mouse just after an unattended wake.
    T::tick(c);
    check(T::scanStarted(c, launches), "input during an unattended wake did not start the scan");
    T::displayOffStopsRunningHost(c);
    testInputTick = GetTickCount() - 60000;
    T::display(c, 1);
    check(hostLaunches == launches, "unattended wake skipped its settling time");
    T::ageWake(c);
    T::tick(c);
    check(T::scanStarted(c, launches), "lasting wake without input never scanned");
    end(c);
    std::cout << "PASS brief spurious wakes do not cycle the camera; display-off releases it promptly\n";

    // E: sleep/resume keeps its own restart, exactly once, whatever the display does.
    for (bool displayFirst : {false, true}) {
        c = begin(1);
        launches = hostLaunches;
        c->SetSelected(&autoLogon);
        check(T::scanStarted(c, launches), "scan before sleep did not start");
        T::display(c, 0);
        testUptimeMs += 8ULL * 3600 * 1000;
        touch();
        if (displayFirst) T::display(c, 1); else T::tick(c);
        check(T::scanStarted(c, launches), "resume with a display change did not start exactly one scan");
        if (!displayFirst) T::display(c, 1); else T::tick(c);
        check(hostLaunches == launches && T::scanning(c), "display wake after resume restarted the scan");
        end(c);
    }
    std::cout << "PASS sleep resume and display wake together start one scan in either order\n";

    // F: another tile, a match, a submission, or teardown.
    c = begin(1);
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "scan before deselection did not start");
    c->SetDeselected();
    T::display(c, 0); touch(); T::display(c, 1); T::tick(c);
    check(hostLaunches == launches && !T::scanning(c), "display wake scanned for a deselected tile");
    T::display(c, 0);
    c->SetSelected(&autoLogon);
    check(hostLaunches == launches, "dark reselection opened the camera");
    c->SetStringValue(SFI_PASSWORD, L"12");
    touch();
    T::display(c, 1);
    check(T::scanStarted(c, launches) && wcscmp(T::pin(c), L"12") == 0, "display wake lost a partly typed PIN");
    for (bool submitting : {false, true}) {
        T::finishNoMatch(c);
        if (submitting) T::submit(c); else T::match(c);
        T::display(c, 0); touch(); T::display(c, 1); T::tick(c);
        check(hostLaunches == launches && T::pending(c), "display change disturbed a sign-in in progress");
        c->SetDeselected();
        c->SetSelected(&autoLogon);
        check(T::scanStarted(c, launches), "reselection did not scan");
    }
    T::finishNoMatch(c);
    const auto orphan = displayCallback;
    c->UnAdvise();
    check(displayRegistrations == 0, "UnAdvise leaked the display subscription");
    sendDisplay(orphan, 0); sendDisplay(orphan, 1);
    check(SUCCEEDED(c->Advise(&events)), "advise after orphaned callback failed");
    sendDisplay(orphan, 0); // A previous subscription must not speak for this one.
    launches = hostLaunches;
    c->SetSelected(&autoLogon);
    check(T::scanStarted(c, launches), "orphaned callback changed the new subscription");
    T::display(c, 0); // Leave the wake message queued across teardown.
    touch();
    sendDisplay(displayCallback, 1);
    auto provider = T::attachProvider(c);
    provider->Release();
    check(displayRegistrations == 0, "provider teardown leaked the display subscription");
    c->Release();
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
    check(hostLaunches == launches, "queued wake ran after teardown");
    std::cout << "PASS display changes never touch deselected, matched, submitting or released tiles\n";

    testScanFollowUps();
    testReentrantTeardown();

    // Callbacks racing with teardown, then the real Windows API.
    std::atomic<bool> stop{false};
    c = begin(1);
    const auto first = reinterpret_cast<ULONG_PTR>(displayCallback.Context);
    const auto callback = displayCallback.Callback;
    std::thread storm([&] {
        for (DWORD i = 0; !stop; ++i)
            sendDisplay({callback, reinterpret_cast<PVOID>(first + i % 400)}, (i / 400) & 1);
    });
    for (int i = 0; i < 300; ++i) {
        c->UnAdvise();
        check(SUCCEEDED(c->Advise(&events)), "advise during callbacks failed");
        // Bounded: the storm can post faster than this thread drains its queue.
        for (int n = 0; n < 20 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++n) DispatchMessageW(&message);
    }
    stop = true;
    storm.join();
    end(c);
    check(displayRegistrations == 0, "callback race leaked a subscription");
    useRealDisplayApi = true;
    DWORD before = 0, after = 0;
    for (int i = 0; i < 220; ++i) {
        if (i == 20) GetProcessHandleCount(GetCurrentProcess(), &before);
        hfl_display::DisplayWatch watch;
        HWND window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        check(watch.Start(window, WM_DISPLAY_CHANGED) == ERROR_SUCCESS, "Windows rejected the display subscription");
        if (i == 0) {
            for (int wait = 0; wait < 200 && watch.Read().state == hfl_display::State::Unknown; ++wait) Sleep(10);
            check(watch.Read().state != hfl_display::State::Unknown, "Windows did not report the current display state");
        }
        watch.Stop();
        DestroyWindow(window);
    }
    GetProcessHandleCount(GetCurrentProcess(), &after);
    useRealDisplayApi = false;
    check(after <= before + 5, "display subscriptions leak handles");
    displayInitial = 1;
    std::cout << "PASS callbacks racing with teardown are safe; real subscription reports state without leaks\n";
}

static HRESULT serialize(CSampleCredential* c, bool expectFinished) {
    CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE response;
    CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION buffer;
    PWSTR text = nullptr;
    CREDENTIAL_PROVIDER_STATUS_ICON icon;
    auto hr = c->GetSerialization(&response, &buffer, &text, &icon);
    if (expectFinished) {
        check(SUCCEEDED(hr) && response == CPGSR_RETURN_CREDENTIAL_FINISHED && buffer.rgbSerialization,
            "credentials were not serialized");
    } else check(response == CPGSR_NO_CREDENTIAL_NOT_FINISHED && !buffer.rgbSerialization, "unexpected credentials");
    if (buffer.rgbSerialization) { SecureZeroMemory(buffer.rgbSerialization, buffer.cbSerialization); CoTaskMemFree(buffer.rgbSerialization); }
    CoTaskMemFree(text);
    return hr;
}

int wmain(int argc, wchar_t* argv[]) {
    if (argc == 3 && wcscmp(argv[1], L"--pipe-client") == 0) {
        HANDLE pipe = CreateFileW(argv[2], GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) return 1;
        struct Header { uint32_t magic; uint16_t version; uint16_t type; uint32_t size; uint64_t hi; uint64_t lo; };
        Header header = {0x4F4C4648, 1, 4, 0, 11, 22};
        DWORD written = 0;
        BOOL ok = WriteFile(pipe, &header, sizeof(header), &written, nullptr);
        CloseHandle(pipe);
        return ok && written == sizeof(header) ? 0 : 1;
    }
    if (argc == 2 && wcscmp(argv[1], L"--idle-host") == 0) { Sleep(30000); return 0; }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    try {
        testAwakeMs = testUptimeMs = 1000;
        hfl_timing::ScanTimeout scanBudget(15000);
        testUptimeMs += 17ULL * 60 * 60 * 1000;
        check(!scanBudget.Expired(), "sleep consumed the recognition budget before camera use");
        testAwakeMs += 14999;
        check(!scanBudget.Expired(), "scan ended before its awake-time budget");
        ++testAwakeMs;
        check(scanBudget.Expired(), "awake recognition time is no longer bounded");
        std::cout << "PASS recognition timeout excludes 17-hour sleep and still bounds awake scans\n";

        auto resumed = CredentialTestAccess::create();
        TestEvents powerEvents;
        check(SUCCEEDED(resumed->Advise(&powerEvents)), "resume timer advise failed");
        BOOL resumeAutoLogon = FALSE;
        resumed->SetSelected(&resumeAutoLogon);
        HWND powerWindow = CredentialTestAccess::powerWindow(resumed);
        CredentialTestAccess::fakeActiveScan(resumed);
        CredentialTestAccess::queueOldMatch(resumed);
        CredentialTestAccess::match(resumed);
        int resumeLaunches = hostLaunches;
        // No power messages are sent: the lock desktop did not deliver them.
        testUptimeMs += 90000;
        CredentialTestAccess::pump(resumed);
        check(hostLaunches == resumeLaunches + 1, "resume did not start exactly one fresh host");
        check(!CredentialTestAccess::pending(resumed), "pre-sleep queued face match was accepted after resume");
        CredentialTestAccess::fakeActiveScan(resumed);
        resumeLaunches = hostLaunches;
        testAwakeMs += 5000; testUptimeMs += 5000;
        SendMessageW(powerWindow, WM_TIMER, RESUME_TIMER, 0);
        CredentialTestAccess::pump(resumed);
        check(hostLaunches == resumeLaunches && CredentialTestAccess::scanning(resumed),
            "CPU delay was incorrectly detected as sleep");
        // Simulate the camera reaching a terminal no-match result later.
        CredentialTestAccess::finishNoMatch(resumed);
        // A failed or timed-out tile must restart on the next actual sleep.
        resumeLaunches = hostLaunches;
        testUptimeMs += 30000;
        SendMessageW(powerWindow, WM_TIMER, RESUME_TIMER, 0);
        CredentialTestAccess::pump(resumed);
        check(hostLaunches == resumeLaunches + 1, "resume did not recover an already failed scan");
        testUptimeMs += 30000;
        SendMessageW(powerWindow, WM_TIMER, RESUME_TIMER, 0);
        resumed->SetDeselected();
        resumeLaunches = hostLaunches;
        CredentialTestAccess::pump(resumed);
        check(hostLaunches == resumeLaunches, "resume restarted a deselected tile");
        testUptimeMs += 30000;
        SendMessageW(powerWindow, WM_TIMER, RESUME_TIMER, 0);
        CredentialTestAccess::pump(resumed);
        check(hostLaunches == resumeLaunches, "inactive tile opened a camera on resume");
        resumed->SetSelected(&resumeAutoLogon);
        CredentialTestAccess::match(resumed);
        testUptimeMs += 30000;
        resumeLaunches = hostLaunches;
        check(serialize(resumed, false) == S_OK, "serialization before timer did not defer stale credentials");
        CredentialTestAccess::pump(resumed);
        check(hostLaunches == resumeLaunches + 1 && !CredentialTestAccess::pending(resumed),
            "serialization cancelled the fresh scan or retained stale proof");
        resumed->UnAdvise();
        check(SUCCEEDED(resumed->Advise(&powerEvents)), "re-advise after resume failed");
        powerWindow = CredentialTestAccess::powerWindow(resumed);
        resumed->UnAdvise();
        check(SUCCEEDED(resumed->Advise(&powerEvents)), "replaced subscription advise failed");
        resumeLaunches = hostLaunches;
        resumed->SetSelected(&resumeAutoLogon);
        check(hostLaunches == resumeLaunches + 1, "lost resume notification left replacement tile suspended");
        resumed->UnAdvise();
        resumed->Release();
        std::cout << "PASS resume clock without power messages restarts scans and rejects stale face results\n";

        resumed = CredentialTestAccess::create();
        check(SUCCEEDED(resumed->Advise(&powerEvents)), "initial callback failed");
        CredentialTestAccess::queuedMatch(resumed);
        resumed->UnAdvise();
        testUptimeMs += 30000;
        check(SUCCEEDED(resumed->Advise(&powerEvents)), "callback refresh failed");
        check(!CredentialTestAccess::pending(resumed), "callback refresh forgot sleep and retained face proof");
        resumed->SetSelected(&resumeAutoLogon);
        check(!resumeAutoLogon, "refreshed callback auto logged on with pre-sleep proof");
        resumed->UnAdvise();
        resumed->Release();
        std::cout << "PASS sleep detection survives callback refresh without extending face proof\n";

        testDisplayPower();

        for (auto input : { L"1", L"wrong-pin", L"1234", L"" }) {
            auto c = CredentialTestAccess::create();
            c->SetStringValue(SFI_PASSWORD, input);
            CredentialTestAccess::queuedMatch(c);
            const int before = pinChecks;
            serialize(c, true);
            check(pinChecks == before, "PIN overrode a face match");
            c->Release();
        }
        std::cout << "PASS face match with partial, invalid, valid and empty PIN\n";
        auto refreshed = CredentialTestAccess::create();
        auto provider = CredentialTestAccess::attachProvider(refreshed);
        refreshed->SetStringValue(SFI_PASSWORD, L"1");
        CredentialTestAccess::queuedMatch(refreshed);
        check(CredentialTestAccess::autoLogon(provider), "face match did not request auto logon");
        refreshed->UnAdvise(); // LogonUI replaces callbacks during asynchronous re-enumeration.
        check(CredentialTestAccess::autoLogon(provider) && CredentialTestAccess::pending(refreshed),
            "callback replacement consumed auto logon proof");
        BOOL refreshedAutoLogon = FALSE;
        const int launchesBeforeRefresh = hostLaunches;
        refreshed->SetSelected(&refreshedAutoLogon);
        check(refreshedAutoLogon && hostLaunches == launchesBeforeRefresh,
            "refreshed tile restarted camera instead of submitting its face proof");
        serialize(refreshed, true);
        refreshed->UnAdvise();
        check(CredentialTestAccess::pending(refreshed), "callback replacement cancelled in-flight submission");
        check(serialize(refreshed, false) == S_OK, "callback replacement permitted duplicate submission");
        provider->Release();
        check(!CredentialTestAccess::pending(refreshed), "provider teardown retained an orphaned proof");
        refreshed->Release();
        std::cout << "PASS auto logon and submission survive callback replacement; teardown cancels proof\n";
        refreshed = CredentialTestAccess::create();
        CredentialTestAccess::match(refreshed);
        refreshed->UnAdvise();
        CredentialTestAccess::expireMatch(refreshed);
        refreshedAutoLogon = TRUE;
        refreshed->SetSelected(&refreshedAutoLogon);
        check(!refreshedAutoLogon && !CredentialTestAccess::pending(refreshed), "expired proof auto logged on");
        refreshed->Release();
        refreshed = CredentialTestAccess::create();
        CredentialTestAccess::match(refreshed);
        CredentialTestAccess::expireMatch(refreshed);
        check(serialize(refreshed, false) == E_ACCESSDENIED, "serialization accepted expired proof");
        refreshed->Release();
        std::cout << "PASS old face proof expires before selection or serialization\n";
        auto msa = CredentialTestAccess::create();
        CredentialTestAccess::nonLocal(msa);
        msa->SetStringValue(SFI_PASSWORD, L"1");
        CredentialTestAccess::match(msa);
        serialize(msa, true);
        BOOL autoLogon = FALSE;
        int launchesBefore = hostLaunches;
        msa->SetSelected(&autoLogon);
        check(hostLaunches == launchesBefore, "tile reselection launched another host during submission");
        check(serialize(msa, false) == S_OK && CredentialTestAccess::pending(msa), "duplicate submission changed in-flight state");
        msa->Release();
        std::cout << "PASS Microsoft account packaging and reselection during submission\n";
        g_nPinAttempts = 5; g_lockoutExpiration = GetTickCount64() + 30000;
        auto c = CredentialTestAccess::create();
        c->SetStringValue(SFI_PASSWORD, L"wrong");
        CredentialTestAccess::match(c);
        serialize(c, true);
        check(g_nPinAttempts == 5, "face path changed PIN lockout");
        c->Release();
        c = CredentialTestAccess::create();
        c->SetStringValue(SFI_PASSWORD, L"1234");
        check(serialize(c, false) == E_ACCESSDENIED, "PIN bypassed lockout");
        c->Release();
        std::cout << "PASS PIN lockout remains enforced; face match remains independent\n";
        g_nPinAttempts = 0; g_lockoutExpiration = 0;
        c = CredentialTestAccess::create();
        decryptFails = true;
        CredentialTestAccess::match(c);
        check(serialize(c, false) == E_FAIL && !CredentialTestAccess::pending(c), "decryption failure retained authentication state");
        decryptFails = false;
        c->SetStringValue(SFI_PASSWORD, L"1234");
        serialize(c, true);
        PWSTR text = nullptr; CREDENTIAL_PROVIDER_STATUS_ICON icon;
        c->ReportResult(STATUS_LOGON_FAILURE, STATUS_SUCCESS, &text, &icon);
        CoTaskMemFree(text);
        check(!CredentialTestAccess::pending(c), "Windows logon rejection retained state");
        c->Release();
        std::cout << "PASS serialization failure and Windows rejection recover\n";
        c = CredentialTestAccess::create();
        CredentialTestAccess::staleMessage(c);
        CredentialTestAccess::match(c);
        c->SetDeselected();
        check(!CredentialTestAccess::pending(c), "deselection retained match");
        c->Release();
        std::cout << "PASS cancelled session cannot deliver a queued face match\n";
        for (bool connected : {false, true}) {
            c = CredentialTestAccess::create();
            CredentialTestAccess::cancelPendingRead(c, connected);
            c->Release();
        }
        std::cout << "PASS cancellation during pipe connection and read\n";
        for (int i = 0; i < 10; ++i) {
            c = CredentialTestAccess::create();
            CredentialTestAccess::childExit(c);
            c->Release();
        }
        std::cout << "PASS final match survives immediate child exit (10 iterations)\n";
        TestEvents events;
        c = CredentialTestAccess::create();
        CredentialTestAccess::adviseDuringScan(c, &events);
        c->Release();
        std::cout << "PASS Advise during an active scan keeps the camera session and its result\n";
        {
            using namespace hfl_camera;
            Preference pref; // first run: MSMF by default
            pref = NextPreference(pref, true, Backend::DSHOW); // camera busy once
            check(pref.backend == Backend::MSMF && pref.streak == 1, "one fallback demoted MSMF");
            pref = NextPreference(pref, true, Backend::MSMF);
            check(pref.backend == Backend::MSMF && pref.streak == 0, "MSMF success did not reset fallbacks");
            pref = NextPreference(NextPreference(pref, true, Backend::DSHOW), true, Backend::DSHOW);
            check(pref.backend == Backend::DSHOW && pref.streak == 0, "repeated MSMF failure did not prefer DSHOW");
            for (int i = 1; i < kDshowSessionsBeforeRetry; ++i) pref = NextPreference(pref, true, Backend::DSHOW);
            check(pref.backend == Backend::DSHOW, "DSHOW preference expired early");
            pref = NextPreference(pref, true, Backend::DSHOW);
            check(pref.backend == Backend::MSMF, "MSMF was never retried");
            check(NextPreference(pref, true, Backend::DSHOW).backend == Backend::DSHOW,
                "MSMF retry on a DSHOW-only device was not demoted after one slow session");
            pref = Preference{};
            check(NextPreference(pref, false, Backend::DSHOW).backend == Backend::DSHOW,
                "unmappable camera must use DSHOW");
        }
        std::cout << "PASS camera backend preference survives transient contention\n";
        for (auto bytes : {std::string("ascii\n"), std::string("\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xF0\x9F\x94\x91\r\n")}) {
            std::istringstream stream(bytes); std::wstring value;
            check(ReadUtf8CredentialLine(stream, value) && !value.empty(), "UTF-8 input rejected");
            if (bytes[0] != 'a') check(value == L"テスト🔑", "UTF-8 password changed");
        }
        std::istringstream invalid(std::string("\xff\n")); std::wstring value;
        check(!ReadUtf8CredentialLine(invalid, value), "invalid UTF-8 accepted");
        std::istringstream nul(std::string("abc\0def\n", 8));
        check(!ReadUtf8CredentialLine(nul, value), "embedded NUL accepted");
        std::cout << "PASS UTF-8 credential input and invalid input rejection\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n'; return 1;
    }
    CoUninitialize();
    return 0;
}
