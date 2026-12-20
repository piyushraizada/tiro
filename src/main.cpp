// Tiro - Windows dictation app. Layer 1: tray shell, state machine, menu, dialogs.
// Spec: requirements_and_bdd.md (version 1.5.0).

#include <windows.h>
#include <windowsx.h>          // GET_X_LPARAM / GET_Y_LPARAM for the overlay hit tests
#include <shellapi.h>
#include <commctrl.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <functiondiscoverykeys_devpkey.h>
#include <shlobj.h>            // startup-folder shortcut (per-user, no scripts, no registry Run key)
#include <shobjidl.h>          // IShellLinkW
#include <objbase.h>           // CoInitializeEx for the shortcut writer
#include <uiautomation.h>      // UI Text Pattern: instant span selection for the polish rewrite
#include <richedit.h>          // CHARRANGE, EM_EXGETSEL/EM_EXSETSEL for the same

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cwctype>
#include <string>
#include <vector>
#include <cstdio>

#include "resource.h"
#include "punctuation.h"


#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "uiautomationcore.lib")

static const wchar_t* kAppName    = L"Tiro";
static const wchar_t* kAppVersion = L"1.5.0";
// A build's true identity is the commit it was compiled from. build_release.bat stamps it
// into src/gitver.h (generated, ignored) before every build; dirty trees get a -dirty tail.
// Rebuilding from the same commit always yields the same string - which a build counter never could.
#if __has_include("gitver.h")
#include "gitver.h"
#else
#define TIRO_GIT_HASH L"unknown"
#endif
static const wchar_t* kWndClass   = L"TiroMessageWindow";
static const wchar_t* kRegKey     = L"Software\\Tiro";

// Support/diagnostic switches: --about and --hotkey open a dialog directly.
#define WM_APP_TEST_ABOUT  (WM_APP + 3)
#define WM_APP_TEST_HOTKEY (WM_APP + 4)
#define WM_APP_TEST_NOTIFY (WM_APP + 7)
#define WM_APP_TEST_STARTUP (WM_APP + 14)   // --startup-toggle: run StartupToggle() directly
#define WM_APP_TEST_RESTART (WM_APP + 15)   // --restart: exercise the restart handoff
#define WM_APP_SUITE_STOP   (WM_APP + 18)   // app suite: stop dictation as a user would
#define WM_APP_SUITE_CHECK  (WM_APP + 19)   // app suite: read the target back and judge it
#define IDT_SUITE_CHECK     7              // app suite: judge 3 s after the stop (4 = IDT_EYE)

enum State { kLoading = 0, kOff = 1, kOn = 2 };

// Set once from the command line. A diagnostic COMMAND (--about, --notify, ...)
// must end the process when its job is done, or it lingers as a second tray
// icon; a bare --debug run is allowed to stay as a diagnostic instance.
static bool g_debug = false;

struct Device { std::wstring id, name; };
struct Model  { std::wstring folder, name; };

struct App {
    HINSTANCE hInst = nullptr;
    HWND      hwnd  = nullptr;
    HICON     icon[3] = { nullptr, nullptr, nullptr };
    int       state = kLoading;
    bool      trayAdded = false;
    UINT      wmTaskbarCreated = 0;
    UINT      hkMods = MOD_CONTROL | MOD_ALT;
    UINT      hkVk   = VK_SPACE;
    std::wstring deviceId;    // empty = follow system default
    std::wstring modelFolder; // empty = first valid model
    HWND      target  = nullptr;   // pinned when dictation turns on
    bool      targetFocused = false;   // has the pinned window had focus at least once?
    ULONGLONG onAt = 0;                // when dictation turned on
    ULONGLONG autoStopAt = 0;          // when the guard last stopped dictation
    HWND      lastApp = nullptr;   // last non-shell foreground window
    int pcores = 0, allcores = 0;
    std::vector<Device> devices;
    std::vector<Model>  models;
};
static App g;

// ---------------------------------------------------------------- paths / log

static std::wstring ExeDir()
{
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path);
    size_t pos = s.find_last_of(L'\\');
    return (pos == std::wstring::npos) ? s : s.substr(0, pos);
}

// True when the command line carries `name` as a whole argument. Used for --debug, which
// gates every diagnostic switch (see the Diagnostics section of README.txt).
static bool HasSwitch(const wchar_t* name)
{
    int n = 0;
    LPWSTR* a = CommandLineToArgvW(GetCommandLineW(), &n);
    bool found = false;
    for (int i = 1; a && i < n; ++i)
        if (!_wcsicmp(a[i], name)) { found = true; break; }
    if (a) LocalFree(a);
    return found;
}

static std::wstring LocalAppDir()
{
    wchar_t buf[MAX_PATH]{};
    GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::wstring base(buf);
    std::wstring dir = base + L"\\Tiro";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

static std::wstring LogPath() { return LocalAppDir() + L"\\app.log"; }

// The log is diagnostic, not an archive: keep the file small enough to read and
// mail. Rotated once at startup, so a session is never split mid-run.
static void RotateLogIfLarge()
{
    std::wstring path = LogPath();
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return;
    ULARGE_INTEGER sz{};
    sz.LowPart = fa.nFileSizeLow;
    sz.HighPart = fa.nFileSizeHigh;
    if (sz.QuadPart < 2u * 1024u * 1024u) return;   // 2 MB
    std::wstring old = path + L".old";
    MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// A log line is bounded on purpose. The only unbounded callers are the LogText
// diagnostics (a whole session's words, a whole rewrite), and swprintf_s aborts the
// process when a formatted line does not fit - the CRT invalid-parameter handler runs,
// not a truncation. A long dictation must never be able to kill the app it is being
// logged from, so the message is cut here instead.
static const size_t kLogMaxMsg = 1100;

static void Log(const wchar_t* level, const std::wstring& msg)
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t head[80];
    swprintf_s(head, L"%04d-%02d-%02d %02d:%02d:%02d [%s] ",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, level);
    std::wstring line = head;
    if (msg.size() > kLogMaxMsg) {
        line.append(msg, 0, kLogMaxMsg);
        line += L"... [truncated]";
    } else {
        line += msg;
    }
    line += L'\n';
    FILE* f = nullptr;
    if (_wfopen_s(&f, LogPath().c_str(), L"a, ccs=UTF-8") == 0 && f) {
        fputws(line.c_str(), f);
        fclose(f);
    }
}

// ---------------------------------------------------------------- registry

static std::wstring RegGetStr(const wchar_t* name)
{
    HKEY k{};
    std::wstring out;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        wchar_t buf[512]{};
        DWORD cb = sizeof(buf) - sizeof(wchar_t), type = 0;
        if (RegQueryValueExW(k, name, nullptr, &type, (LPBYTE)buf, &cb) == ERROR_SUCCESS && type == REG_SZ)
            out = buf;
        RegCloseKey(k);
    }
    return out;
}

static void RegSetStr(const wchar_t* name, const std::wstring& v)
{
    HKEY k{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
}

static DWORD RegGetDword(const wchar_t* name, DWORD def)
{
    HKEY k{};
    DWORD out = def, cb = sizeof(DWORD), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegQueryValueExW(k, name, nullptr, &type, (LPBYTE)&out, &cb);
        RegCloseKey(k);
    }
    return out;
}

// Diagnosed-log switch, off by default: with HKCU\Software\Tiro\LogText = 1 the log
// carries the dictated words (inject/utterance lines), which is how a session is
// debugged against its capture WAV. Default off so app.log never contains speech -
// that is the promise README.txt and SECURITY.md make. Read once per process.
static bool LogTextEnabled()
{
    static const bool on = RegGetDword(L"LogText", 0) != 0;
    return on;
}

static void RegSetDword(const wchar_t* name, DWORD v)
{
    HKEY k{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
        RegCloseKey(k);
    }
}

// ---------------------------------------------------------------- cpu topology

// P-cores are the cores with the highest EfficiencyClass; all-zero means a homogeneous CPU,
// in which case every physical core is used (spec 3).
static void DetectCores()
{
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (!len) return;
    std::vector<BYTE> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
            (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf.data(), &len)) return;

    std::vector<BYTE> classes;
    DWORD off = 0;
    while (off < len) {
        auto* e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) classes.push_back(e->Processor.EfficiencyClass);
        if (!e->Size) break;
        off += e->Size;
    }
    g.allcores = (int)classes.size();
    if (classes.empty()) { g.pcores = 0; return; }
    BYTE top = *std::max_element(classes.begin(), classes.end());
    g.pcores = (int)std::count(classes.begin(), classes.end(), top);
}

// Windows 11 parks the threads of a tray-started process on the E-core group, where this model
// decodes several times slower - the same failure was measured and fixed on the sidecar STT
// server, so it is fixed the same way: restrict the process to the logical processors of the
// highest EfficiencyClass before the recogniser spawns its threads. Returns a line for the log;
// the caller logs it, because logging is not available this early.
static std::wstring PinToPcores()
{
    if (RegGetDword(L"PinCores", 1) == 0) return L"core pinning disabled by registry";
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (!len) return L"core pinning: no processor information";
    std::vector<BYTE> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
            (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf.data(), &len))
        return L"core pinning: query failed";

    BYTE top = 0; bool hybrid = false, multiGroup = false, zeroMask = false; int picked = 0;
    KAFFINITY mask = 0;
    DWORD off = 0;
    while (off < len) {
        auto* e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) {
            BYTE eff = e->Processor.EfficiencyClass;
            if (eff > top) top = eff;
            if (e->Processor.GroupMask[0].Group != 0) multiGroup = true;
        }
        if (!e->Size) break;
        off += e->Size;
    }
    if (multiGroup) return L"core pinning: skipped (multiple processor groups)";
    off = 0;
    while (off < len) {
        auto* e = (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) {
            BYTE eff = e->Processor.EfficiencyClass;
            if (eff != top) hybrid = true;
            if (eff == top) {
                KAFFINITY m = e->Processor.GroupMask[0].Mask;
                if (!m) zeroMask = true;
                mask |= m; picked++;
            }
        }
        if (!e->Size) break;
        off += e->Size;
    }
    if (!mask || zeroMask) return L"core pinning: implausible masks, left alone";
    if (!hybrid) return L"core pinning: not a hybrid CPU, left alone";
    if (!SetProcessAffinityMask(GetCurrentProcess(), mask)) return L"core pinning: SetProcessAffinityMask failed";
    wchar_t hx[24]; swprintf_s(hx, L"0x%llX", (unsigned long long)mask);
    return L"core pinning: " + std::to_wstring(picked) + L" P-core logicals (" + hx + L")";
}

// ---------------------------------------------------------------- enumeration

static std::vector<Device> EnumDevices()
{
    std::vector<Device> out;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&en)))) return out;
    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col))) {
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            IMMDevice* d = nullptr;
            if (FAILED(col->Item(i, &d))) continue;
            LPWSTR id = nullptr;
            d->GetId(&id);
            std::wstring name = L"(unnamed)";
            IPropertyStore* ps = nullptr;
            if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR)
                    name = pv.pwszVal;
                PropVariantClear(&pv);
                ps->Release();
            }
            out.push_back({ id ? std::wstring(id) : std::wstring(), name });
            if (id) CoTaskMemFree(id);
            d->Release();
        }
        col->Release();
    }
    en->Release();
    return out;
}

// Minimal manifest read: pull the value of the "name" field out of model.json.
// (Defined below the string helpers; declared here because enumeration needs it.)
static std::string ManifestField(const std::wstring& path, const char* key);
static std::wstring Utf8ToWide(const std::string& s);

static std::vector<Model> EnumModels()
{
    std::vector<Model> out;
    std::wstring pattern = ExeDir() + L"\\models\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring folder = fd.cFileName;
        std::wstring manifest = ExeDir() + L"\\models\\" + folder + L"\\model.json";
        if (GetFileAttributesW(manifest.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        std::wstring name = Utf8ToWide(ManifestField(manifest, "name"));
        out.push_back({ folder, name.empty() ? folder : name });
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// ---------------------------------------------------------------- notification window

struct Notify {
    HWND hwnd = nullptr;
    std::wstring text;
    bool visible = false;
};
static Notify g_notify;
static const wchar_t* kNotifyClass = L"TiroNotifyWindow";

static void HideEyeball();
static void ShowEyeball();
static void RestoreEyeballIfOn();     // defined with the eyeball: the message hide callback

static void HideNotification(bool restoreEye = true)
{
    if (!g_notify.hwnd || !g_notify.visible) return;
    KillTimer(g_notify.hwnd, 1);
    ShowWindow(g_notify.hwnd, SW_HIDE);
    g_notify.visible = false;
    if (restoreEye) RestoreEyeballIfOn();
}

static void PositionNotification()
{
    // Always the primary monitor: the tray lives there, so notifications belong there too.
    POINT origin{0, 0};
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;
    RECT rc{};
    GetWindowRect(g_notify.hwnd, &rc);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    SetWindowPos(g_notify.hwnd, HWND_TOPMOST,
                 mi.rcWork.right - w - 16, mi.rcWork.bottom - h - 16,
                 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
}

// The Windows app theme (Settings > Personalisation > Colours), not the classic system colours:
// a plain Win32 window is not dark-mode aware, so GetSysColor would paint white on a dark desktop.
static bool SystemUsesDarkTheme()
{
    HKEY k{};
    DWORD v = 1, cb = sizeof(v);
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0, KEY_READ, &k) == ERROR_SUCCESS) {
        RegQueryValueExW(k, L"AppsUseLightTheme", nullptr, nullptr, (LPBYTE)&v, &cb);
        RegCloseKey(k);
    }
    return v == 0;
}

static void PaintNotification(HWND hwnd)
{
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);

    bool dark = SystemUsesDarkTheme();
    HBRUSH bg = CreateSolidBrush(dark ? RGB(32, 32, 32) : GetSysColor(COLOR_WINDOW));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);

    HBRUSH frame = CreateSolidBrush(dark ? RGB(86, 86, 86) : GetSysColor(COLOR_WINDOWFRAME));
    FrameRect(dc, &rc, frame);
    DeleteObject(frame);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, dark ? RGB(240, 240, 240) : GetSysColor(COLOR_WINDOWTEXT));
    RECT tr = rc;
    InflateRect(&tr, -12, -12);
    DrawTextW(dc, g_notify.text.c_str(), -1, &tr,
              DT_LEFT | DT_WORDBREAK | DT_VCENTER | DT_NOPREFIX);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK NotifyProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT:
        PaintNotification(hwnd);
        return 0;
    case WM_TIMER:
        if (wp == 1) { HideNotification(); return 0; }
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void InitNotify()
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = NotifyProc;
    wc.hInstance = g.hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kNotifyClass;
    RegisterClassExW(&wc);
    g_notify.hwnd = CreateWindowExW(
        // WS_EX_TRANSPARENT: the popup is output-only, so mouse input belongs to
        // whatever is underneath it - it must never swallow a click.
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
        kNotifyClass, L"Tiro", WS_POPUP, 0, 0, 360, 80, nullptr, nullptr, g.hInst, nullptr);
}

// Theme-coloured message notification: opaque, no animation, auto-dismiss in 5 s.
static void Notify(const std::wstring& text)
{
    Log(L"INFO", L"notification: " + text);
    HideEyeball();               // a message replaces the status pop-up
    if (!g_notify.hwnd) return;
    g_notify.text = text;

    HDC dc = GetDC(g_notify.hwnd);
    RECT rc{0, 0, 360, 0};
    DrawTextW(dc, text.c_str(), -1, &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    ReleaseDC(g_notify.hwnd, dc);

    SetWindowPos(g_notify.hwnd, HWND_TOPMOST, 0, 0, rc.right + 28, rc.bottom + 28,
                 SWP_NOMOVE | SWP_NOACTIVATE);
    PositionNotification();
    InvalidateRect(g_notify.hwnd, nullptr, TRUE);
    ShowWindow(g_notify.hwnd, SW_SHOWNOACTIVATE);
    g_notify.visible = true;
    SetTimer(g_notify.hwnd, 1, 5000, nullptr);
    // No keyboard hook to let Escape dismiss this early: a global WH_KEYBOARD_LL is the
    // #1 behavioural signature of keyloggers, and enterprise EDR reacts to it. The popup
    // auto-dismisses after 5 s instead.
}

// ---------------------------------------------------------------- audio capture

struct Audio {
    IMMDeviceEnumerator* enumr = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* cap = nullptr;
    HANDLE evt = nullptr;
    HANDLE thread = nullptr;
    volatile LONG stop = 0;
    // Written by the capture thread, read by the UI timers that animate the eyeball.
    // eyeRms and meterRms max-hold high-passed voice-band RMS until each timer exchanges them for
    // zero, so a 10 ms syllable peak is never overwritten by a quieter sub-packet before the 33 ms
    // or 100 ms timer wakes up, and silent/stopped streams decay cleanly instead of sticking.
    std::atomic<double> peak{ 0.0 };
    std::atomic<double> rms{ 0.0 };
    std::atomic<double> eyeRms{ 0.0 };
    std::atomic<double> meterRms{ 0.0 };
    std::atomic<ULONGLONG> openTick{ 0 };
    std::atomic<ULONGLONG> lastPacketTick{ 0 };
    ULONGLONG frames = 0;
};
static Audio g_audio;

static void CloseCapture();
static void ResetEyeballMeter(bool full);
static void SetState(int s);
static void StopDictation(const wchar_t* why, bool userInitiated = false);
static void StartEngine();
static void StopEngine();
static bool EngineActive();   // engine thread alive? (g_engine is defined further down)
static void EnginePushSamples(const short* samples, UINT32 count);
static void MarkSessionBoundary();    // dictation-on: boundary without a reset (engine thread only)
static void RequestSessionBoundary(); // UI-side: ask the engine thread to mark it, bounded wait
static void DropPendingAudio();
static HWND PickTarget();
static void QueueInject(const std::wstring& text, bool sep = true);
static void ClearInjectQueue();
static void StartInjector();
static void InstallForegroundHook();
static bool TargetHasFocus();

// ---------------------------------------------------------------- polish (optional post-dictation rewrite)
//
// Off by default and opt-in from the tray (applies on the next start). When it is on, the
// session's raw text is rewritten once by the punctuation model when the user ends dictation,
// and the dictated span is replaced in one atomic paste. Forced stops (focus loss, device
// loss) end dictation with the text exactly as typed. Capture stays closed while it runs.

// RAII MTA membership for every background thread that touches WASAPI or UI Automation.
// CoIncrementMTAUsage in wWinMain keeps the process MTA alive across thread lifetimes, so
// COM proxies cached in the MTA never disconnect when an ephemeral worker exits.
struct ComMtaScope {
    HRESULT hr;
    ComMtaScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComMtaScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

static std::wstring g_sessionText;              // what Deliver actually handed the target
static std::mutex g_polishMu;
static std::condition_variable g_polishCv;
static bool g_delivering = false;               // a Deliver is inside SendUnicode right now
static std::atomic<ULONGLONG> g_lastDeliverDoneAt{ 0 };   // tick when Deliver last finished typing
static std::atomic<bool> g_polishCancel{ false };
static std::atomic<bool> g_polishLoading{ false };        // PolishInitThread still loading ONNX
static std::atomic<bool> g_polishActive{ false };         // PolishThread currently running
// App-suite run state (debug only): set while --live is feeding a WAV at an application.
static bool         g_suiteRun   = false;   // --live was started by the suite
static bool         g_suiteStop  = false;   // stop dictation after feeding, like a user
static std::wstring g_suiteExpect;          // what the recogniser should have said
static std::wstring g_suiteSent;            // what the session typed, kept when polish takes it
static std::wstring g_suiteResult;          // where to write the verdict line
static std::wstring g_suiteMode;            // "basic" or "polish", for the result line
static bool         g_suiteFocus = false;   // bring the target forward first
static std::atomic<bool> g_suitePolished{ false };  // did the polish pass actually apply?
static int          g_suiteWaitTicks = 0;   // extra poll ticks while drain/polish settles
// Which stage the last UIA rewrite reached, so a refusal names itself in the log instead of
// being guessed at later. Values: element, patterns, selection, splice, settle.
static const wchar_t* g_rewriteStage = L"none";
static HRESULT g_rewriteHr = S_OK;
enum PolishMode {
    kPolishOff    = 0,   // Built-in: speech model's own punctuation + closing period
    kPolishPatch  = 1,   // Auto-Correct After Dictating: stream live, surgical in-place patch at stop
    kPolishStream = 2    // Auto-Correct While Dictating: lookbehind pre-polish before typing forward
};
static bool g_polishEnabled = false;
static std::atomic<int> g_activePolishMode{ kPolishOff };     // latched per session at TurnOn / --live
static std::atomic<bool> g_polishInitStarted{ false };        // one-shot guard for PolishInitThread
static std::atomic<bool> g_sessionPolish{ false };   // this session relies on the punctuation model
static std::atomic<bool> g_probePending{ false };    // capability probe running in the background
static PolishMode ReadRegistryPolishMode();
static void EnsurePolishInit();
// Written by the engine thread when it queues a delta and cleared by the UI at turn-on and at
// stop, so it must be atomic: a torn read here used to be able to suppress the separating space
// between two utterances.
static std::atomic<bool> g_uttStarted{ false };   // anything typed since the session started
                                       // (reset at every TurnOn, not just engine start)
static wchar_t g_lastInjected = 0;     // last char queued for injection (see QueueInject)
static wchar_t g_docTail = 0;          // last char typed, surviving queue clears
static HWND g_prevSessionTarget = nullptr;   // window the last session typed into
enum BeforeKind { kBeforeUnknown = 0, kBeforeNone = 1, kBeforeChar = 2 };
struct BeforeCaret { BeforeKind kind = kBeforeUnknown; wchar_t ch = 0; };
static bool TargetSupportsPolish(HWND top);    // one-shot replace OR a guarded retype
static bool FocusedUiaTextSelectable(HWND target);   // defined with the rewrite paths
static BeforeCaret ReadBeforeCaret(HWND target);     // defined with the read-back helpers
static bool ClosingPeriodOwed(HWND target, wchar_t remembered);  // asks the page, not the queue
static void PrimeSessionSeparator(HWND target);
struct ModeProbeCtx { HWND target; unsigned long long gen; };
static DWORD WINAPI ModeProbeThread(LPVOID p); // decides it away from the microphone
static std::atomic<unsigned long long> g_sessionGen{ 0 };  // probe results belong to one session

// ---- Injection queue ---------------------------------------------------------
// The engine and polish threads produce, the injector thread consumes, the UI clears it at
// turn-on and at stop. Declared here because TurnOn touches g_lastInjected under the lock.
static std::deque<std::wstring> g_injectQ;
static std::mutex g_injectMu;
static std::condition_variable g_injectCv;
static bool g_injectStop = false;
static HANDLE g_injectThread = nullptr;

static const wchar_t* OpenErrorMessage(HRESULT hr)
{
    switch (hr) {
    case AUDCLNT_E_DEVICE_IN_USE:
        return L"Could not open the microphone - it may be in use by another application.";
    case AUDCLNT_E_SERVICE_NOT_RUNNING:
        return L"The Windows audio service is not running.";
    case AUDCLNT_E_ENDPOINT_CREATE_FAILED:
        return L"The microphone could not be opened.";
    case AUDCLNT_E_UNSUPPORTED_FORMAT:
        return L"The microphone does not support 16 kHz mono audio.";
    default:
        if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
            return L"No microphones available to transcribe.";
        return L"The microphone could not be opened.";
    }
}

static DWORD WINAPI CaptureThread(LPVOID)
{
    ComMtaScope com;
    // 1st-order ~150 Hz high-pass on the meter path ONLY (fc = 154 Hz at 16 kHz -> alpha = 0.9430).
    // Laptop codecs and room fans carry constant DC bias and 50/60/120 Hz mains/fan hum that the
    // ASR mel frontend ignores, yet broadband RMS lets that hum either blind the gate or keep the
    // eyeball awake during silence. EnginePushSamples still receives the untouched PCM samples.
    double hpPrevIn = 0.0;
    double hpPrevOut = 0.0;
    bool   hpPrimed = false;
    for (;;) {
        if (InterlockedCompareExchange(&g_audio.stop, 0, 0)) break;
        DWORD wr = WaitForSingleObject(g_audio.evt, 50);
        if (wr != WAIT_OBJECT_0 && wr != WAIT_TIMEOUT) break;
        if (InterlockedCompareExchange(&g_audio.stop, 0, 0)) break;

        UINT32 packet = 0;
        if (FAILED(g_audio.cap->GetNextPacketSize(&packet))) {
            PostMessageW(g.hwnd, WM_APP_DEVICE_LOST, 0, 0);
            break;
        }
        while (packet > 0) {
            BYTE* data = nullptr;
            UINT32 n = 0;
            DWORD flags = 0;
            HRESULT hr = g_audio.cap->GetBuffer(&data, &n, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                PostMessageW(g.hwnd, WM_APP_DEVICE_LOST, 0, 0);
                goto done;
            }
            if (FAILED(hr)) break;
            if (data && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                const short* s = (const short*)data;
                double p = 0.0, sum = 0.0;
                for (UINT32 i = 0; i < n; ++i) {
                    double v = (double)s[i] / 32768.0;
                    if (!hpPrimed) { hpPrevIn = v; hpPrimed = true; }
                    double hp = 0.9430 * (hpPrevOut + v - hpPrevIn);
                    hpPrevIn = v;
                    hpPrevOut = hp;
                    sum += hp * hp;
                    double av = v < 0 ? -v : v;
                    if (av > p) p = av;
                }
                if (p > g_audio.peak) g_audio.peak = p;
                if (n) {
                    double r = sqrt(sum / n);
                    g_audio.rms.store(r, std::memory_order_relaxed);
                    g_audio.lastPacketTick.store(GetTickCount64(), std::memory_order_relaxed);
                    double prevEye = g_audio.eyeRms.load(std::memory_order_relaxed);
                    while (r > prevEye &&
                           !g_audio.eyeRms.compare_exchange_weak(prevEye, r, std::memory_order_relaxed)) {}
                    double prevMeter = g_audio.meterRms.load(std::memory_order_relaxed);
                    while (r > prevMeter &&
                           !g_audio.meterRms.compare_exchange_weak(prevMeter, r, std::memory_order_relaxed)) {}
                }
                EnginePushSamples(s, n);
            } else if (n > 0) {
                hpPrevOut *= 0.5;
                g_audio.rms.store(0.0, std::memory_order_relaxed);
                g_audio.lastPacketTick.store(GetTickCount64(), std::memory_order_relaxed);
            }
            g_audio.frames += n;
            g_audio.cap->ReleaseBuffer(n);
            if (FAILED(g_audio.cap->GetNextPacketSize(&packet))) break;
        }
    }
done:
    return 0;
}

// 16 kHz mono 16-bit, converted in-box by the audio engine (AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM).
static HRESULT OpenCapture(const std::wstring& deviceId)
{
    CloseCapture();
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&g_audio.enumr));
    if (FAILED(hr)) return hr;

    hr = deviceId.empty()
       ? g_audio.enumr->GetDefaultAudioEndpoint(eCapture, eConsole, &g_audio.dev)
       : g_audio.enumr->GetDevice(deviceId.c_str(), &g_audio.dev);
    if (FAILED(hr)) return hr;

    hr = g_audio.dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               (void**)&g_audio.client);
    if (FAILED(hr)) return hr;

    WAVEFORMATEX fmt{};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 1;
    fmt.nSamplesPerSec = 16000;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = fmt.nChannels * fmt.wBitsPerSample / 8;
    fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;

    hr = g_audio.client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                                    0, 0, &fmt, nullptr);
    if (FAILED(hr)) return hr;

    g_audio.evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_audio.evt) return E_FAIL;
    hr = g_audio.client->SetEventHandle(g_audio.evt);
    if (FAILED(hr)) return hr;
    hr = g_audio.client->GetService(IID_PPV_ARGS(&g_audio.cap));
    if (FAILED(hr)) return hr;
    hr = g_audio.client->Start();
    if (FAILED(hr)) return hr;

    g_audio.stop = 0;
    g_audio.frames = 0;
    g_audio.peak = 0.0;
    g_audio.rms = 0.0;
    g_audio.eyeRms = 0.0;
    g_audio.meterRms = 0.0;
    g_audio.openTick = GetTickCount64();
    g_audio.lastPacketTick = 0;
    ResetEyeballMeter(false);
    g_audio.thread = CreateThread(nullptr, 0, CaptureThread, nullptr, 0, nullptr);
    return S_OK;
}

static void CloseCapture()
{
    if (g_audio.thread) {
        InterlockedExchange(&g_audio.stop, 1);
        DWORD wr = WaitForSingleObject(g_audio.thread, 2000);
        CloseHandle(g_audio.thread);
        g_audio.thread = nullptr;
        if (wr != WAIT_OBJECT_0) {
            // The capture thread did not stop in 2 s - a wedged driver inside GetBuffer. It may
            // still be reading these COM objects, so release nothing: leak one session's audio
            // objects rather than free memory a live thread is using. The next turn-on creates
            // a fresh set, and the process exits normally at logout.
            Log(L"ERROR", L"capture: thread did not stop in 2 s; audio objects leaked for this session");
            g_audio.cap = nullptr;
            g_audio.client = nullptr;
            g_audio.dev = nullptr;
            g_audio.enumr = nullptr;
            g_audio.evt = nullptr;      // it may still be waiting on this handle
            return;
        }
    }
    if (g_audio.client) g_audio.client->Stop();
    if (g_audio.cap)    { g_audio.cap->Release();    g_audio.cap = nullptr; }
    if (g_audio.client) { g_audio.client->Release(); g_audio.client = nullptr; }
    if (g_audio.dev)    { g_audio.dev->Release();    g_audio.dev = nullptr; }
    if (g_audio.enumr)  { g_audio.enumr->Release();  g_audio.enumr = nullptr; }
    if (g_audio.evt)    { CloseHandle(g_audio.evt);  g_audio.evt = nullptr; }
}

static std::wstring FgProcessName(HWND h);   // defined below; used by the turn-on log

// What precedes the caret decides whether the session's first word gets a separating space.
// Ask the focused surface first: if the field is empty (for instance after sending a chat
// message in Teams or VS Code, or pressing Enter for a new line), no leading space is owed
// regardless of what the previous session typed. In-process memory stands in only when the
// surface cannot report its text at all (Scintilla, terminal input sinks).
static void PrimeSessionSeparator(HWND target)
{
    const BeforeCaret bc = ReadBeforeCaret(target);
    {
        std::lock_guard<std::mutex> il(g_injectMu);   // the injector owns this field
        if (!g_uttStarted) {
            if (bc.kind == kBeforeNone) {
                g_lastInjected = 0;
                g_docTail = 0;
            } else if (bc.kind == kBeforeChar) {
                g_lastInjected = bc.ch;
                g_docTail = bc.ch;
            } else {
                g_lastInjected = (g_docTail && target == g_prevSessionTarget) ? g_docTail : 0;
            }
        }
    }
    g_prevSessionTarget = target;
}

static void TurnOn()
{
    if (EnumDevices().empty()) {
        Log(L"WARN", L"turn on refused: no microphones");
        Notify(L"No microphones available to transcribe.");
        return;
    }
    // The recogniser outlives a toggle, but a model change, a lost capture device or an
    // engine failure stops the engine thread. Without this, turning dictation back on
    // would open the microphone and queue audio that nothing ever decodes.
    if (!EngineActive()) {
        Log(L"INFO", L"engine stopped earlier: restarting it for this session");
        StartEngine();
    }
    HRESULT hr = OpenCapture(g.deviceId);
    if (FAILED(hr) && !g.deviceId.empty() && hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
        Log(L"WARN", L"saved microphone not found: falling back to the system default");
        g.deviceId.clear();
        RegSetStr(L"DeviceId", L"");
        hr = OpenCapture(L"");
    }
    if (FAILED(hr)) {
        wchar_t b[128];
        swprintf_s(b, L"capture open failed hr=0x%08X", (unsigned)hr);
        Log(L"ERROR", b);
        SetState(kOff);
        Notify(OpenErrorMessage(hr));
        return;
    }
    // The recogniser stream belongs to the engine thread: asking it to mark the seam is the only
    // way to touch that stream without racing a decode.
    RequestSessionBoundary();
    DropPendingAudio();
    ClearInjectQueue();
    { std::lock_guard<std::mutex> lk(g_polishMu); g_sessionText.clear(); }
    g_polishCancel = true;          // if a polish replacement is still typing, stop it now
    ++g_sessionGen;
    g.target = PickTarget();
    {
        wchar_t cls[64]{};
        if (g.target) GetClassNameW(g.target, cls, 64);
        // Class and process only, never the window title: the title is where document
        // names and URLs live, and this line is written to app.log on every turn-on.
        // The transient popup may quote a title; the persisted log does not.
        Log(L"INFO", std::wstring(L"target window: ") + (g.target ? cls : L"none") +
                     (g.target ? (L" (" + FgProcessName(g.target) + L")") : L""));
    }
    if (!g.target) {
        CloseCapture();     // never leave the microphone live with nothing to type into
        Notify(L"No window to type into. Click into the document you want to dictate to, then turn dictation on.");
        return;
    }
    if (!TargetHasFocus()) {
        // Turning on from the tray leaves focus on the shell, and the user would then have to
        // click back into their document before anything they say can be typed. We just received
        // that click, so Windows normally grants us the right to hand focus back.
        SetForegroundWindow(g.target);
        Sleep(60);          // the foreground change lands asynchronously; check once it has
        Log(L"INFO", TargetHasFocus() ? L"focus returned to the target window"
                                      : L"focus could not be returned; click into the document to continue");
    }
    g.onAt = GetTickCount64();
    g.targetFocused = TargetHasFocus();
    // One punctuation authority per session (spec 6.7): when the target can take the
    // one-shot rewrite, the punctuation model owns the FINAL form at stop; when it
    // cannot (or the capability cannot be established in time), the speech model's
    // punctuation stands as typed. Live text keeps the model's marks in both cases -
    // nothing is stripped, so a refused rewrite can never leave punctuation lost.
    // The engine lives across sessions, but every session is a new sentence:
    // the session's first word gets its separating space, its capital letter,
    // and the closing period at stop. g_lastInjected deliberately survives the
    // reset - it is how the first word learns whether a space is owed at all.
    // With the decoder retired per session, the model no longer trails a space
    // across the seam, so when resuming in the SAME window the remembered last
    // typed character stands in for it; a different window starts fresh.
    g_uttStarted = false;
    {
        const PolishMode pm = ReadRegistryPolishMode();
        g_activePolishMode = pm;
        g_polishEnabled = (pm != kPolishOff);
        if (g_polishEnabled) EnsurePolishInit();
    }
    // Neither the separator query nor the capability probe may delay the microphone or
    // run UIA from the STA UI thread: accessibility into an Electron or WebView2 window
    // can block for hundreds of milliseconds, and every one of those milliseconds would
    // freeze the tray or cost the user's first words. ModeProbeThread runs both on an
    // MTA worker before the first streaming chunk (~560 ms) finishes decoding.
    g_probePending = true;
    {
        ModeProbeCtx* ctx = new ModeProbeCtx{ g.target, g_sessionGen.load() };
        HANDLE probeTh = CreateThread(nullptr, 0, ModeProbeThread, ctx, 0, nullptr);
        if (probeTh) CloseHandle(probeTh);
        else {
            delete ctx;
            PrimeSessionSeparator(g.target);
            g_probePending = false;
            const int pm = g_activePolishMode.load();
            g_sessionPolish = (pm == kPolishStream) ||
                              (pm == kPolishPatch && TargetSupportsPolish(g.target));
        }
    }
    SetState(kOn);
    Log(L"INFO", L"dictation on: capture open at 16 kHz mono");
    ShowEyeball();
}

// Switching device while listening reopens capture immediately; if the new device will not
// open, the previous one is restored so dictation is never silently lost.
static void ApplyDeviceChange(const std::wstring& newId, const std::wstring& label)
{
    std::wstring prev = g.deviceId;
    bool wasOn = (g.state == kOn);

    g.deviceId = newId;
    RegSetStr(L"DeviceId", g.deviceId);
    ResetEyeballMeter(true);
    Log(L"INFO", L"microphone selected: " + label);

    if (!wasOn) return;

    HRESULT hr = OpenCapture(g.deviceId);
    if (SUCCEEDED(hr)) return;

    Log(L"WARN", L"new device failed to open, restoring previous device");
    g.deviceId = prev;
    RegSetStr(L"DeviceId", g.deviceId);
    if (FAILED(OpenCapture(g.deviceId))) {
        CloseCapture();
        SetState(kOff);
    }
    Notify(OpenErrorMessage(hr));
}


// ---------------------------------------------------------------- the eyeball

struct Eyeball {
    HWND hwnd = nullptr;
    HDC memDC = nullptr;
    HBITMAP dib = nullptr;
    void* bits = nullptr;
    int size = 148;
    bool visible = false;
    bool pressed = false;     // left button went down on the eye: its click is the stop
    double smooth = 0.0;
    double refRms = 0.0;      // ceiling: loudest speech recently seen; slew-limited against pops
    double avgRms = 0.0006;   // floor: speech-gated ambient hum envelope tracker
    double win[16]{};         // 1.6 s of 100 ms snapshots to detect unbroken fan/AC hum
    int winPos = 0;
    int winCount = 0;
};
static Eyeball g_eye;
static const wchar_t* kEyeClass = L"TiroEyeballWindow";

static void ResetEyeballMeter(bool full)
{
    g_eye.winPos = 0;
    g_eye.winCount = 0;
    for (double& v : g_eye.win) v = 0.0;
    if (full) {
        g_eye.refRms = 0.0;
        g_eye.avgRms = 0.0006;
    }
}

static void HideEyeball()
{
    if (!g_eye.hwnd || !g_eye.visible) return;
    // A click that is still down owns the capture; hand it back before the window goes.
    if (g_eye.pressed) { ReleaseCapture(); g_eye.pressed = false; }
    KillTimer(g_eye.hwnd, IDT_EYE);
    ShowWindow(g_eye.hwnd, SW_HIDE);
    g_eye.visible = false;
    g_eye.smooth = 0.0;
}

// Draws the eye into the layered DIB and pushes it with per-pixel alpha.
static void RenderEyeball()
{
    if (!g_eye.bits) return;
    int S = g_eye.size;
    auto* px = (unsigned int*)g_eye.bits;
    double cx = (S - 1) / 2.0, cy = (S - 1) / 2.0;
    double R = S * 0.42;
    double lvl = g_eye.smooth;

    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            double dx = x - cx, dy = y - cy;
            double d = sqrt(dx * dx + dy * dy);
            double a = 0.0, r = 0.0, gr = 0.0, b = 0.0;

            // Eyeball geometry, second pass: badge outer edge R; thin metal collar 0.78R..R
            // whose sides fall to near-black and whose top/bottom catch tight bright arcs; a
            // dark inner gap 0.62R..0.78R (the lens sits recessed in its housing); the lens
            // itself holds ~235 red out to t=0.8 then drops to a dark crimson rim, with a
            // tight hot-orange core and a small glass glint near the top edge. No outer halo.
            double Rl = R * 0.52;      // lens
            double Rg = R * 0.80;      // gap outer edge / collar start
            double glow = 0.45 + 0.55 * lvl;
            if (d <= Rl) {
                double t = d / Rl;
                double k = 1.0 - t;
                // The light blooms OUTWARD with level rather than the whole disc brightening
                // evenly: the falloff exponent starts steep (tight deep-red ember at idle) and
                // flattens as the voice rises, so bright orange visibly spreads from the core.
                double p = 3.4 - 2.85 * lvl;
                r  = 35 + 205 * pow(k, p) * (0.72 + 0.28 * glow);
                gr = 10 + 95 * pow(k, p + 1.2) * glow;
                b  = 8 + 12 * pow(k, p + 0.6);
                // Hot pinpoint core: tiny near-white centre, steep falloff.
                double hc = d / (Rl * 0.10);
                if (hc < 1.0) {
                    double s = (1.0 - hc) * (1.0 - hc) * (0.75 + 0.25 * lvl);
                    r  += (255.0 - r)  * s;
                    gr += (210.0 - gr) * s;
                    b  += (140.0 - b)  * s;
                }
                double hc2 = d / (Rl * (0.15 + 0.55 * lvl));  // orange bloom, radius grows with voice
                if (hc2 < 1.0) {
                    double s = (1.0 - hc2) * (1.0 - hc2) * (0.35 + 0.45 * lvl);
                    gr += (175.0 - gr) * s * 0.8;
                }
                // Small glassy specular near the top edge.
                double hdx = x - cx, hdy = y - (cy - Rl * 0.55);
                double hd = sqrt(hdx * hdx + hdy * hdy) / (Rl * 0.16);
                if (hd < 1.0) {
                    double s = (1.0 - hd) * (1.0 - hd) * (0.5 + 0.5 * lvl);
                    r += (255.0 - r) * s; gr += (250.0 - gr) * s; b += (245.0 - b) * s;
                }
                if (r > 255.0) r = 255.0;
                if (gr > 255.0) gr = 255.0;
                if (b > 255.0) b = 255.0;
                a = 255.0;
            } else if (d <= Rg) {
                // dark inner gap: rim crimson bleeding to black housing
                double u = (d - Rl) / (Rg - Rl);
                r = 90.0 * glow * (1.0 - u) * (1.0 - u) + 6.0;
                gr = 4.0; b = 4.0;
                a = 255.0;
            } else if (d <= R) {
                // thin metal collar: near-black sides, tight bright arcs top/bottom
                double tr = (d - Rg) / (R - Rg);
                double ang = fabs(dy) / (d + 1e-9);
                double band = ang * ang; band = band * band * band * band;   // ang^8
                double m = 45 + 120 * band;
                // Convex chrome: bright specular arc on the upper band, soft bounce below.
                double wu = 1.0 - fabs(tr - 0.40) / 0.38;
                if (wu > 0.0 && dy < 0.0) m += 130.0 * wu * (0.25 + 0.75 * band);
                if (wu > 0.0 && dy > 0.0) m += 35.0 * wu * (0.25 + 0.75 * band);
                double w2 = 1.0 - fabs(tr - 0.95) / 0.10;                      // crisp outer rim line
                if (w2 > 0.0) m += 45.0 * w2 * (0.45 + 0.55 * band);
                // Inner shadow seats the pupil - but it must not bite into the bright
                // top/bottom arcs, where a dark band reads as a black smudge on the chrome.
                if (tr < 0.20) {
                    double sh = 1.0 - band;
                    if (sh < 0.0) sh = 0.0;
                    m -= 35.0 * (1.0 - tr / 0.20) * (0.15 + 0.85 * sh);
                }
                if (m < 0.0) m = 0.0;
                r = gr = b = m;
                a = 255.0;
                if (d > R - 1.0) {
                    double aa = (R + 0.5 - d) / 1.5;
                    if (aa < 0.0) aa = 0.0;
                    a = 255.0 * aa;
                }
            }

            if (a <= 0.0) { px[y * S + x] = 0; continue; }
            double af = a / 255.0;
            unsigned int A = (unsigned int)(a + 0.5);
            unsigned int Rr = (unsigned int)(r * af + 0.5);
            unsigned int Gg = (unsigned int)(gr * af + 0.5);
            unsigned int Bb = (unsigned int)(b * af + 0.5);
            px[y * S + x] = (A << 24) | (Rr << 16) | (Gg << 8) | Bb;
        }
    }

    POINT origin{};
    POINT zero{0, 0};
    HMONITOR mon = MonitorFromPoint(zero, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    origin.x = mi.rcWork.right - S - 16;
    origin.y = mi.rcWork.bottom - S - 16;

    SIZE size{S, S};
    POINT src{0, 0};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(g_eye.hwnd, nullptr, &origin, &size, g_eye.memDC, &src, 0, &bf, ULW_ALPHA);
}

static void ShowEyeball()
{
    if (!g_eye.hwnd) return;
    // "Disable Eyeball Animation" in the tray menu: the window is never shown
    // and its render timer never starts, so it costs nothing while disabled.
    if (RegGetDword(L"ShowEye", 1) == 0) return;
    HideNotification(false);     // a message always wins over the status pop-up
    RenderEyeball();
    ShowWindow(g_eye.hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(g_eye.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    g_eye.visible = true;
    SetTimer(g_eye.hwnd, IDT_EYE, 33, nullptr);
}

// A message hides the eye while it is up; when the message expires the On state gets its
// indicator back, because the eye is the On state's own surface and never a timed pop-up.
static void RestoreEyeballIfOn()
{
    if (g.state == kOn && !g_eye.visible) ShowEyeball();
}

static void EyeballTick()
{
    // Balanced halfway between the old 0.004 gate (which starved quiet laptop mics) and a raw
    // whisper floor (which kept the eyeball awake on background room hum): ~150 Hz high-pass
    // removes DC and mains/fan hum, and avgRms tracks the ambient hum envelope itself so hum
    // ripples stay below 2.0 * avgRms (with a 0.0015 floor). Unlike earlier versions there is
    // no silence timeout: the eye belongs to the On state and hides only when dictation ends.
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG pktTick = g_audio.lastPacketTick.load(std::memory_order_relaxed);
    const double cur = (pktTick && now - pktTick <= 150)
                     ? g_audio.rms.load(std::memory_order_relaxed) : 0.0;
    const double r = (std::max)(cur, g_audio.eyeRms.exchange(0.0, std::memory_order_relaxed));
    const double quiet = (std::max)(0.0015, g_eye.avgRms * 2.0);
    const double ceilRms = (std::max)({ g_eye.refRms, quiet * 2.8, 0.0040 });
    double target = 0.0;
    if (r > quiet) {
        target = ((r - quiet) / (ceilRms - quiet))
               * (RegGetDword(L"EyeGain", 1600) / 1600.0);
        if (target > 1.0) target = 1.0;
        target = target * sqrt(sqrt(target));   // ^0.625 lifts mid-level conversation
    }
    // Smoothing is "fraction of the remaining gap closed per 33 ms tick", so the response
    // time is roughly tick/coefficient: attack 0.5625 -> ~59 ms to 63%, release 0.21 -> ~157 ms.
    // Both were 25% faster until 1.4.1; the owner found the old figures jittery rather than
    // lively, so the whole meter is damped uniformly (the ratio, and so the character of a
    // fast rise into a slow fall, is unchanged).
    const double atk = RegGetDword(L"EyeAttack", 562) / 1000.0;
    const double rel = RegGetDword(L"EyeRelease", 210) / 1000.0;
    // fast attack, slow release
    g_eye.smooth += (target - g_eye.smooth) * (target > g_eye.smooth ? atk : rel);

    RenderEyeball();
}

// Is this client point inside the drawn badge? Anything outside the collar is fully
// transparent, so a click there belongs to whatever is underneath.
static bool EyeHitTestClient(HWND hwnd, int x, int y)
{
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const double half = (rc.right - rc.left) / 2.0;
    const double dx = x - half, dy = y - half;
    const double R = (rc.right - rc.left) * 0.42;   // same badge radius RenderEyeball uses
    return dx * dx + dy * dy <= R * R;
}

static LRESULT CALLBACK EyeProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        if (wp == IDT_EYE) { EyeballTick(); return 0; }
        break;
    case WM_NCHITTEST: {
        // Per-pixel alpha hides the badge's corners, but a layered window still hit-tests
        // its whole rectangle. Claim only the drawn circle and let the rest fall through.
        const LRESULT base = DefWindowProcW(hwnd, msg, wp, lp);
        if (base != HTCLIENT) return base;
        const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        POINT p{ x, y };
        ScreenToClient(hwnd, &p);
        return EyeHitTestClient(hwnd, p.x, p.y) ? HTCLIENT : HTTRANSPARENT;
    }
    case WM_SETCURSOR:
        // The eye is the stop button while it is up: show the hand, not the arrow.
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_MOUSEACTIVATE:
        // Never take activation: the document keeps the caret and the keyboard focus, so
        // ending dictation from the eye cannot send the next keystroke somewhere else.
        return MA_NOACTIVATE;
    case WM_LBUTTONDOWN: {
        const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        if (!EyeHitTestClient(hwnd, x, y)) return 0;
        g_eye.pressed = true;
        SetCapture(hwnd);        // so a button released off the circle still ends the press
        return 0;
    }
    case WM_LBUTTONUP: {
        const bool wasPressed = g_eye.pressed;
        if (wasPressed) { ReleaseCapture(); g_eye.pressed = false; }
        // A press that started on the eye and ended anywhere is a click on the eye: the user
        // reached for the badge to stop, and a small target must not punish a slip. A
        // button-up with no press on the badge is ignored.
        if (!wasPressed) return 0;
        Log(L"INFO", L"eyeball clicked: dictation off");
        StopDictation(L"the eyeball was clicked", true);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (g_eye.pressed) g_eye.pressed = false;
        break;
    case WM_DESTROY:
        if (g_eye.pressed) { ReleaseCapture(); g_eye.pressed = false; }
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void InitEyeball()
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = EyeProc;             // drives the animation timer and the stop click
    wc.hInstance = g.hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc.lpszClassName = kEyeClass;
    RegisterClassExW(&wc);

    g_eye.hwnd = CreateWindowExW(
        // No WS_EX_TRANSPARENT: the eye is a mouse target now that clicking it ends
        // dictation. WM_NCHITTEST keeps the transparent corners falling through to the
        // window underneath, so only the drawn badge answers a click; WS_EX_NOACTIVATE
        // makes sure the click never takes focus from the document being dictated into.
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        kEyeClass, L"Tiro", WS_POPUP, 0, 0, g_eye.size, g_eye.size,
        nullptr, nullptr, g.hInst, nullptr);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = g_eye.size;
    bmi.bmiHeader.biHeight = -g_eye.size;     // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);
    g_eye.memDC = CreateCompatibleDC(screen);
    g_eye.dib = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &g_eye.bits, nullptr, 0);
    if (g_eye.dib) SelectObject(g_eye.memDC, g_eye.dib);
    ReleaseDC(nullptr, screen);
}


// ---------------------------------------------------------------- speech engine
//
// NVIDIA Nemotron Speech Streaming 0.6B (English, 16 kHz) run directly on the
// ONNX Runtime already statically linked into Tiro for punctuation. No
// sherpa-onnx: the encoder, prediction (decoder) and joint networks are driven
// here, chunk by chunk, with the mel recipe and streaming state semantics of
// the model's reference implementation (onnxruntime-genai NemotronSpeech).
// Feed() consumes samples and decodes every complete 560 ms chunk; Text() is
// the monotonic transcript so far (greedy search never revises a token).

#include "onnxruntime_c_api.h"

#include <cmath>
#include <complex>
#include <condition_variable>
#include <deque>
#include <mutex>

static std::string WideToUtf8(const std::wstring& s);   // defined below
static std::wstring Utf8ToWide(const std::string& s);   // defined below

struct NemotronEngine {
    static constexpr int kSampleRate = 16000;
    static constexpr int kChunkSamples = 8960;    // 560 ms
    static constexpr int kHop = 160;
    static constexpr int kWin = 400;
    static constexpr int kNfft = 512;
    static constexpr int kNMels = 128;
    static constexpr int kMelCacheFrames = 9;
    static constexpr int kLayers = 24, kLeftContext = 70, kEncHidden = 1024;
    static constexpr int kDecLayers = 2, kDecHidden = 640;
    static constexpr int kBlankId = 1024;
    static constexpr int kMaxSymbolsPerStep = 10;
    static constexpr float kPreemph = 0.97f;
    static constexpr float kLogEps = 5.96046448e-8f;
    static constexpr int kFramesPerChunk = kChunkSamples / kHop;   // 56
    static constexpr int kEncFramesPerChunk = kFramesPerChunk / 8; // 7 (subsampling 8)

    const OrtApi* api = nullptr;
    OrtEnv* env = nullptr;
    OrtSession* enc = nullptr;
    OrtSession* dec = nullptr;
    OrtSession* joi = nullptr;
    OrtMemoryInfo* mem = nullptr;

    std::vector<std::string> vocab;
    std::vector<float> melFb;   // [128][257]
    std::vector<float> hann;    // 400, symmetric

    // Streaming mel state.
    std::vector<float> overlap;  // last 256 pre-emphasised samples
    float prevSample = 0.0f;
    std::vector<float> melCache; // [9][128], zeros first
    // Encoder caches, threaded through every chunk.
    std::vector<float> cacheChannel; // [1][24][70][1024]
    std::vector<float> cacheTime;    // [1][24][1024][8]
    int64_t cacheLen = 0;
    // Prediction-network state: only the last emitted token is fed, and the
    // LSTM update is discarded whenever blank wins.
    std::vector<float> h, c;     // [2][1][640]
    int64_t lastToken = kBlankId;

    std::vector<float> pending;  // samples not yet in a complete chunk
    std::string text;            // monotonic transcript (UTF-8)

    ~NemotronEngine() { Destroy(); }

    void Destroy()
    {
        if (joi) api->ReleaseSession(joi);
        if (dec) api->ReleaseSession(dec);
        if (enc) api->ReleaseSession(enc);
        if (mem) api->ReleaseMemoryInfo(mem);
        if (env) api->ReleaseEnv(env);
        joi = nullptr; dec = nullptr; enc = nullptr;
        mem = nullptr; env = nullptr; api = nullptr;
    }

    static double HzToMel(double hz)
    {
        const double kLogStep = std::log(6.4) / 27.0;
        return hz < 1000.0 ? hz / (200.0 / 3.0) : 15.0 + std::log(hz / 1000.0) / kLogStep;
    }
    static double MelToHz(double m)
    {
        const double kLogStep = std::log(6.4) / 27.0;
        return m < 15.0 ? m * (200.0 / 3.0) : 1000.0 * std::exp((m - 15.0) * kLogStep);
    }

    bool BuildFilterbank()
    {
        const int bins = kNfft / 2 + 1;
        std::vector<double> melF(130);
        double lo = HzToMel(0.0), hi = HzToMel((double)kSampleRate / 2.0);
        for (int i = 0; i < 130; ++i) melF[i] = MelToHz(lo + (hi - lo) * i / 129.0);
        melFb.assign((size_t)kNMels * bins, 0.0f);
        for (int m = 0; m < kNMels; ++m) {
            double fdiff0 = melF[m + 1] - melF[m], fdiff1 = melF[m + 2] - melF[m + 1];
            double norm = 2.0 / (melF[m + 2] - melF[m] + 1e-10);
            for (int k = 0; k < bins; ++k) {
                double f = k * (double)kSampleRate / kNfft;
                double w = std::max(0.0, std::min((f - melF[m]) / (fdiff0 + 1e-10),
                                                  (melF[m + 2] - f) / (fdiff1 + 1e-10)));
                melFb[(size_t)m * bins + k] = (float)(w * norm);
            }
        }
        hann.resize(kWin);
        for (int n = 0; n < kWin; ++n)
            hann[n] = (float)(0.5 - 0.5 * std::cos(2.0 * std::acos(-1.0) * n / (kWin - 1)));
        return true;
    }

    // Iterative radix-2 FFT, in place (n must be a power of two).
    static void Fft(std::vector<std::complex<float>>& a)
    {
        int n = (int)a.size();
        for (int i = 1, j = 0; i < n; ++i) {
            int bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) std::swap(a[i], a[j]);
        }
        for (int len = 2; len <= n; len <<= 1) {
            float ang = (float)(-2.0 * std::acos(-1.0) / len);
            std::complex<float> wlen(std::cos(ang), std::sin(ang));
            for (int i = 0; i < n; i += len) {
                std::complex<float> w(1.0f, 0.0f);
                for (int j = 0; j < len / 2; ++j) {
                    std::complex<float> u = a[i + j], v = a[i + j + len / 2] * w;
                    a[i + j] = u + v;
                    a[i + j + len / 2] = u - v;
                    w *= wlen;
                }
            }
        }
    }

    // 8960 pre-chunk samples -> 56 mel frames, frame-major [56][128].
    std::vector<float> MelProcess(const float* chunk)
    {
        std::vector<float> pe(kChunkSamples);
        for (int i = 0; i < kChunkSamples; ++i) {
            float prev = i == 0 ? prevSample : chunk[i - 1];
            pe[i] = chunk[i] - kPreemph * prev;
        }
        prevSample = chunk[kChunkSamples - 1];
        overlap = std::vector<float>(pe.end() - 256, pe.end());   // next chunk's left pad
        std::vector<float> padded = overlap;                      // 256-sample zero overlap
        padded.insert(padded.end(), pe.begin(), pe.end());
        padded.insert(padded.end(), 56, 0.0f);                    // win_offset
        std::vector<float> frames((size_t)kFramesPerChunk * kNMels);
        std::vector<std::complex<float>> spec(kNfft);
        const int bins = kNfft / 2 + 1;
        for (int t = 0; t < kFramesPerChunk; ++t) {
            std::fill(spec.begin(), spec.end(), std::complex<float>(0.0f, 0.0f));
            for (int n = 0; n < kWin; ++n)
                spec[n] = std::complex<float>(padded[t * kHop + 56 + n] * hann[n], 0.0f);
            Fft(spec);
            for (int m = 0; m < kNMels; ++m) {
                double acc = 0.0;
                for (int k = 0; k < bins; ++k)
                    acc += melFb[(size_t)m * bins + k] * (double)(std::norm(spec[k]));
                frames[(size_t)t * kNMels + m] = (float)std::log(acc + kLogEps);
            }
        }
        return frames;
    }

    // Wraps a caller-owned buffer; the buffer must outlive the Run that uses it.
    OrtValue* MakeTensor(const int64_t* dims, size_t nDims, ONNXTensorElementDataType type,
                         void* data, size_t byteCount)
    {
        OrtValue* v = nullptr;
        if (api->CreateTensorWithDataAsOrtValue(mem, data, byteCount, dims, nDims, type, &v) != nullptr)
            return nullptr;
        return v;
    }

    bool RunSession(OrtSession* sess, const char* const* inNames, std::vector<OrtValue*>& inputs,
                    const char* const* outNames, int nOut, std::vector<OrtValue*>& outputs)
    {
        outputs.assign((size_t)nOut, nullptr);
        if (api->Run(sess, nullptr, inNames, inputs.data(), inputs.size(), outNames, nOut, outputs.data()) != nullptr)
            return false;
        return true;
    }

    std::vector<float> CopyFloats(OrtValue* v) const
    {
        OrtTensorTypeAndShapeInfo* shape = nullptr;
        api->GetTensorTypeAndShape(v, &shape);
        size_t rank = 0, n = 1;
        if (shape && api->GetDimensionsCount(shape, &rank) == nullptr) {
            std::vector<int64_t> dims(rank);
            if (api->GetDimensions(shape, dims.data(), rank) == nullptr)
                for (int64_t d : dims) n *= (size_t)d;
        }
        if (shape) api->ReleaseTensorTypeAndShapeInfo(shape);
        void* p = nullptr;
        api->GetTensorMutableData(v, &p);
        const float* d = static_cast<const float*>(p);
        return std::vector<float>(d, d + n);
    }
    int64_t CopyInt64(OrtValue* v) const
    {
        void* p = nullptr;
        api->GetTensorMutableData(v, &p);
        return static_cast<const int64_t*>(p)[0];
    }

    void AppendToken(int64_t id)
    {
        if (id < 0 || (size_t)id >= vocab.size()) return;
        const std::string& tok = vocab[(size_t)id];
        // U+2581 (bytes E2 96 81) is a word boundary: a space, except at the very start.
        if (tok.size() >= 3 && (unsigned char)tok[0] == 0xE2 && (unsigned char)tok[1] == 0x96 &&
            (unsigned char)tok[2] == 0x81) {
            if (!text.empty()) text.push_back(' ');
            text.append(tok, 3, tok.size() - 3);
        } else {
            text += tok;
        }
    }

    void ProcessChunk(const float* chunk)
    {
        std::vector<float> frames = MelProcess(chunk);
        // Encoder input: 9 cached frames + 56 new frames.
        std::vector<float> in;
        in.reserve((size_t)(kMelCacheFrames + kFramesPerChunk) * kNMels);
        in.insert(in.end(), melCache.begin(), melCache.end());
        in.insert(in.end(), frames.begin(), frames.end());
        const char* encIn[5] = { "audio_signal", "length", "cache_last_channel",
                                 "cache_last_time", "cache_last_channel_len" };
        const char* encOut[5] = { "outputs", "encoded_lengths", "cache_last_channel_next",
                                  "cache_last_time_next", "cache_last_channel_len_next" };
        int64_t dIn[5][5] = { {1, kMelCacheFrames + kFramesPerChunk, kNMels},
                              {1}, {1, kLayers, kLeftContext, kEncHidden},
                              {1, kLayers, kEncHidden, 8}, {1} };
        int64_t lenVal = kMelCacheFrames + kFramesPerChunk;
        std::vector<OrtValue*> inputs = {
            MakeTensor(dIn[0], 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, in.data(), in.size() * sizeof(float)),
            MakeTensor(dIn[1], 1, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &lenVal, sizeof(int64_t)),
            MakeTensor(dIn[2], 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, cacheChannel.data(), cacheChannel.size() * sizeof(float)),
            MakeTensor(dIn[3], 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, cacheTime.data(), cacheTime.size() * sizeof(float)),
            MakeTensor(dIn[4], 1, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &cacheLen, sizeof(int64_t)),
        };
        std::vector<OrtValue*> outputs;
        if (!RunSession(enc, encIn, inputs, encOut, 5, outputs)) return;
        std::vector<float> encOutData = CopyFloats(outputs[0]);
        // int64 encoded_lengths
        int64_t encLen = CopyInt64(outputs[1]);
        cacheChannel = CopyFloats(outputs[2]);
        cacheTime = CopyFloats(outputs[3]);
        cacheLen = CopyInt64(outputs[4]);
        for (OrtValue* v : inputs) if (v) api->ReleaseValue(v);
        for (OrtValue* v : outputs) if (v) api->ReleaseValue(v);
        if (encLen > kEncFramesPerChunk) encLen = kEncFramesPerChunk;

        // Slide the mel cache: last 9 frames of this chunk.
        melCache.assign(frames.end() - (size_t)kMelCacheFrames * kNMels, frames.end());

        const char* decIn[3] = { "targets", "h_in", "c_in" };
        const char* decOut[3] = { "decoder_output", "h_out", "c_out" };
        const char* joiIn[2] = { "encoder_output", "decoder_output" };
        const char* joiOut[1] = { "joint_output" };
        for (int64_t t = 0; t < encLen; ++t) {
            for (int step = 0; step < kMaxSymbolsPerStep; ++step) {
                int64_t dT[2] = {1, 1};
                int64_t dH[3] = {kDecLayers, 1, kDecHidden};
                std::vector<OrtValue*> dInputs = {
                    MakeTensor(dT, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &lastToken, sizeof(int64_t)),
                    MakeTensor(dH, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, h.data(), h.size() * sizeof(float)),
                    MakeTensor(dH, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, c.data(), c.size() * sizeof(float)),
                };
                std::vector<OrtValue*> dOuts;
                if (!RunSession(dec, decIn, dInputs, decOut, 3, dOuts)) return;
                std::vector<float> decOutData = CopyFloats(dOuts[0]);  // [1][640][1]
                std::vector<float> hNew = CopyFloats(dOuts[1]);
                std::vector<float> cNew = CopyFloats(dOuts[2]);
                for (OrtValue* v : dInputs) if (v) api->ReleaseValue(v);

                int64_t dE[3] = {1, 1, kEncHidden};
                int64_t dD[3] = {1, 1, kDecHidden};
                std::vector<OrtValue*> jInputs = {
                    MakeTensor(dE, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, encOutData.data() + (size_t)t * kEncHidden, kEncHidden * sizeof(float)),
                    MakeTensor(dD, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, decOutData.data(), kDecHidden * sizeof(float)),
                };
                std::vector<OrtValue*> jOuts;
                if (!RunSession(joi, joiIn, jInputs, joiOut, 1, jOuts)) return;
                std::vector<float> jData = CopyFloats(jOuts[0]);       // [1][1][1][vocab]
                for (OrtValue* v : jInputs) if (v) api->ReleaseValue(v);
                for (OrtValue* v : jOuts) if (v) api->ReleaseValue(v);
                for (OrtValue* v : dOuts) if (v) api->ReleaseValue(v);

                int best = 0;
                for (size_t k = 1; k < jData.size(); ++k)
                    if (jData[k] > jData[(size_t)best]) best = (int)k;
                if (best == kBlankId) break;   // discard hNew/cNew, keep prior state
                h = std::move(hNew);
                c = std::move(cNew);
                lastToken = best;
                AppendToken(best);
            }
        }
    }

    void Reset()
    {
        overlap.assign(256, 0.0f);
        prevSample = 0.0f;
        melCache.assign((size_t)kMelCacheFrames * kNMels, 0.0f);
        cacheChannel.assign((size_t)kLayers * kLeftContext * kEncHidden, 0.0f);
        cacheTime.assign((size_t)kLayers * kEncHidden * 8, 0.0f);
        cacheLen = 0;
        h.assign((size_t)kDecLayers * kDecHidden, 0.0f);
        c.assign((size_t)kDecLayers * kDecHidden, 0.0f);
        lastToken = kBlankId;
        pending.clear();
        text.clear();
    }

    void Feed(const float* p, size_t n)
    {
        pending.insert(pending.end(), p, p + n);
        while (pending.size() >= (size_t)kChunkSamples) {
            ProcessChunk(pending.data());
            pending.erase(pending.begin(), pending.begin() + kChunkSamples);
        }
    }

    void Flush()
    {
        if (pending.empty()) return;
        std::vector<float> chunk((size_t)kChunkSamples, 0.0f);
        std::copy(pending.begin(), pending.end(), chunk.begin());
        pending.clear();
        ProcessChunk(chunk.data());
    }

    bool Load(const std::wstring& dir, const std::string& enc, const std::string& dec,
              const std::string& joi, const std::string& tok, int threads)
    {
        const OrtApiBase* base = OrtGetApiBase();
        for (unsigned v = ORT_API_VERSION; v >= 1 && !api; --v) api = base->GetApi(v);
        if (!api) return false;
        if (api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "tiro-nemotron", &env) != nullptr) return false;
        if (!BuildFilterbank()) return false;

        auto makeSession = [&](const std::string& file, OrtSession** out) -> bool {
            std::wstring path = dir + L"\\" + Utf8ToWide(file);
            OrtSessionOptions* opts = nullptr;
            if (api->CreateSessionOptions(&opts) != nullptr) return false;
            api->SetIntraOpNumThreads(opts, threads);
            api->SetInterOpNumThreads(opts, 1);
            api->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
            bool ok = api->CreateSession(env, path.c_str(), opts, out) == nullptr;
            api->ReleaseSessionOptions(opts);
            return ok;
        };
        if (!makeSession(enc, &this->enc) || !makeSession(dec, &this->dec) ||
            !makeSession(joi, &this->joi)) return false;
        if (api->CreateCpuMemoryInfo(OrtDeviceAllocator, OrtMemTypeDefault, &mem) != nullptr)
            return false;

        // Vocab: one token per line, id = line index.
        HANDLE h = CreateFileW((dir + L"\\" + Utf8ToWide(tok)).c_str(), GENERIC_READ,
                               FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER li;
        if (!GetFileSizeEx(h, &li) || li.QuadPart <= 0) { CloseHandle(h); return false; }
        std::string raw((size_t)li.QuadPart, '\0');
        DWORD got = 0;
        if (!ReadFile(h, raw.data(), (DWORD)raw.size(), &got, nullptr)) { CloseHandle(h); return false; }
        CloseHandle(h);
        raw.resize(got);
        size_t pos = 0;
        while (pos <= raw.size()) {
            size_t eol = raw.find('\n', pos);
            std::string line = raw.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            vocab.push_back(line);
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }
        if ((int)vocab.size() <= kBlankId) return false;

        Reset();
        return true;
    }
};

struct Engine {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<float> q;
    bool stop = false;
    bool active = false;
    HANDLE thread = nullptr;
    NemotronEngine* engine = nullptr;   // direct-ORT Nemotron; engine thread only
    unsigned long long samplesSinceCut = 0;   // for log segments only; the stream is never reset mid-dictation
    size_t cutTyped = 0;                 // g_typed length at the last log split or session start
    // A user-initiated stop drains instead of dropping. Set by StopDictation after
    // the microphone is closed; the inference thread finishes decoding the queue, the injector
    // types it (g_drainActive lets it act while the app is already Off), then the flags clear.
    // drainUntil bounds the drain so a stalled decoder can never type long after the click.
    bool drain = false;
    bool drainPolish = false;
    ULONGLONG drainUntil = 0;
    // A session boundary is requested by the UI thread (which must not touch the recogniser
    // stream) and made by the engine thread, which answers with boundaryAck.
    bool boundaryReq = false;
    bool boundaryAck = false;
};
static Engine g_engine;
static bool EngineActive() { return g_engine.active; }

// UI thread. The engine wakes at least every 50 ms, so this normally costs one wake-up; the wait
// is bounded in case it is busy with a backlog, and a missed mark only misplaces a log-segment
// boundary - it never changes what gets typed, because delivery is driven by g_typed, not by it.
static void RequestSessionBoundary()
{
    std::unique_lock<std::mutex> lk(g_engine.mu);
    g_engine.boundaryReq = true;
    g_engine.boundaryAck = false;
    g_engine.cv.notify_all();
    g_engine.cv.wait_for(lk, std::chrono::milliseconds(500),
                         [] { return g_engine.boundaryAck || !g_engine.active; });
}

// True from the moment a user stop begins until the drained tail has been typed. The injector
// accepts work while this is set even though the state is already Off - that is the whole
// point of the drain - and clears nothing itself; the engine thread owns the lifetime.
static std::atomic<bool> g_drainActive{ false };

// Discards audio captured but not yet decoded, so turning off does not type stale speech.
static void DropPendingAudio()
{
    std::lock_guard<std::mutex> lk(g_engine.mu);
    g_engine.q.clear();
}


// ---------------------------------------------------------------- capture recorder
//
// Diagnostic only, opt-in via HKCU\Software\Tiro\RecordWav (DWORD 1). Writes exactly the 16 kHz
// mono PCM the recogniser receives, so a session can be replayed offline through the same engine
// with different endpoint rules and slice sizes. Nothing is recorded unless the value is set.

static HANDLE g_recFile = INVALID_HANDLE_VALUE;
static DWORD  g_recBytes = 0;
static std::wstring g_recPath;

static void RecorderOpen()
{
    if (g_recFile != INVALID_HANDLE_VALUE) return;
    if (!RegGetDword(L"RecordWav", 0)) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[MAX_PATH];
    swprintf_s(name, L"%s\\capture-%04d%02d%02d-%02d%02d%02d.wav", LocalAppDir().c_str(),
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    g_recPath = name;
    g_recFile = CreateFileW(name, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_recFile == INVALID_HANDLE_VALUE) {
        Log(L"WARN", L"recorder: cannot create the capture file");
        return;
    }
    g_recBytes = 0;
    unsigned char hdr[44]{};
    memcpy(hdr + 0, "RIFF", 4);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    *(DWORD*)(hdr + 16) = 16;          // fmt chunk size
    *(WORD*)(hdr + 20) = 1;            // PCM
    *(WORD*)(hdr + 22) = 1;            // mono
    *(DWORD*)(hdr + 24) = 16000;       // sample rate
    *(DWORD*)(hdr + 28) = 32000;       // byte rate
    *(WORD*)(hdr + 32) = 2;            // block align
    *(WORD*)(hdr + 34) = 16;           // bits
    memcpy(hdr + 36, "data", 4);
    DWORD wrote = 0;
    WriteFile(g_recFile, hdr, 44, &wrote, nullptr);
    Log(L"INFO", L"recorder: writing " + g_recPath);
}

static void RecorderWrite(const short* samples, UINT32 count)
{
    if (g_recFile == INVALID_HANDLE_VALUE || !count) return;
    DWORD wrote = 0;
    WriteFile(g_recFile, samples, count * sizeof(short), &wrote, nullptr);
    g_recBytes += wrote;
}

static void RecorderClose()
{
    if (g_recFile == INVALID_HANDLE_VALUE) return;
    DWORD riff = 36 + g_recBytes, data = g_recBytes;
    SetFilePointer(g_recFile, 4, nullptr, FILE_BEGIN);
    DWORD wrote = 0;
    WriteFile(g_recFile, &riff, 4, &wrote, nullptr);
    SetFilePointer(g_recFile, 40, nullptr, FILE_BEGIN);
    WriteFile(g_recFile, &data, 4, &wrote, nullptr);
    CloseHandle(g_recFile);
    g_recFile = INVALID_HANDLE_VALUE;
    Log(L"INFO", L"recorder: closed " + g_recPath + L" (" +
                 std::to_wstring(g_recBytes / 32000) + L" s)");
}

// Called from the capture thread; the inference thread drains the queue.
static void EnginePushSamples(const short* samples, UINT32 count)
{
    if (!g_engine.active || !count) return;
    std::lock_guard<std::mutex> lk(g_engine.mu);
    // Never discard the backlog wholesale: with a decoder slower than real time this queue
    // grows, and clearing it silently deleted up to 20 s of speech the user actually spoke -
    // the largest single source of missing words in a live session, and invisible to every
    // offline replay, which never falls behind. Shed one oldest second at a time and log it,
    // so any loss is bounded and visible instead of silent.
    if (g_engine.q.size() > 16000u * 20u) {
        static long shedSec = 0;
        g_engine.q.erase(g_engine.q.begin(), g_engine.q.begin() + 16000);
        if (++shedSec == 1 || shedSec % 10 == 0)
            Log(L"WARN", L"audio: inference behind, shed " + std::to_wstring(shedSec) +
                L" s of oldest audio in total");
    }
    for (UINT32 i = 0; i < count; ++i) g_engine.q.push_back(samples[i] / 32768.0f);
    g_engine.cv.notify_one();
}

static std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

static std::string WideToUtf8(const std::wstring& s)
{
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string a(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), a.data(), n, nullptr, nullptr);
    return a;
}

// Reads a string field out of model.json.
static std::string ManifestField(const std::wstring& path, const char* key)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    char buf[8192]{};
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    if (!ok) return "";

    std::string s(buf, got);
    std::string needle = std::string("\"") + key + "\"";
    size_t k = s.find(needle);
    if (k == std::string::npos) return "";
    size_t colon = s.find(':', k);
    if (colon == std::string::npos) return "";
    size_t q1 = s.find('"', colon);
    if (q1 == std::string::npos) return "";
    size_t q2 = s.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return s.substr(q1 + 1, q2 - q1 - 1);
}

// ---------------------------------------------------------------- segment boundary
//
// The engine only decodes a whole 560 ms chunk of this model's streaming window, so a
// pause is noticed up to ~0.6 s
// late, and by then the beginning of the user's *next* burst is already inside the stream, so
// OnlineStreamReset throws it away and the user loses their first words. The same reset fired
// on the blanks the model emits inside a phrase lands in the middle of the ongoing burst and
// chops its last words instead. Recorded audio proves both symptoms are this one boundary, and
// that neither the microphone nor the model is dropping words.
//
// So the cut is placed here, where the pause position is known to the sample.
//
// A cut no longer resets the decoder, and this is the reason: recorded audio from a user session
// showed that the first word spoken after a long pause lost its onset, and offline replay with no
// popup at all reproduced it, so neither the microphone nor the eyeball was involved. A freshly
// reset stream emits nothing for roughly its first half-second - it needs several 560 ms chunks
// before it has left-context - and the burst that follows a pause pays for that cold start. The
// stream now runs continuously for the whole dictation, exactly like the reference server's live
// session, and a cut only marks a log line, a space, and the end of a silence measurement. Flush
// pads and refeed existed only to protect against loss *at a reset*; with no reset there is
// nothing to protect, and they are removed rather than defaulted off.
struct Segmenter {
    float silenceRms = 0.01f;   // a frame quieter than this counts as silence
    int   pauseMs    = 2400;    // silence this long ends a log segment
    long  maxSegSamples = 16000 * 20;  // split unbroken speech for the log
    bool  spokeSinceCut = false;  // so a cut fires once, not on every slice of a long silence
    long  silenceRun = 0;        // consecutive silent samples since the last cut

    static Segmenter FromRegistry()
    {
        Segmenter s;
        // Every value below is registry-supplied and therefore arbitrary. Clamp to the
        // range the app can honour, so a mistyped switch degrades instead of
        // overflowing (16000 * MaxUtteranceMs does not fit a long at 4e9) or making
        // every slice a "long" cut (a negative maxSegSamples).
        DWORD pct = RegGetDword(L"SilenceRmsPct", 1);
        if (pct < 1) pct = 1;
        if (pct > 100) pct = 100;
        s.silenceRms = pct / 100.0f;
        s.pauseMs    = (int)RegGetDword(L"PauseMs", 2400);
        if (s.pauseMs < 200) s.pauseMs = 200;
        DWORD maxMs = RegGetDword(L"MaxUtteranceMs", 20000);
        if (maxMs < 1000) maxMs = 1000;
        if (maxMs > 120000) maxMs = 120000;      // ceiling keeps 16000 * maxMs inside a long
        s.maxSegSamples = (long)((long long)16000 * (long long)maxMs);
        return s;
    }

    void Feed(const float* p, size_t n)
    {
        double acc = 0;
        for (size_t i = 0; i < n; ++i) acc += (double)p[i] * p[i];
        float rms = (float)sqrt(acc / (double)(n ? n : 1));
        if (rms >= silenceRms) { silenceRun = 0; spokeSinceCut = true; }
        else                    silenceRun += (long)n;
    }

    // A cut is bookkeeping now, not a state change: `pause` ends a spoken segment, `long` merely
    // splits unbroken speech so the log stays readable. The model's own endpoint rules are no
    // longer consulted - a decoder cut placed mid-phrase used to eat whatever the user said next
    // (the missing "I" in "that I keep my distance"), and with nothing being reset there is no
    // action left for it to take anyway.
    bool Decide(long sinceCutSamples, const wchar_t*& why) const
    {
        if (spokeSinceCut && silenceRun >= (long)pauseMs * 16) { why = L"pause"; return true; }
        if (sinceCutSamples > maxSegSamples)                   { why = L"long";  return true; }
        return false;
    }

    void Restart() { silenceRun = 0; spokeSinceCut = false; }
};

// The stream is no longer reset per clause, so its result is a string that only grows: greedy
// search never revises an emitted token. That makes the delta since the last read exactly the
// text to type, which is how words appear while the user is still speaking instead of after a
// pause - and it means no clause is ever decoded with the decoder's context thrown away.
static std::string g_typed;          // handed to the injector for this utterance

// ---- In-memory lookbehind pre-polish state (kPolishStream mode) --------------
// When the user selects "Auto-Correct While Dictating", Tiro holds a short 4-word
// lookbehind window in memory (relaxing to 1 word on a ~1 s pause and 0 words at user
// stop), runs punct::Polish over the session context, and emits already-punctuated words
// strictly forward. Zero selection, zero deletion, zero backward cursor movement, and
// works in every application including terminals and Scintilla.
static std::mutex g_streamPolMu;
static std::wstring g_streamRaw;
static size_t g_committedWords = 0;
static size_t g_lastPolishedWords = 0;
static bool g_prevEndedSent = true;
static std::atomic<ULONGLONG> g_lastStreamDeltaAt{ 0 };

static void ResetStreamPolish()
{
    std::lock_guard<std::mutex> lk(g_streamPolMu);
    g_streamRaw.clear();
    g_committedWords = 0;
    g_lastPolishedWords = 0;
    g_prevEndedSent = true;
    g_lastStreamDeltaAt = 0;
}

static void SplitSpaceTokens(const std::wstring& s, std::vector<std::wstring>& out)
{
    out.clear();
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == L' ') ++i;
        if (i >= s.size()) break;
        size_t sp = s.find(L' ', i);
        if (sp == std::wstring::npos) {
            out.push_back(s.substr(i));
            break;
        }
        out.push_back(s.substr(i, sp - i));
        i = sp + 1;
    }
}

static bool AdvanceStreamPolish(size_t holdWords, bool sessionEnd)
{
    std::wstring rawSnap;
    size_t committed = 0;
    size_t lastPolCount = 0;
    bool prevEnd = true;
    {
        std::lock_guard<std::mutex> lk(g_streamPolMu);
        if (g_streamRaw.empty()) return false;
        rawSnap = g_streamRaw;
        committed = g_committedWords;
        lastPolCount = g_lastPolishedWords;
        prevEnd = g_prevEndedSent;
    }

    std::vector<std::wstring> procWords;
    punct::PreprocessWords(rawSnap, procWords);
    const size_t total = procWords.size();
    const size_t need = sessionEnd ? (committed + 1) : (committed + holdWords + 1);
    if (total < need) return false;
    if (!sessionEnd && holdWords >= 4 && total == lastPolCount) return false;

    if (!punct::Ready() && !sessionEnd && g_polishLoading) return false;

    const size_t targetEnd = sessionEnd ? total : (total - holdWords);
    ULONGLONG t0 = GetTickCount64();
    std::wstring pol;
    if (punct::Ready()) {
        try { pol = punct::Polish(rawSnap); } catch (...) { pol.clear(); }
    }
    ULONGLONG dt = GetTickCount64() - t0;

    std::vector<std::wstring> polWords;
    if (!pol.empty()) SplitSpaceTokens(pol, polWords);
    const bool usePol = (polWords.size() == total);
    const std::vector<std::wstring>& srcWords = usePol ? polWords : procWords;

    std::wstring emit;
    for (size_t k = committed; k < targetEnd; ++k) {
        std::wstring w = srcWords[k];
        if (w.empty()) continue;
        if (prevEnd) {
            for (wchar_t& ch : w)
                if (iswalpha(ch)) { ch = (wchar_t)towupper(ch); break; }
        } else if (usePol && k < procWords.size() && !procWords[k].empty() &&
                   procWords[k][0] >= L'a' && procWords[k][0] <= L'z') {
            const std::wstring& pw = procWords[k];
            const bool isPronounI = (pw == L"i") ||
                                    (pw.size() >= 2 && pw[0] == L'i' && pw[1] == L'\'');
            if (!isPronounI && w[0] >= L'A' && w[0] <= L'Z')
                w[0] = procWords[k][0];
        }
        if (sessionEnd && k + 1 == targetEnd && iswalnum(w.back()))
            w.push_back(L'.');

        const wchar_t tail = w.back();
        prevEnd = (tail == L'.' || tail == L'!' || tail == L'?');
        if (!emit.empty()) emit.push_back(L' ');
        emit += w;
    }

    if (committed == 0) {
        for (ULONGLONG pw = GetTickCount64() + 250; g_probePending && GetTickCount64() < pw; )
            Sleep(15);
    }

    if (!emit.empty()) {
        QueueInject(emit, true);
        g_uttStarted = true;
    }

    {
        std::lock_guard<std::mutex> lk(g_streamPolMu);
        if (!g_streamRaw.empty()) {
            g_committedWords = targetEnd;
            g_lastPolishedWords = total;
            g_prevEndedSent = prevEnd;
            if (total > 120 && g_committedWords > 60) {
                const size_t drop = 40;
                std::wstring trimmed;
                for (size_t k = drop; k < procWords.size(); ++k) {
                    if (!trimmed.empty()) trimmed.push_back(L' ');
                    trimmed += procWords[k];
                }
                g_streamRaw.swap(trimmed);
                g_committedWords -= drop;
                g_lastPolishedWords -= drop;
            }
        }
    }

    if (sessionEnd) {
        wchar_t b[160];
        swprintf_s(b, L"polish: pre-polished %zu/%zu tail words in %llu ms (%ls)",
                   targetEnd - committed, total, (unsigned long long)dt,
                   usePol ? L"model" : L"fallback");
        Log(L"INFO", b);
    }
    return usePol;
}

// Turning dictation on must not cold-start the model. The stream is resident, and a reset here
// threw away the left context it had already paid for, so the first half-second of every session
// after the first decoded into nothing. Instead, mark where the running text currently ends:
// whatever the previous session left behind is history, and this session only ever types text
// that appears after the mark.
//
// ENGINE THREAD ONLY. The engine is not thread-safe and g_typed has no other guard, so
// calling this from the UI thread (as it once was) races a decode in progress. The UI asks for
// the mark instead and waits, bounded, for the engine to make it - see TurnOn.
static void MarkSessionBoundary()
{
    ResetStreamPolish();
    if (!g_engine.engine) { g_engine.cutTyped = 0; return; }
    std::string t = g_engine.engine->text;
    if (g_typed.size() > t.size()) g_typed = t;   // engine reset: g_typed is stale
    g_engine.cutTyped = t.size();
}

// In Off and Auto-Correct-After-Dictating modes, raw model output goes straight to the
// target; in Auto-Correct-While-Dictating mode, raw text accumulates in g_streamRaw for
// lookbehind pre-polish.
static void DeliverStreamDelta()
{
    if (!g_engine.engine) return;
    std::string cur = g_engine.engine->text;
    if (cur.size() <= g_typed.size()) {
        if (cur.size() < g_typed.size())
            Log(L"WARN", L"decoder: result shrank mid-utterance; the extra text stays typed");
        return;
    }
    if (cur.compare(0, g_typed.size(), g_typed) != 0) {
        // Cannot untype what is already in the target, so realign and carry on from here.
        Log(L"WARN", L"decoder: result diverged from the typed prefix; skipping the revision");
        g_typed = cur;
        if (g_engine.cutTyped > cur.size()) g_engine.cutTyped = cur.size();  // stream (re)created
        return;
    }
    std::string raw = cur.substr(g_typed.size());
    g_typed = cur;
    if (raw.empty()) return;
    if (g_activePolishMode.load(std::memory_order_relaxed) == kPolishStream) {
        std::lock_guard<std::mutex> lk(g_streamPolMu);
        g_streamRaw += Utf8ToWide(raw);
        g_lastStreamDeltaAt.store(GetTickCount64(), std::memory_order_relaxed);
        return;
    }
    QueueInject(Utf8ToWide(raw), !g_uttStarted);   // one space between utterances, none inside one
    g_uttStarted = true;
}

static bool CreateEngine()
{
    Log(L"INFO", PinToPcores());
    if (g_engine.engine) return true;      // resident across toggles

    std::wstring folder = g.modelFolder;
    if (folder.empty()) {
        auto models = EnumModels();
        if (models.empty()) return false;
        folder = models[0].folder;
    }
    std::wstring dir = ExeDir() + L"\\models\\" + folder;
    std::wstring manifest = dir + L"\\model.json";
    if (GetFileAttributesW(manifest.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // A stale registry ModelFolder (e.g. after a model folder was replaced) names
        // nothing on disk; fall back to the first valid model instead of failing.
        auto models = EnumModels();
        if (models.empty()) return false;
        folder = models[0].folder;
        dir = ExeDir() + L"\\models\\" + folder;
        manifest = dir + L"\\model.json";
    }

    std::string enc = ManifestField(manifest, "encoder");
    std::string dec = ManifestField(manifest, "decoder");
    std::string joi = ManifestField(manifest, "joiner");
    std::string tok = ManifestField(manifest, "tokens");
    // The manifest is data, not code: accept only a plain file name in the folder the
    // manifest came from. No ..\, no drive, no separators - a model folder is not a
    // route to the rest of the disk.
    auto plainName = [](const std::string& f) {
        return !f.empty() && f.find("..") == std::string::npos &&
               f.find('\\') == std::string::npos && f.find('/') == std::string::npos &&
               f.find(':') == std::string::npos;
    };
    if (enc.empty() || dec.empty() || joi.empty() || tok.empty() ||
        !plainName(enc) || !plainName(dec) || !plainName(joi) || !plainName(tok)) {
        Log(L"ERROR", L"model manifest is missing or names files outside its model folder");
        return false;
    }

    // One pinned P-core thread decodes this model in ~0.4 s per second of audio: 2.5x
    // faster than speech arrives, which is enough margin for live dictation. More
    // threads are faster but spin-wait and burn CPU for no user-visible gain.
    // Set the Threads DWORD only if typing ever trails the voice.
    // Clamped: the value comes from the registry, so it can be any DWORD - a mistyped
    // switch must degrade, not hand a negative thread count to the engine.
    DWORD t = RegGetDword(L"Threads", 0);
    if (t > 64) t = 64;
    int threads = t ? (int)t : 1;

    ULONGLONG t0 = GetTickCount64();
    NemotronEngine* engine = new NemotronEngine();
    if (!engine->Load(dir, enc, dec, joi, tok, threads)) {
        Log(L"ERROR", L"engine creation failed");
        delete engine;
        return false;
    }
    g_engine.engine = engine;
    g_typed.clear();
    g_uttStarted = false;
    wchar_t b[128];
    swprintf_s(b, L"engine ready in %llu ms (threads=%d)",
               (unsigned long long)(GetTickCount64() - t0), threads);
    Log(L"INFO", b);
    return true;
}

static void DestroyEngine()
{
    if (g_engine.engine) { delete g_engine.engine; g_engine.engine = nullptr; }
}

static DWORD WINAPI EngineThread(LPVOID);

static DWORD WINAPI EngineThread(LPVOID)
{
    ComMtaScope com;
    if (!CreateEngine()) {
        PostMessageW(g.hwnd, WM_APP_ENGINE_FAIL, 0, 0);
        return 0;
    }
    PostMessageW(g.hwnd, WM_APP_ENGINE_READY, 0, 0);

    std::vector<float> buf;
    Segmenter seg = Segmenter::FromRegistry();
    int cutByBoundary = 0, cutByLong = 0;
    size_t& cutTyped = g_engine.cutTyped;  // persists across on/off toggles; stream is continuous
    for (;;) {
        bool drainDone = false, drainPolish = false;
        {
            std::unique_lock<std::mutex> lk(g_engine.mu);
            g_engine.cv.wait_for(lk, std::chrono::milliseconds(50),
                                 [] { return g_engine.stop || !g_engine.q.empty(); });
            if (g_engine.stop) break;
            // The UI cannot touch the recogniser stream, so a session boundary arrives as a
            // request; make the mark here, on the thread that owns the stream, and answer.
            if (g_engine.boundaryReq) {
                g_engine.boundaryReq = false;
                MarkSessionBoundary();
                g_engine.boundaryAck = true;
                g_engine.cv.notify_all();
            }
            if (g_engine.drain && g_engine.q.empty()) {
                // User stopped; everything captured so far is now decoded. Release the
                // middleware after the drained words so the punctuation lands in order.
                // And wrap up. Feed half a second of silence and flush the partial chunk:
                // the tail of the last utterance completes and the last words come out
                // through the normal path. The engine is then reset: each session starts
                // on a clean decoder, so a previous session's trailing marks or a long
                // day's drift can never leak into the next sentence.
                {
                    std::vector<float> sil(8000, 0.0f);   // 500 ms at 16 kHz
                    g_engine.engine->Feed(sil.data(), sil.size());
                    g_engine.engine->Flush();
                    DeliverStreamDelta();
                }
                g_engine.engine->Reset();
                g_typed.clear();
                g_engine.cutTyped = 0;
                g_engine.drain = false;
                drainDone = true;
                drainPolish = g_engine.drainPolish;
                g_engine.drainPolish = false;
            } else if (g_engine.drain && GetTickCount64() > g_engine.drainUntil) {
                g_engine.drain = false;
                drainPolish = g_engine.drainPolish;
                g_engine.drainPolish = false;
                lk.unlock();
                Log(L"WARN", L"drain: deadline passed, the rest of the backlog is dropped");
                DropPendingAudio();
                lk.lock();
                // The decoder consumed some of a backlog that never finished arriving;
                // it is not a safe foundation for the next sentence either. Clean slate.
                if (g_engine.engine) {
                    g_engine.engine->Reset();
                    g_typed.clear();
                    g_engine.cutTyped = 0;
                }
                drainDone = true;
            }
            buf.assign(g_engine.q.begin(), g_engine.q.end());
            g_engine.q.clear();
        }
        // Buffer the whole queue, decode it in slices below.

        // Feed in small slices and test the endpoint after each one. Accepting the whole batch
        // and then resetting discards every sample past the endpoint point — and those samples
        // are the beginning of the next burst, so the user loses their first words. The loss is
        // bounded by the slice size instead: 1600 samples is 100 ms.
        size_t slice = (size_t)RegGetDword(L"SliceMs", 100) * 16;
        if (slice < 160) slice = 160;
        if (slice > 16000) slice = 16000;      // registry value is arbitrary: cap at 1 s
        size_t pos = 0;
        while (pos < buf.size()) {
            size_t n = (std::min)(slice, buf.size() - pos);
            size_t at = pos;
            // Recorded at the point of acceptance, so the file is exactly what the recogniser
            // received no matter which path produced it.
            {
                std::vector<short> pcm(n);
                for (size_t i = 0; i < n; ++i) {
                    float v = buf[pos + i];
                    if (v > 1.0f) v = 1.0f;
                    if (v < -1.0f) v = -1.0f;
                    pcm[i] = (short)(v * 32767.0f);
                }
                RecorderWrite(pcm.data(), (UINT32)n);
            }
            g_engine.engine->Feed(buf.data() + pos, n);
            pos += n;
            g_engine.samplesSinceCut += n;
            seg.Feed(buf.data() + at, n);

            DeliverStreamDelta();
            if (g_activePolishMode.load(std::memory_order_relaxed) == kPolishStream &&
                !drainDone && !g_engine.drain)
                AdvanceStreamPolish(seg.silenceRun >= 16000 ? 1 : 4, false);

            // The energy boundary closes a log segment. Nothing is reset, so nothing is dropped
            // and the next burst starts warm. Deliver first: the words just spoken must be typed
            // before the log line claims them.
            const wchar_t* why = L"";
            bool cut = seg.Decide((long)g_engine.samplesSinceCut, why);
            if (cut) { if (wcscmp(why, L"pause") == 0) cutByBoundary++; else cutByLong++; }

            if (cut) {
                DeliverStreamDelta();
                if (g_activePolishMode.load(std::memory_order_relaxed) == kPolishStream &&
                    !drainDone && !g_engine.drain)
                    AdvanceStreamPolish(1, false);
                if (g_typed.size() > cutTyped) {
                    std::string segText = g_typed.substr(cutTyped);
                    double secs = (double)g_engine.samplesSinceCut / 16000.0;
                    wchar_t b[48];
                    swprintf_s(b, L" (%.2fs, %s)", secs, why);
                    // Text only when the diagnostic switch is on; app.log never carries speech
                    // by default.
                    std::wstring head = L"utterance" + std::wstring(b) + L": ";
                    Log(L"INFO", LogTextEnabled()
                        ? head + Utf8ToWide(segText)
                        : head + std::to_wstring(segText.size()) + L" chars");
                    cutTyped = g_typed.size();
                }
                g_engine.samplesSinceCut = 0;
                seg.Restart();
            }
        }

        if (g_activePolishMode.load(std::memory_order_relaxed) == kPolishStream &&
            !drainDone && !g_engine.drain && g.state == kOn) {
            ULONGLONG lastD = g_lastStreamDeltaAt.load(std::memory_order_relaxed);
            if (lastD && GetTickCount64() - lastD >= 950)
                AdvanceStreamPolish(1, false);
        }

        if (drainDone) {
            const int drainMode = g_activePolishMode.load();
            if (drainMode == kPolishStream) {
                for (ULONGLONG w0 = GetTickCount64();
                     !punct::Ready() && g_polishLoading && !g_engine.stop && g.state != kOn &&
                     GetTickCount64() - w0 < 8000; ) {
                    Sleep(50);
                }
                if (AdvanceStreamPolish(0, true))
                    g_suitePolished = true;
                ResetStreamPolish();
                drainPolish = false;
            }
            // The drain is only over once the words are actually IN the document.
            // Wait (bounded) for the injector to finish - queue empty and nothing mid-SendInput -
            // then stop accepting drain-time injection and arm the polish pass, which rewrites
            // exactly what was delivered and so must see the tail too.
            ULONGLONG dl = GetTickCount64() + 3000;
            for (;;) {
                bool idle = false;
                { std::lock_guard<std::mutex> il(g_injectMu); idle = g_injectQ.empty(); }
                {
                    std::lock_guard<std::mutex> pl(g_polishMu);
                    if (idle && !g_delivering) break;
                }
                if (GetTickCount64() > dl) {
                    Log(L"WARN", L"drain: injector still busy, the tail may arrive late");
                    break;
                }
                Sleep(20);
            }
            if (drainMode != kPolishStream) {
                for (ULONGLONG pw = GetTickCount64() + 1500; g_probePending && GetTickCount64() < pw; )
                    Sleep(20);
                if (g_probePending) Log(L"WARN", L"polish: capability probe still running at stop; assuming speech mode");
                if (drainMode == kPolishPatch && !g_sessionPolish && TargetSupportsPolish(g.target)) {
                    g_sessionPolish = true;
                    Log(L"INFO", L"polish mode: punctuation model (capability re-checked once the mic closed)");
                }
                if (drainMode == kPolishPatch && g_sessionPolish) drainPolish = true;
                if (!g_sessionPolish && g_uttStarted) {
                    wchar_t last = 0;
                    { std::lock_guard<std::mutex> il(g_injectMu); last = g_lastInjected; }
                    if (ClosingPeriodOwed(g.target, last)) {
                        QueueInject(L".", false);
                        Log(L"INFO", L"session end: closing period added");
                        ULONGLONG pl = GetTickCount64() + 800;
                        for (;;) {
                            bool idle = false;
                            { std::lock_guard<std::mutex> il(g_injectMu); idle = g_injectQ.empty(); }
                            {
                                std::lock_guard<std::mutex> pl2(g_polishMu);
                                if (idle && !g_delivering) break;
                            }
                            if (GetTickCount64() > pl) {
                                Log(L"WARN", L"session end: closing period still queued at drain close");
                                break;
                            }
                            Sleep(20);
                        }
                    }
                }
            }
            g_drainActive = false;
            Log(L"INFO", L"drain: tail released after user stop");
            if (drainPolish) PostMessageW(g.hwnd, WM_APP_POLISH, 0, 0);
        }
    }

    Log(L"INFO", L"log segments: " + std::to_wstring(cutByBoundary) +
                 L" by silence, " + std::to_wstring(cutByLong) + L" by length; stream resets: 0");

    return 0;
}

static void UnloadEngine()
{
    StopEngine();
    if (g_engine.engine) {
        DestroyEngine();
        Log(L"INFO", L"engine unloaded");
    }
}

static void StartEngine()
{
    // Nothing may be reset while the engine is already running: the startup preload timer fires
    // 1.2 s after launch and would otherwise wipe audio a session has already queued, which is
    // exactly the first words the user spoke.
    if (g_engine.active) return;
    {
        std::lock_guard<std::mutex> lk(g_engine.mu);
        g_engine.stop = false;
        g_engine.drain = false;       // a drain from the last user-stop must not leak into this session
        g_engine.drainPolish = false;
        g_engine.q.clear();
    }
    g_drainActive = false;            // a new session never types the previous tail
    g_engine.active = true;
    RecorderOpen();
    g_engine.thread = CreateThread(nullptr, 0, EngineThread, nullptr, 0, nullptr);
    Log(L"INFO", L"engine thread started");
}

static void StopEngine()
{
    if (!g_engine.active) return;
    {
        std::lock_guard<std::mutex> lk(g_engine.mu);
        g_engine.stop = true;
    }
    g_drainActive = false;
    g_engine.cv.notify_all();
    if (g_engine.thread) {
        WaitForSingleObject(g_engine.thread, 15000);
        CloseHandle(g_engine.thread);
        g_engine.thread = nullptr;
    }
    g_engine.active = false;
    RecorderClose();
    Log(L"INFO", L"engine stopped");
}

// ---------------------------------------------------------------- self test

static bool ReadWav16kMono(const std::wstring& path, std::vector<float>& out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD size = GetFileSize(h, nullptr);
    std::vector<char> data(size);
    DWORD got = 0;
    BOOL ok = ReadFile(h, data.data(), size, &got, nullptr);
    CloseHandle(h);
    if (!ok || got < 44) return false;

    auto tag = [&](size_t p, const char* s) { return memcmp(data.data() + p, s, 4) == 0; };
    if (!tag(0, "RIFF") || !tag(8, "WAVE")) return false;

    size_t p = 12;
    int channels = 1, rate = 16000, bits = 16;
    size_t dataOff = 0, dataLen = 0;
    while (p + 8 <= got) {
        DWORD len = *(DWORD*)(data.data() + p + 4);
        if (tag(p, "fmt ")) {
            // channels/rate/bits sit at +10/+12/+22 inside the chunk: refuse a header
            // that is shorter than the fields being read from it.
            if (len < 16 || p + 8 + 16 > (size_t)got) return false;
            channels = *(short*)(data.data() + p + 10);
            rate     = *(int*)(data.data() + p + 12);
            bits     = *(short*)(data.data() + p + 22);
        } else if (tag(p, "data")) {
            dataOff = p + 8;
            // The declared length is a claim about the file, not a fact: a truncated
            // download or a crafted file can promise gigabytes. Trust only what was
            // actually read, so the sample loop can never walk off the buffer.
            size_t avail = (size_t)got - dataOff;
            dataLen = ((size_t)len < avail) ? (size_t)len : avail;
        }
        p += 8 + (size_t)len + (len & 1);
    }
    if (!dataOff || channels != 1 || rate != 16000 || bits != 16) return false;

    const short* s = (const short*)(data.data() + dataOff);
    size_t n = dataLen / 2;
    if (!n) return false;
    out.resize(n);
    for (size_t i = 0; i < n; ++i) out[i] = s[i] / 32768.0f;
    return true;
}

// Feeds a WAV through the same recogniser and endpointing used live, and logs the transcript.
static void RunSelfTest(const std::wstring& wav)
{
    std::vector<float> samples;
    if (!ReadWav16kMono(wav, samples)) {
        Log(L"ERROR", L"selftest: expected 16 kHz mono 16-bit WAV");
        return;
    }
    if (!CreateEngine()) {
        Log(L"ERROR", L"selftest: engine failed");
        return;
    }
    Log(L"INFO", L"selftest: " + std::to_wstring(samples.size() / 16000) + L" s of audio");

    // Mirror of the live engine loop: same slice size, same boundary detector, same delivery,
    // so replaying a recorded session here proves exactly what the injector would have received.
    Segmenter seg = Segmenter::FromRegistry();
    long fedSince = 0;
    size_t cutTyped = 0;
    size_t pos = 0;
    while (pos < samples.size()) {
        size_t chunk = (size_t)RegGetDword(L"ChunkMs", 100) * 16;
        if (chunk < 160) chunk = 160;
        if (chunk > 16000) chunk = 16000;      // registry value is arbitrary: cap at 1 s
        size_t n = (std::min)(chunk, samples.size() - pos);
        size_t at = pos;
        g_engine.engine->Feed(samples.data() + pos, n);
        pos += n;
        seg.Feed(samples.data() + at, n);
        fedSince += (long)n;

        const wchar_t* why = L"";
        bool cut = seg.Decide(fedSince, why);
        if (cut) {
            if (g_engine.engine->text.size() > cutTyped) {   // continuous engine: new part only
                Log(L"INFO", L"selftest segment [" + std::wstring(why) + L"]: " +
                    Utf8ToWide(g_engine.engine->text.substr(cutTyped)));
                cutTyped = g_engine.engine->text.size();
            }
            seg.Restart();
            fedSince = 0;
        }
    }
    g_engine.engine->Flush();
    if (!g_engine.engine->text.empty())
        Log(L"INFO", L"selftest final: " + Utf8ToWide(g_engine.engine->text));
    DestroyEngine();
    Log(L"INFO", L"selftest: done");
}


// ---------------------------------------------------------------- live-path self test

static std::vector<float> g_feeder;

static DWORD WINAPI FeederThread(LPVOID)
{
    size_t pos = 0;
    while (pos < g_feeder.size()) {
        size_t n = (std::min)((size_t)3200, g_feeder.size() - pos);
        {
            std::lock_guard<std::mutex> lk(g_engine.mu);
            for (size_t i = 0; i < n; ++i) g_engine.q.push_back(g_feeder[pos + i]);
            g_engine.cv.notify_one();
        }
        pos += n;
        Sleep(200);            // 200 ms of audio per 200 ms: real-time pacing
    }
    if (g_suiteStop) {
        // The suite wants the stop path, because that is where polishing happens: let the last
        // segment be injected, then stop the way the hotkey would.
        Sleep(1500);
        PostMessageW(g.hwnd, WM_APP_SUITE_STOP, 0, 0);
        return 0;              // WM_APP_SUITE_CHECK closes the window once it has judged
    }
    Sleep(4000);               // let endpointing finalise and inject
    PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
    return 0;
}


// ---------------------------------------------------------------- injector
//
// Injection never runs on the UI thread: SendInput blocks when the target's input queue
// stalls (a window storm, a hung app), and a blocked UI thread freezes the tray, the meter
// and any installed low-level keyboard hook — which stalls input system-wide. A dedicated
// thread absorbs that, and the queue is bounded so a stalled target cannot grow memory.

// g_injectQ / g_injectMu are declared above, before EngineThread.


static bool ProcessImageIs(HWND h, const wchar_t* name)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t path[MAX_PATH]{};
    DWORD n = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(p, 0, path, &n) != 0;
    CloseHandle(p);
    if (!ok) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    return !_wcsicmp(base, name);
}

// The desktop itself. It is a real place to click, so it ends dictation, but it is never a target.
static bool IsDesktopWindow(HWND h)
{
    if (!h) return false;
    wchar_t cls[64]{};
    GetClassNameW(h, cls, 64);
    return !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW");
}

// The taskbar, its flyouts and Tiro's own windows. Focus moving to one of these is not the user
// leaving their document — it is how they reach Tiro.
//
// Matching class names alone is not enough: the Windows 11 overflow flyout and task view use
// classes that change between builds, and a miss here pins the flyout as the dictation target
// and stops dictation the moment the user clicks back into their document. So anything owned by
// explorer.exe counts, except real folder windows, which are legitimate targets.
static bool IsTraySurface(HWND h)
{
    if (!h) return true;
    if (h == g.hwnd || h == g_eye.hwnd || h == g_notify.hwnd) return true;
    if (IsDesktopWindow(h)) return false;        // clicking the desktop IS leaving the document
    wchar_t cls[64]{};
    GetClassNameW(h, cls, 64);
    if (!wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd") ||
        !wcscmp(cls, L"NotifyIconOverflowWindow") || !wcscmp(cls, L"Windows.UI.Core.CoreWindow") ||
        !wcscmp(cls, L"XamlExplorerHostIslandWindow") || !wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland"))
        return true;
    if (!wcscmp(cls, L"CabinetWClass") || !wcscmp(cls, L"ExploreWClass"))
        return false;                            // a File Explorer folder window is a real target
    return ProcessImageIs(h, L"explorer.exe");   // task view, search, flyouts, shell chrome
}

static bool IsShellWindow(HWND h)
{
    return IsTraySurface(h) || IsDesktopWindow(h);
}

// Runs four times a second from the message loop. It remembers the last real application window
// (so turning dictation on from the tray pins the application, not the shell) and notices when
// focus leaves the pinned target. Polling rather than SetWinEventHook: an out-of-context hook
// installed from a tray-only process is not reliably delivered, and a stale lastApp silently
// pins the wrong window.
static std::wstring FgProcessName(HWND h)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid) return L"?";
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"pid " + std::to_wstring(pid);
    wchar_t path[MAX_PATH]{}; DWORD n = MAX_PATH;
    std::wstring r = QueryFullProcessImageNameW(p, 0, path, &n) ? wcsrchr(path, L'\\') + 1 : L"?";
    CloseHandle(p);
    return r;
}

static bool IsTargetOrOwned(HWND target, HWND fg)
{
    if (!target || !fg) return false;
    return fg == target || IsChild(target, fg) || GetWindow(fg, GW_OWNER) == target;
}

static void WatchForeground()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    if (!IsShellWindow(fg)) g.lastApp = fg;          // the desktop is never a dictation target

    if (g.state != kOn || !g.target) return;

    if (IsTargetOrOwned(g.target, fg)) {
        g.targetFocused = true;
        return;
    }

    // Reaching for the tray is how the user turns dictation off, so it counts as leaving the
    // document — but only once the document has actually had focus, and never in the instant
    // after turning on, while the tray flyout is still closing.
    if (IsTraySurface(fg)) {
        if (!g.targetFocused) return;
        if (GetTickCount64() - g.onAt < 800) return;
        // Deliberately no softer path here, including for the shell's own surfaces. A version of
        // this paused typing (without buffering) while a tray surface held the foreground and
        // stopped only after SoftLossMs; it was verified working, and it was rejected on UX
        // grounds: a user mid-flow cannot tell that a few words were quietly skipped, so pausing
        // loses text invisibly. One rule with no exceptions - focus moves, dictation stops, the
        // notification says so - is teachable. This does mean Explorer's tray-overflow notice
        // (~2 s after an app's first tray icon in a session) stops the first dictation after a
        // reboot; accepted, because the notification explains it.
    }

    wchar_t cls[64]{};
    GetClassNameW(fg, cls, 64);
    Log(L"INFO", std::wstring(L"focus left the target window (now: ") + cls +
                 L", " + FgProcessName(fg) + L")");
    PostMessageW(g.hwnd, WM_APP_FOCUS_LOST, 0, 0);
}

static void InstallForegroundHook()
{
    WatchForeground();                                // seed lastApp
    SetTimer(g.hwnd, IDT_WATCH, 250, nullptr);
}

static HWND PickTarget()
{
    HWND fg = GetForegroundWindow();
    if (!IsShellWindow(fg)) return fg;      // toggled from the app itself
    return g.lastApp;                       // toggled from the tray: use the last real window
}

static void SendUnicode(const std::wstring& text, int gapMs = 0)
{
    if (text.empty()) return;
    if (gapMs == 0 && text.size() > 1) {
        size_t pos = 0;
        while (pos < text.size()) {
            const size_t chunk = (std::min)(text.size() - pos, (size_t)48);
            std::vector<INPUT> ins;
            ins.reserve(chunk * 2);
            for (size_t i = 0; i < chunk; ++i) {
                INPUT kd{};
                kd.type = INPUT_KEYBOARD;
                kd.ki.wScan = text[pos + i];
                kd.ki.dwFlags = KEYEVENTF_UNICODE;
                INPUT ku = kd;
                ku.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
                ins.push_back(kd);
                ins.push_back(ku);
            }
            SendInput((UINT)ins.size(), ins.data(), sizeof(INPUT));
            pos += chunk;
            if (pos < text.size()) Sleep(2);
        }
        return;
    }
    for (wchar_t ch : text) {
        INPUT in[2]{};
        in[0].type = INPUT_KEYBOARD;
        in[0].ki.wScan = ch;
        in[0].ki.dwFlags = KEYEVENTF_UNICODE;
        in[1] = in[0];
        in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
        if (gapMs) Sleep((DWORD)gapMs);
    }
}

static bool TargetHasFocus()
{
    if (!g.target || !IsWindow(g.target)) return false;
    return IsTargetOrOwned(g.target, GetForegroundWindow());
}

// Text is typed only into the pinned window, and only while it still has focus. There is no
// holding area: if the target is not focused the segment is discarded, because dictation has
// already stopped and nothing should be typed into a window the user has moved away from.
static void Deliver(const std::wstring& text)
{
    if (!g.target || !IsWindow(g.target)) {
        Log(L"WARN", L"inject: target window is gone, discarding");
        return;
    }
    if (!TargetHasFocus()) {
        Log(L"WARN", L"inject: target lost focus, discarding segment");
        return;
    }
    { std::unique_lock<std::mutex> lk(g_polishMu); g_delivering = true; }
    SendUnicode(text);
    {
        std::unique_lock<std::mutex> lk(g_polishMu);
        g_sessionText += text;              // the replacement pass deletes exactly this back
        g_delivering = false;
    }
    g_lastDeliverDoneAt = GetTickCount64();
    g_polishCv.notify_all();
}

// The stop hotkey races the last keystrokes: while Ctrl/Alt/Shift/Win are logically
// held, the OS reinterprets injected characters as shortcut attempts - Word eats them
// silently, AltGr-flavoured layouts translate them into other characters. Any text
// typed near a hotkey press must therefore wait for the modifiers to come up. When
// nothing is held (almost always) this returns on the first check.
static void WaitForModifierRelease()
{
    static const int mods[] = { VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN };
    ULONGLONG t0 = GetTickCount64();
    bool held = false;
    for (;;) {
        held = false;
        for (int m : mods)
            if (GetAsyncKeyState(m) & 0x8000) { held = true; break; }
        if (!held || GetTickCount64() - t0 > 1500) break;
        Sleep(10);
    }
    if (held) Log(L"WARN", L"inject: modifier still held after 1.5s, typing anyway");
}

static DWORD WINAPI InjectorThread(LPVOID)
{
    for (;;) {
        std::wstring text;
        {
            std::unique_lock<std::mutex> lk(g_injectMu);
            g_injectCv.wait(lk, [] { return g_injectStop || !g_injectQ.empty(); });
            if (g_injectStop) return 0;
            text = g_injectQ.front();
            g_injectQ.pop_front();
        }
        const bool draining = g_drainActive && g.state != kOn;
        if (g.state != kOn && !draining) continue;   // never type into a window after dictation stopped
        if (!g.target || !IsWindow(g.target)) {
            Log(L"WARN", L"inject: target window is gone, discarding");
            continue;
        }
        // Keystrokes go to whatever is front at the instant of typing, so the target must be
        // front. While draining, a tray stop has already moved focus to the shell: take focus
        // back for the tail - the same allowed path TurnOn uses. If focus went to a real other
        // window, the user meant to leave it, so the tail is dropped rather than typed there.
        HWND ifg = GetForegroundWindow();
        if (!IsTargetOrOwned(g.target, ifg)) {
            if (!draining || !IsShellWindow(ifg)) {
                Log(L"WARN", L"injection skipped: target window is not foreground");
                continue;
            }
            SetForegroundWindow(g.target);
            Sleep(60);
            ifg = GetForegroundWindow();
            if (!IsTargetOrOwned(g.target, ifg)) {
                Log(L"WARN", L"inject: could not return focus for the tail, discarding");
                continue;
            }
            Log(L"INFO", L"inject: focus returned to the target for the drained tail");
        }
        WaitForModifierRelease();   // the tail must land as text, never as shortcuts
        ULONGLONG t0 = GetTickCount64();
        Deliver(text);
        ULONGLONG dt = GetTickCount64() - t0;
        if (dt > 1000) Log(L"WARN", L"inject: " + std::to_wstring(dt) + L" ms to deliver a segment");
    }
}

static void StartInjector()
{
    if (g_injectThread) return;
    g_injectStop = false;
    g_injectThread = CreateThread(nullptr, 0, InjectorThread, nullptr, 0, nullptr);
}

// One space between segments is a delimiter, not formatting: nothing is added
// inside a segment, nothing at the start of a session, and nothing if a piece
// already begins or the last one ended with whitespace. The speech model's own
// punctuation flows through untouched in every mode - see QueueInject.

static void QueueInject(const std::wstring& text, bool sep)
{
    if (text.empty()) return;
    std::wstring out = text;
    if (!g_uttStarted) {
        // The decoder stream runs on across sessions; the '.' that finally closes
        // the previous utterance frequently arrives as this session's first token.
        // Tiro already put that sentence's period in at stop, so a leading dot is
        // a duplicate of the mark sitting in the document - drop it, keep one
        // space so the seam stays readable. A new sentence never legitimately
        // starts with '.', so this cannot eat anything the user meant.
        if (g_docTail == L'.' || g_docTail == L'!' || g_docTail == L'?') {
            std::wstring kept;
            size_t i = 0;
            for (; i < out.size(); ++i) {
                if (out[i] != L'.' && !iswspace(out[i])) break;
                if (iswspace(out[i]) && kept.empty()) kept.push_back(L' ');
            }
            kept += out.substr(i);
            if (kept.empty()) return;   // the chunk was only the previous session's mark
            out.swap(kept);
        }
        // Speech-mode contract, one sentence per session: because Tiro closes
        // every session with a period (see the drain end), it also opens one.
        // Capitalize the first letter the session types, whatever Nemotron sent;
        // when the target takes the rewrite path, the polished form simply
        // repeats what is already there.
        for (wchar_t& ch : out)
            if (iswalpha(ch)) { ch = (wchar_t)towupper(ch); break; }
    }
    {
        std::lock_guard<std::mutex> lk(g_injectMu);
        bool needSpace = sep && g_lastInjected != 0 && !iswspace(g_lastInjected) && !iswspace(text[0]);
        if (needSpace) out.insert(out.begin(), L' ');
        g_lastInjected = out.back();
        g_docTail = out.back();
        if (g_injectQ.size() >= 16) {
            g_injectQ.pop_front();
            Log(L"WARN", L"inject: queue full, dropped the oldest segment");
        }
        g_injectQ.push_back(out);
        // What the app decided to type. The words themselves are logged only when the
        // LogText diagnostic switch is on; by default only the length appears, so app.log
        // never contains speech.
        Log(L"INFO", LogTextEnabled()
            ? std::wstring(L"inject: ") + out
            : L"inject: " + std::to_wstring(out.size()) + L" chars");
    }
    g_injectCv.notify_one();
}

static void ClearInjectQueue()
{
    std::lock_guard<std::mutex> lk(g_injectMu);
    g_injectQ.clear();
    g_lastInjected = 0;
}

// ---------------------------------------------------------------- tray

static void UpdateTray()
{
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g.hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = g.icon[g.state];
    const wchar_t* tip = (g.state == kOn) ? L"Tiro - listening"
                       : (g.state == kOff) ? L"Tiro - off"
                                           : L"Tiro - starting";
    wcscpy_s(nid.szTip, tip);

    if (g.trayAdded) {
        if (!Shell_NotifyIconW(NIM_MODIFY, &nid))
            Log(L"WARN", L"Shell_NotifyIcon(NIM_MODIFY) failed");
    } else if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        g.trayAdded = true;
    } else {
        Log(L"ERROR", L"Shell_NotifyIcon(NIM_ADD) failed - tray icon not created");
    }
}

static void SetState(int s)
{
    g.state = s;
    // The status pop-up belongs to the On state only. Hiding it here means no exit path can
    // forget: dialogs, device loss, focus loss and the user toggle all pass through SetState.
    if (s != kOn) HideEyeball();
    UpdateTray();
    if (s == kOn) SetTimer(g.hwnd, IDT_METER, 100, nullptr);
    else          KillTimer(g.hwnd, IDT_METER);
}

// ---------------------------------------------------------------- about dialog

static std::wstring AboutText()
{
    // The versions the loaded engine itself reports, not a compile-time constant.
    auto widen = [](const char* s) {
        std::wstring w;
        if (s) { int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0); w.resize(n ? n - 1 : 0);
                 MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n); }
        return w; };
    const std::wstring ortVer = widen(OrtGetApiBase()->GetVersionString());
    wchar_t buf[1600];
    swprintf_s(buf,
        L"%s %s (%s)\r\n\r\n"
        L"Author:     Piyush Raizada\r\n"
        L"Vibe coded with Hermes Agent (Nous Research), Qwen/Qwen3.8-Flash-Next,\r\n"
        L"deepseek-ai/DeepSeek-V4.1-Flash-1017 and Gemini 4 Carbon\r\n\r\n"
        L"Log file:\r\n%s\r\n\r\n"
        L"Speech model:       NVIDIA Nemotron \u2014 NVIDIA Open Model License\r\n"
        L"Punctuation model:  Horizon Labs \u2014 Apache License 2.0 (included)\r\n"
        L"Speech engine:      Nemotron streaming transducer, direct ONNX Runtime\r\n"
        L"Inference runtime:  ONNX Runtime %s \u2014 MIT License (statically linked)\r\n\r\n"
        L"Full licence texts in LICENSE.txt and NOTICE.txt beside the executable.",
        kAppName, kAppVersion, TIRO_GIT_HASH,
        LogPath().c_str(),
        ortVer.c_str());
    return buf;
}

static void CopyToClipboard(HWND owner, const std::wstring& text)
{
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (h) {
        void* p = GlobalLock(h);
        if (p) { memcpy(p, text.c_str(), bytes); GlobalUnlock(h); SetClipboardData(CF_UNICODETEXT, h); }
    }
    CloseClipboard();
}

static INT_PTR CALLBACK AboutProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    UNREFERENCED_PARAMETER(lp);
    switch (msg) {
    case WM_INITDIALOG:
        SetDlgItemTextW(dlg, IDC_ABOUT_TEXT, AboutText().c_str());
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_COPY) {
            CopyToClipboard(dlg, AboutText());
            SetDlgItemTextW(dlg, IDC_COPY, L"Copied");
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        break;
    }
    return FALSE;
}

// ---------------------------------------------------------------- hotkey dialog

static std::wstring KeyName(UINT vk)
{
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, (wchar_t)vk);
    if (vk >= '0' && vk <= '9') return std::wstring(1, (wchar_t)vk);
    if (vk >= VK_F1 && vk <= VK_F12) {
        wchar_t b[8];
        swprintf_s(b, L"F%u", vk - VK_F1 + 1);
        return b;
    }
    switch (vk) {
    case VK_SPACE:  return L"Space";
    case VK_RETURN: return L"Enter";
    case VK_TAB:    return L"Tab";
    case VK_ESCAPE: return L"Esc";
    case VK_LEFT:   return L"Left";
    case VK_RIGHT:  return L"Right";
    case VK_UP:     return L"Up";
    case VK_DOWN:   return L"Down";
    case VK_OEM_3:  return L"`";
    case VK_OEM_MINUS: return L"-";
    case VK_OEM_PLUS:  return L"=";
    default: break;
    }
    return L"?";
}

static std::wstring ComboText(UINT mods, UINT vk)
{
    if (!vk) return L"(none)";
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT)     s += L"Alt+";
    if (mods & MOD_SHIFT)   s += L"Shift+";
    if (mods & MOD_WIN)     s += L"Win+";
    s += KeyName(vk);
    return s;
}

struct HotkeyCtx { UINT mods = 0, vk = 0; };

// Records a captured combination into the dialog. Shared by the capture control.
static void ApplyCapture(HWND dlg, HotkeyCtx* ctx, UINT vk)
{
    UINT mods = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
    if (GetKeyState(VK_SHIFT)   & 0x8000) mods |= MOD_SHIFT;
    if (GetKeyState(VK_MENU)    & 0x8000) mods |= MOD_ALT;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;

    ctx->mods = mods;
    ctx->vk = vk;
    SetDlgItemTextW(dlg, IDC_HOTKEY_CAPTURE, ComboText(mods, vk).c_str());
    SetDlgItemTextW(dlg, IDC_HOTKEY_ERROR,
                    mods ? L"Press OK to apply this shortcut."
                         : L"A shortcut needs at least one modifier.");
}

// The keystrokes land on this control, so it must swallow them - otherwise the system
// beeps on every key and nothing is captured.
static LRESULT CALLBACK CaptureProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                    UINT_PTR id, DWORD_PTR ref)
{
    UNREFERENCED_PARAMETER(id);
    auto* ctx = (HotkeyCtx*)ref;
    HWND dlg = GetParent(hwnd);

    switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        UINT vk = (UINT)wp;
        if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU ||
            vk == VK_LWIN || vk == VK_RWIN)
            return 0;
        if (vk == VK_ESCAPE) {
            PostMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
            return 0;
        }
        ApplyCapture(dlg, ctx, vk);
        return 0;
    }
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static INT_PTR CALLBACK HotkeyProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    auto* ctx = (HotkeyCtx*)GetWindowLongPtrW(dlg, GWLP_USERDATA);
    switch (msg) {
    case WM_INITDIALOG:
        ctx = (HotkeyCtx*)lp;
        SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)ctx);
        SetDlgItemTextW(dlg, IDC_HOTKEY_CURRENT, ComboText(g.hkMods, g.hkVk).c_str());
        SetDlgItemTextW(dlg, IDC_HOTKEY_CAPTURE, L"(waiting)");
        SetWindowSubclass(GetDlgItem(dlg, IDC_HOTKEY_CAPTURE), CaptureProc, 1, (DWORD_PTR)ctx);
        // Release the global hotkey, otherwise the shell swallows the very combination the user is
        // trying to type - and toggles dictation behind the dialog while they do it.
        UnregisterHotKey(g.hwnd, HOTKEY_TOGGLE);
        SetFocus(GetDlgItem(dlg, IDC_HOTKEY_CAPTURE));
        return FALSE;

    case WM_DESTROY:
        RemoveWindowSubclass(GetDlgItem(dlg, IDC_HOTKEY_CAPTURE), CaptureProc, 1);
        UnregisterHotKey(g.hwnd, HOTKEY_TOGGLE);
        if (g.hkVk) RegisterHotKey(g.hwnd, HOTKEY_TOGGLE, g.hkMods | MOD_NOREPEAT, g.hkVk);
        return TRUE;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDOK:
            if (!ctx->vk) {
                SetDlgItemTextW(dlg, IDC_HOTKEY_ERROR, L"Press a combination first.");
                return TRUE;
            }
            if (!ctx->mods) {
                SetDlgItemTextW(dlg, IDC_HOTKEY_ERROR, L"A shortcut needs at least one modifier.");
                return TRUE;
            }
            if (!RegisterHotKey(g.hwnd, HOTKEY_TEST, ctx->mods | MOD_NOREPEAT, ctx->vk)) {
                SetDlgItemTextW(dlg, IDC_HOTKEY_ERROR, L"That shortcut is already in use.");
                return TRUE;
            }
            UnregisterHotKey(g.hwnd, HOTKEY_TEST);
            UnregisterHotKey(g.hwnd, HOTKEY_TOGGLE);
            if (RegisterHotKey(g.hwnd, HOTKEY_TOGGLE, ctx->mods | MOD_NOREPEAT, ctx->vk)) {
                g.hkMods = ctx->mods;
                g.hkVk = ctx->vk;
                RegSetDword(L"HotkeyMods", g.hkMods);
                RegSetDword(L"HotkeyVk", g.hkVk);
                Log(L"INFO", L"hotkey changed to " + ComboText(g.hkMods, g.hkVk));
            }
            EndDialog(dlg, IDOK);
            return TRUE;

        case IDC_CLEAR:
            UnregisterHotKey(g.hwnd, HOTKEY_TOGGLE);
            g.hkMods = 0;
            g.hkVk = 0;
            RegSetDword(L"HotkeyMods", 0);
            RegSetDword(L"HotkeyVk", 0);
            Log(L"INFO", L"hotkey cleared");
            EndDialog(dlg, IDOK);
            return TRUE;

        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

// ---------------------------------------------------------------- commands

static void PolishLog(const wchar_t* m) { Log(L"INFO", m); }

static PolishMode ReadRegistryPolishMode()
{
    if (RegGetDword(L"Polish", 0) == 0) return kPolishOff;
    return (RegGetDword(L"PolishStyle", 0) == 1) ? kPolishStream : kPolishPatch;
}

static DWORD WINAPI PolishInitThread(LPVOID)
{
    int t = (int)RegGetDword(L"PolishThreads", 1);
    if (!punct::Init(ExeDir() + L"\\models\\punctuation", PolishLog, t)) {
        Log(L"INFO", L"polish disabled: models\\punctuation missing or unreadable");
        // The punctuation model ships in the zip since 1.4.0, so this means the
        // folder was deleted or the app was unzipped incompletely. A user who opted
        // in must hear why nothing changed instead of watching the rewrite silently
        // never happen.
        if (g.hwnd) PostMessageW(g.hwnd, WM_APP_POLISH_MISSING, 0, 0);
    }
    g_polishLoading = false;
    g_polishCv.notify_all();
    return 0;
}

static void EnsurePolishInit()
{
    bool expected = false;
    if (g_polishInitStarted.compare_exchange_strong(expected, true)) {
        g_polishLoading = true;
        HANDLE pth = CreateThread(nullptr, 0, PolishInitThread, nullptr, 0, nullptr);
        if (pth) CloseHandle(pth);
        else { g_polishLoading = false; g_polishInitStarted = false; }
    }
}

// ---- Span selection helper ---------------------------------------------------
static HWND FocusedEditOf(HWND target)
{
    HWND fg = GetForegroundWindow();
    if (!fg) return nullptr;
    if (!IsTargetOrOwned(target, fg)) return nullptr;   // focus left
    DWORD tid = GetWindowThreadProcessId(fg, nullptr);
    GUITHREADINFO gi = { sizeof(gi) };
    if (GetGUIThreadInfo(tid, &gi) && gi.hwndFocus) return gi.hwndFocus;
    return fg;
}

// ---- One-shot replace for Win32 EDIT / RichEdit -----------------------------
// EM_EXSETSEL + EM_REPLACESEL replaces the dictated span inside the control's
// own thread in two back-to-back messages: no clipboard borrow, no key
// injection. Because the set-select and replace are queued together, the
// control never has to paint the intermediate selection - the user sees raw
// text become polished text in one update.

// ---- Span read-back ---------------------------------------------------------
// Reads exactly [cp - n, cp) back out of the control, so a rewrite can prove the span it
// is about to replace is still the text Tiro typed. Each class gets the message that
// actually works on it - measured, not assumed: a RichEdit counts a line break as ONE
// character position but returns CRLF from WM_GETTEXT, so a whole-document read is
// offset by one per line break (EM_GETTEXTRANGE returns the exact range); a classic
// EDIT keeps CRLF in its buffer, lines up with EM_GETSEL, and does not answer
// EM_GETTEXTRANGE at all.
static bool ReadSpanBack(HWND ed, bool rich, LONG cpMin, size_t n, std::wstring& out)
{
    if (!n || n > 1000000u) return false;                 // nothing sane to verify
    out.assign(n, L'\0');
    if (rich) {
        TEXTRANGE tr{};
        tr.chrg.cpMin = cpMin - (LONG)n;
        tr.chrg.cpMax = cpMin;
        tr.lpstrText  = out.data();
        DWORD_PTR copied = 0;
        if (!SendMessageTimeoutW(ed, EM_GETTEXTRANGE, 0, (LPARAM)&tr, SMTO_ABORTIFHUNG, 300, &copied))
            return false;
        return copied == (DWORD_PTR)n;
    }
    DWORD_PTR len = 0;
    if (!SendMessageTimeoutW(ed, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, 200, &len)) return false;
    if (len > 2000000u || (DWORD_PTR)cpMin > len) return false;
    std::wstring all((size_t)len + 1, L'\0');
    DWORD_PTR got = 0;
    if (!SendMessageTimeoutW(ed, WM_GETTEXT, (WPARAM)(len + 1), (LPARAM)all.data(),
                             SMTO_ABORTIFHUNG, 500, &got))
        return false;
    if (got < (DWORD_PTR)cpMin) return false;
    out.assign(all, (size_t)cpMin - n, n);
    return true;
}

// ---- One-shot replace, Win32 EDIT / RichEdit --------------------------------
// Returns false for any control that is not a classic edit window, for a live
// foreign selection, when the caret has moved away from the dictated span, or when
// the target is hung; the text is then left as typed.
static bool RewriteViaReplaceSel(HWND target, const std::wstring& raw, const std::wstring& polished)
{
    const size_t nchars = raw.size();
    if (g_polishCancel) return false;
    if (!IsWindow(target) || raw.empty()) return false;
    HWND ed = FocusedEditOf(target);
    if (!ed) return false;
    wchar_t cls[40] = {};
    if (!GetClassNameW(ed, cls, 40)) return false;
    for (size_t i = 0; cls[i]; ++i)
        if (cls[i] >= L'A' && cls[i] <= L'Z') cls[i] = wchar_t(cls[i] - L'A' + L'a');
    // RichEditD2DPT: the D2D-rendered editor hosting Windows 11's Store Notepad.
    // It passes class checks like a RichEdit but refuses the replace messages -
    // and corrupts injected keystrokes outright. Never rewrite through it.
    if (wcsstr(cls, L"d2dpt")) return false;
    const bool rich = wcsstr(cls, L"richedit") != nullptr;
    const bool edit = !rich && wcscmp(cls, L"edit") == 0;
    if (!rich && !edit) return false;
    if (rich) {
        CHARRANGE cr = {};
        if (!SendMessageTimeoutW(ed, EM_EXGETSEL, 0, (LPARAM)&cr, SMTO_ABORTIFHUNG, 200, nullptr)) return false;
        if (cr.cpMin != cr.cpMax || cr.cpMin < 0 || (size_t)cr.cpMin < nchars) return false;
        // The caret must sit where the dictation left it AND the characters behind it
        // must still be the ones Tiro typed. Without this second test a click into
        // another part of the same document during the rewrite would make the
        // "dictated span" somebody else's paragraph.
        std::wstring seen;
        if (!ReadSpanBack(ed, true, cr.cpMin, nchars, seen) || seen != raw) {
            Log(L"WARN", L"polish: the span behind the caret is not the dictated text; left as typed");
            return false;
        }
        CHARRANGE sel = { cr.cpMin - (LONG)nchars, cr.cpMin };
        DWORD_PTR r = 0;
        // Suspend redraw so the set-select never paints: the control draws once,
        // showing the polished text. Redraw is always re-enabled below.
        SendMessageTimeoutW(ed, WM_SETREDRAW, FALSE, 0, SMTO_ABORTIFHUNG, 200, nullptr);
        BOOL setOk = (SendMessageTimeoutW(ed, EM_EXSETSEL, 0, (LPARAM)&sel, SMTO_ABORTIFHUNG, 200, &r) != 0) && r;
        BOOL repOk = FALSE;
        if (setOk)
            repOk = SendMessageTimeoutW(ed, EM_REPLACESEL, FALSE, (LPARAM)polished.c_str(),
                                        SMTO_ABORTIFHUNG, 1000, nullptr) != 0;
        SendMessageTimeoutW(ed, WM_SETREDRAW, TRUE, 0, SMTO_ABORTIFHUNG, 200, nullptr);
        RedrawWindow(ed, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        return repOk != FALSE;
    }
    DWORD sel = 0;
    if (!SendMessageTimeoutW(ed, EM_GETSEL, 0, (LPARAM)&sel, SMTO_ABORTIFHUNG, 200, nullptr)) return false;
    DWORD start = LOWORD(sel), end = HIWORD(sel);
    if (start != end || (size_t)start < nchars) return false;
    std::wstring seen;
    if (!ReadSpanBack(ed, false, (LONG)start, nchars, seen) || seen != raw) {
        Log(L"WARN", L"polish: the span behind the caret is not the dictated text; left as typed");
        return false;
    }
    SendMessageTimeoutW(ed, WM_SETREDRAW, FALSE, 0, SMTO_ABORTIFHUNG, 200, nullptr);
    BOOL setOk = SendMessageTimeoutW(ed, EM_SETSEL, start - (UINT)nchars, (LPARAM)start, SMTO_ABORTIFHUNG, 200, nullptr) != 0;
    BOOL repOk = FALSE;
    if (setOk)
        repOk = SendMessageTimeoutW(ed, EM_REPLACESEL, FALSE, (LPARAM)polished.c_str(),
                                    SMTO_ABORTIFHUNG, 1000, nullptr) != 0;
    SendMessageTimeoutW(ed, WM_SETREDRAW, TRUE, 0, SMTO_ABORTIFHUNG, 200, nullptr);
    RedrawWindow(ed, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    return repOk != FALSE;
}

// ---- UIA helpers & apartment-safe client ------------------------------------
// Background workers live in the persistent MTA; diagnostic switches and suite
// timers may run on the STA UI thread. Keep one CUIAutomation instance per
// apartment so a call never crosses COM apartments without marshaling.
static IUIAutomation* UiaSingleton()
{
    static std::mutex mu;
    static IUIAutomation* mtaUia = nullptr;
    static IUIAutomation* staUia = nullptr;
    HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool onSta = (ci == RPC_E_CHANGED_MODE);
    std::lock_guard<std::mutex> lk(mu);
    IUIAutomation*& slot = onSta ? staUia : mtaUia;
    if (!slot) {
        CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&slot));
    }
    if (SUCCEEDED(ci)) CoUninitialize();   // CoIncrementMTAUsage keeps the MTA alive
    return slot;
}

// Does the focused element belong to this window? Compare native handles, and let an
// element that reports no handle through (a Chromium control in a composition does)
// rather than refusing on a missing detail.
static bool ElementInTop(HWND target, IUIAutomationElement* el)
{
    if (!el) return false;
    UIA_HWND hh = 0;
    if (FAILED(el->get_CurrentNativeWindowHandle(&hh)) || !hh) return true;
    HWND eh = (HWND)(INT_PTR)hh;
    return IsTargetOrOwned(target, eh) || IsChild(eh, target);
}

static std::wstring UiaClassName(IUIAutomationElement* el)
{
    std::wstring out;
    if (!el) return out;
    BSTR b = nullptr;
    if (SUCCEEDED(el->get_CurrentClassName(&b)) && b) { out = b; SysFreeString(b); }
    return out;
}

static std::wstring UiaName(IUIAutomationElement* el)
{
    std::wstring out;
    if (!el) return out;
    BSTR b = nullptr;
    if (SUCCEEDED(el->get_CurrentName(&b)) && b) { out = b; SysFreeString(b); }
    return out;
}

static std::wstring LowerCopy(const std::wstring& s)
{
    std::wstring o = s;
    for (wchar_t& c : o) if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
    return o;
}

// Terminal helper textareas (xterm.js in VS Code's integrated terminal) forward keys
// straight to a PTY and clear their value after every keystroke: they are write-only
// sinks, never editable documents.
static bool IsTerminalSinkClass(const std::wstring& cls)
{
    std::wstring lc = LowerCopy(cls);
    return lc.find(L"xterm") != std::wstring::npos;
}

// Rich-text and EditContext surfaces advertise a writable UIA ValuePattern in Chromium,
// yet either ignore SetValue completely (Monaco's native-edit-context, CKEditor in Teams)
// or would flatten rich formatting (@mentions, links) if whole-value SetValue landed.
// Skip whole-value SetValue on them in 0 ms and go straight to span retype.
static bool IsNonValueSurfaceClass(const std::wstring& cls)
{
    if (cls.empty()) return false;
    std::wstring lc = LowerCopy(cls);
    return lc.find(L"native-edit-context") != std::wstring::npos ||
           lc.find(L"ck-editor") != std::wstring::npos ||
           lc.find(L"ck-content") != std::wstring::npos ||
           lc.find(L"prosemirror") != std::wstring::npos ||
           lc.find(L"rooster") != std::wstring::npos ||
           lc.find(L"fui-") != std::wstring::npos ||
           lc.find(L"ql-editor") != std::wstring::npos ||
           lc.find(L"lexical") != std::wstring::npos ||
           lc.find(L"drafteditor") != std::wstring::npos ||
           lc.find(L"xterm") != std::wstring::npos;
}

static std::mutex g_swallowedValMu;
static std::deque<HWND> g_swallowedValHwnds;

static void RememberSwallowedValueHwnd(HWND h)
{
    if (!h) return;
    std::lock_guard<std::mutex> lk(g_swallowedValMu);
    for (HWND x : g_swallowedValHwnds) if (x == h) return;
    if (g_swallowedValHwnds.size() >= 8) g_swallowedValHwnds.pop_front();
    g_swallowedValHwnds.push_back(h);
}

static bool WasValueSwallowedHwnd(HWND h)
{
    if (!h) return false;
    std::lock_guard<std::mutex> lk(g_swallowedValMu);
    for (HWND x : g_swallowedValHwnds) if (x == h) return true;
    return false;
}

// Zero-width markers (U+200B..U+200D, U+FEFF) that contenteditable editors such as
// CKEditor in Teams keep inside empty or edited paragraphs, plus HTML NBSP (U+00A0).
static bool IsZeroWidth(wchar_t c)
{
    return c == 0x200B || c == 0x200C || c == 0x200D || c == 0xFEFF;
}

static bool IsDocSpace(wchar_t c)
{
    return iswspace(c) != 0 || c == 0x00A0 || IsZeroWidth(c);
}

static std::wstring StripZeroWidth(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) if (!IsZeroWidth(c)) out.push_back(c);
    return out;
}

static std::wstring TrimDocSpace(const std::wstring& s)
{
    std::wstring clean = StripZeroWidth(s);
    size_t a = 0, b = clean.size();
    while (a < b && IsDocSpace(clean[a])) ++a;
    while (b > a && IsDocSpace(clean[b - 1])) --b;
    return clean.substr(a, b - a);
}

// Character-for-character comparison treating HTML non-breaking space (U+00A0) as an
// ordinary space (U+0020) and ignoring zero-width DOM fillers. Every word, letter and
// punctuation mark must still match identically at the same length.
static bool EqualModNbsp(const std::wstring& a, const std::wstring& b)
{
    std::wstring sa = StripZeroWidth(a), sb = StripZeroWidth(b);
    if (sa.size() != sb.size()) return false;
    for (size_t i = 0; i < sa.size(); ++i) {
        wchar_t ca = (sa[i] == 0x00A0) ? L' ' : sa[i];
        wchar_t cb = (sb[i] == 0x00A0) ? L' ' : sb[i];
        if (ca != cb) return false;
    }
    return true;
}

// ---- One-shot replace via UIA ValuePattern (Chromium / Electron / WinUI) -----
// Writable inputs that are not classic edit windows still accept a whole-value
// SetValue through UI Automation: read the current value, splice the polished
// span over the raw span, write the whole string back in one call. No clipboard,
// no keystrokes, no painted selection. Safe by construction: the write happens
// only after the raw span is found exactly where the caret left it; anything
// unexpected (user typed on, provider reports a different value) aborts and the
// text is left exactly as injected.
static bool RewriteViaUIAValue(HWND target, const std::wstring& raw, const std::wstring& polished)
{
    if (g_polishCancel) return false;
    if (!IsWindow(target) || raw.empty()) return false;
    if (!IsTargetOrOwned(target, GetForegroundWindow())) return false;

    IUIAutomation* uia = UiaSingleton();
    if (!uia) return false;

    bool ok = false;
    IUIAutomationElement* el = nullptr;
    IUnknown* pVal = nullptr; IUnknown* pTxt = nullptr;
    IUIAutomationValuePattern* vp = nullptr;
    IUIAutomationTextPattern* tp = nullptr;
    IUIAutomationTextRangeArray* arr = nullptr;
    IUIAutomationTextRange* sel = nullptr;
    IUIAutomationTextRange* doc = nullptr;
    IUIAutomationTextRange* pre = nullptr;
    IUIAutomationTextRange* post = nullptr;
    BSTR bstr = nullptr;
    HWND elemHwnd = nullptr;
    // Handshake retry. A fast punctuation model can start the rewrite before the target's
    // accessibility provider has caught up with the last keystroke - Chrome exposes no
    // ValuePattern at all for ~60-100 ms after a control takes focus, which used to abort the
    // rewrite in 0 ms and leave the sentence unpolished. 400 ms is invisible to the user
    // (polish is asynchronous) and turns a hard failure into a retry. A definitive answer
    // (read-only, ComboBox/Document/EditContext/rich surface) is never retried.
    const ULONGLONG deadline = GetTickCount64() + 400;
    bool ready = false;
    bool definitive = false;      // retrying cannot change the answer
    for (;;) {
        g_rewriteStage = L"element";
        HRESULT fhr = uia->GetFocusedElement(&el);
        if (FAILED(fhr) || !el) { el = nullptr; g_rewriteStage = L"element-focus"; g_rewriteHr = fhr; }
        else if (!ElementInTop(target, el)) {
            g_rewriteStage = L"element-window";
        }
        else {
            UIA_HWND hh = 0;
            if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&hh)) && hh)
                elemHwnd = (HWND)(INT_PTR)hh;
            CONTROLTYPEID ct = 0;
            el->get_CurrentControlType(&ct);
            const std::wstring cls = UiaClassName(el);
            if (ct == UIA_ComboBoxControlTypeId || ct == UIA_DocumentControlTypeId ||
                IsNonValueSurfaceClass(cls) || (elemHwnd && WasValueSwallowedHwnd(elemHwnd))) {
                g_rewriteStage = L"no-value";
                definitive = true;
            } else {
                g_rewriteStage = L"patterns";
                if (FAILED(el->GetCurrentPattern(UIA_ValuePatternId, &pVal)) || !pVal) {
                    g_rewriteStage = L"no-value";
                }
                else if (FAILED(pVal->QueryInterface(IID_PPV_ARGS(&vp)))) {
                    g_rewriteStage = L"no-value-qi";
                }
                else {
                    BOOL ro = TRUE;
                    if (FAILED(vp->get_CurrentIsReadOnly(&ro)) || ro) {
                        g_rewriteStage = L"read-only";
                        definitive = true;
                    }
                    else if (FAILED(el->GetCurrentPattern(UIA_TextPatternId, &pTxt)) || !pTxt) {
                        g_rewriteStage = L"no-text";   // a settable value with no text surface
                    }
                    else if (FAILED(pTxt->QueryInterface(IID_PPV_ARGS(&tp)))) {
                        g_rewriteStage = L"no-text-qi";
                    }
                    else {
                        ready = true;
                    }
                }
            }
        }
        if (ready) break;
        if (definitive) break;
        if (GetTickCount64() >= deadline) break;
        if (vp) { vp->Release(); vp = nullptr; }
        if (tp) { tp->Release(); tp = nullptr; }
        if (pVal) { pVal->Release(); pVal = nullptr; }
        if (pTxt) { pTxt->Release(); pTxt = nullptr; }
        if (el) { el->Release(); el = nullptr; }
        Sleep(60);
    }
    do {
        if (!ready) break;

        g_rewriteStage = L"selection";

        // Locate the dictated span: UIA selection must equal the raw text.
        if (FAILED(tp->GetSelection(&arr)) || !arr) break;
        int n = 0;
        if (FAILED(arr->get_Length(&n)) || n != 1) break;
        // Caret gives an empty selection: fall back to the point right before it.
        if (FAILED(arr->GetElement(0, &sel)) || !sel) break;
        if (FAILED(sel->GetText(-1, &bstr))) break;
        std::wstring selText = bstr ? bstr : L"";
        SysFreeString(bstr); bstr = nullptr;
        if (!EqualModNbsp(selText, raw)) {
            // Providers usually report the caret as a collapsed range; collapse onto End
            // first and rebuild the span by walking back raw.size() characters.
            IUIAutomationTextRange* caret = nullptr;
            if (FAILED(sel->Clone(&caret)) || !caret) break;
            caret->MoveEndpointByRange(TextPatternRangeEndpoint_Start, sel, TextPatternRangeEndpoint_End);
            int moved = 0;
            if (FAILED(caret->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character,
                                                 -(int)raw.size(), &moved)) || moved != -(int)raw.size()) {
                caret->Release(); break;
            }
            sel->Release();
            sel = caret;
            if (FAILED(sel->GetText(-1, &bstr))) break;
            selText = bstr ? bstr : L"";
            SysFreeString(bstr); bstr = nullptr;
            if (!EqualModNbsp(selText, raw)) break;   // user moved on; leave it alone
        }

        g_rewriteStage = L"splice";

        // Splice: value must be exactly [before][raw][after].
        if (FAILED(tp->get_DocumentRange(&doc)) || !doc) break;
        IUIAutomationTextRange* preR = nullptr; IUIAutomationTextRange* postR = nullptr;
        if (FAILED(doc->Clone(&preR)) || FAILED(doc->Clone(&postR))) {
            if (preR) preR->Release(); if (postR) postR->Release(); break;
        }
        pre = preR; post = postR;
        if (FAILED(pre->MoveEndpointByRange(TextPatternRangeEndpoint_End, sel, TextPatternRangeEndpoint_Start))) break;
        if (FAILED(post->MoveEndpointByRange(TextPatternRangeEndpoint_Start, sel, TextPatternRangeEndpoint_End))) break;
        if (FAILED(pre->GetText(-1, &bstr))) break;
        std::wstring before = bstr ? bstr : L""; SysFreeString(bstr); bstr = nullptr;
        if (FAILED(post->GetText(-1, &bstr))) break;
        std::wstring after = bstr ? bstr : L""; SysFreeString(bstr); bstr = nullptr;
        if (FAILED(vp->get_CurrentValue(&bstr))) break;
        std::wstring cur = bstr ? bstr : L""; SysFreeString(bstr); bstr = nullptr;
        if (!EqualModNbsp(cur, before + raw + after)) break;   // provider disagrees with the text model; abort

        g_rewriteStage = L"write";

        std::wstring nv = before + polished + after;
        BSTR nvB = SysAllocString(nv.c_str());
        HRESULT setHr = nvB ? vp->SetValue(nvB) : E_OUTOFMEMORY;
        if (nvB) SysFreeString(nvB);
        if (FAILED(setHr)) break;
        g_rewriteStage = L"settle";

        // Whole-value writes leave the caret wherever the provider likes, and the
        // accessibility tree refreshes asynchronously. Poll the value until it reports
        // the new text (genuine <textarea>/<input> providers settle in ~40-65 ms), then
        // place the caret right after the polished span. Providers that swallow SetValue
        // fail within 250 ms and are remembered so later turns skip straight to retype.
        bool settled = false;
        ULONGLONG caretT0 = GetTickCount64();
        while (GetTickCount64() - caretT0 < 250) {
            BSTR cv = nullptr;
            std::wstring now;
            if (FAILED(vp->get_CurrentValue(&cv))) break;
            if (cv) now = cv;
            if (cv) SysFreeString(cv);
            if (EqualModNbsp(now, nv)) { settled = true; break; }
            Sleep(25);
        }
        if (settled) {
            // Caret placement, once: a fresh document range, walked back over the
            // untouched tail, so dictation can continue from the end of the new text.
            IUIAutomationTextRange* doc2 = nullptr;
            if (SUCCEEDED(tp->get_DocumentRange(&doc2)) && doc2) {
                IUIAutomationTextRange* caret = nullptr;
                if (SUCCEEDED(doc2->Clone(&caret)) && caret) {
                    caret->MoveEndpointByRange(TextPatternRangeEndpoint_Start, doc2,
                                               TextPatternRangeEndpoint_End);
                    int mv = 0;
                    caret->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character,
                                              -(int)after.size(), &mv);
                    caret->MoveEndpointByRange(TextPatternRangeEndpoint_End, caret,
                                               TextPatternRangeEndpoint_Start);
                    if (mv == -(int)after.size()) caret->Select();
                    caret->Release();
                }
                doc2->Release();
            }
        } else {
            if (elemHwnd) RememberSwallowedValueHwnd(elemHwnd);
            Log(L"WARN", L"polish: uia-value write was accepted but never appeared; treating as refusal");
        }
        ok = settled;
    } while (false);
    if (bstr) SysFreeString(bstr);
    if (pre) pre->Release();
    if (post) post->Release();
    if (doc) doc->Release();
    if (sel) sel->Release();
    if (arr) arr->Release();
    if (tp) tp->Release();
    if (pTxt) pTxt->Release();
    if (vp) vp->Release();
    if (pVal) pVal->Release();
    if (el) el->Release();
    return ok;
}

// ---- Capability: can this target take a one-shot punctuation rewrite? -------
// Two accepted shapes: a classic EDIT/RichEdit child (EM_REPLACESEL path) or a
// focused UIA element exposing a writable ValuePattern plus a TextPattern (the
// SetValue path; TextPattern is required so the rewrite can verify the span
// before touching anything, and so list items or buttons never qualify).
static bool FocusedUiaValueWritable(HWND target)
{
    IUIAutomation* uia = UiaSingleton();
    if (!uia) return false;
    IUIAutomationElement* el = nullptr;
    IUnknown* pVal = nullptr; IUnknown* pTxt = nullptr;
    IUIAutomationValuePattern* vp = nullptr;
    IUIAutomationTextPattern* tp = nullptr;
    bool ok = false;
    do {
        if (FAILED(uia->GetFocusedElement(&el)) || !el) break;
        if (!ElementInTop(target, el)) break;
        CONTROLTYPEID ct = 0;
        if (FAILED(el->get_CurrentControlType(&ct))) break;
        if (ct == UIA_ComboBoxControlTypeId || ct == UIA_DocumentControlTypeId) break;
        if (IsNonValueSurfaceClass(UiaClassName(el))) break;
        UIA_HWND hh = 0;
        if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&hh)) && hh &&
            WasValueSwallowedHwnd((HWND)(INT_PTR)hh)) break;
        if (FAILED(el->GetCurrentPattern(UIA_ValuePatternId, &pVal)) || !pVal) break;
        if (FAILED(pVal->QueryInterface(IID_PPV_ARGS(&vp)))) break;
        BOOL ro = TRUE;
        if (FAILED(vp->get_CurrentIsReadOnly(&ro)) || ro) break;
        // A text surface is required, not just a settable value.
        if (FAILED(el->GetCurrentPattern(UIA_TextPatternId, &pTxt)) || !pTxt) break;
        if (FAILED(pTxt->QueryInterface(IID_PPV_ARGS(&tp)))) break;
        ok = true;
    } while (false);
    if (tp) tp->Release();
    if (pTxt) pTxt->Release();
    if (vp) vp->Release();
    if (pVal) pVal->Release();
    if (el) el->Release();
    return ok;
}

// Current ValuePattern text of the focused element, when it belongs to `target`. Empty on any
// failure - used by the automated harness to read back what the rewrite actually left behind.
static std::wstring UiaFocusedValue(HWND target)
{
    std::wstring out;
    IUIAutomation* uia = UiaSingleton();
    if (!uia) return out;
    IUIAutomationElement* el = nullptr;
    IUnknown* pVal = nullptr;
    IUIAutomationValuePattern* vp = nullptr;
    do {
        if (FAILED(uia->GetFocusedElement(&el)) || !el) break;
        // A combo box's value is the whole field, not a span inside a document: writing it back
        // replaces everything the field held, including text Tiro never typed. Chat drafts are
        // exactly that shape, so they keep the speech model's punctuation and the closing period.
        CONTROLTYPEID ct = 0;
        if (FAILED(el->get_CurrentControlType(&ct))) break;
        if (ct == UIA_ComboBoxControlTypeId) break;
        UIA_HWND hh = 0;
        if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&hh)) && hh) {
            HWND eh = (HWND)(INT_PTR)hh;
            if (eh != target && !IsChild(target, eh) && !IsChild(eh, target)) break;
        }
        if (FAILED(el->GetCurrentPattern(UIA_ValuePatternId, &pVal)) || !pVal) {
            // A contenteditable exposes no ValuePattern at all; its text is only reachable
            // through the text model, which is also why the rewrite cannot apply there.
            IUnknown* pTxt2 = nullptr;
            IUIAutomationTextPattern* tp2 = nullptr;
            if (SUCCEEDED(el->GetCurrentPattern(UIA_TextPatternId, &pTxt2)) && pTxt2 &&
                SUCCEEDED(pTxt2->QueryInterface(IID_PPV_ARGS(&tp2)))) {
                IUIAutomationTextRange* doc2 = nullptr;
                BSTR s2 = nullptr;
                if (SUCCEEDED(tp2->get_DocumentRange(&doc2)) && doc2 &&
                    SUCCEEDED(doc2->GetText(-1, &s2)) && s2) { out = s2; SysFreeString(s2); }
                if (doc2) doc2->Release();
            }
            if (tp2) tp2->Release();
            if (pTxt2) pTxt2->Release();
            break;
        }
        if (FAILED(pVal->QueryInterface(IID_PPV_ARGS(&vp)))) break;
        BSTR s = nullptr;
        if (SUCCEEDED(vp->get_CurrentValue(&s)) && s) { out = s; SysFreeString(s); }
    } while (false);
    if (vp) vp->Release();
    if (pVal) pVal->Release();
    if (el) el->Release();
    return out;
}

// ---- App suite: judge what actually landed in the target (debug only) --------
static std::wstring NormText(const std::wstring& s)
{
    std::wstring o;
    for (wchar_t c : s) {
        if (iswalnum(c)) o.push_back((wchar_t)towlower(c));
        else if (!o.empty() && o.back() != L' ') o.push_back(L' ');
    }
    while (!o.empty() && o.back() == L' ') o.pop_back();
    return o;
}

static std::vector<std::wstring> Words(const std::wstring& s)
{
    std::vector<std::wstring> w; std::wstring cur;
    for (wchar_t c : s) {
        if (c == L' ') { if (!cur.empty()) { w.push_back(cur); cur.clear(); } }
        else cur.push_back(c);
    }
    if (!cur.empty()) w.push_back(cur);
    return w;
}

// Percentage of the expected words found in the actual text, in order. Speech recognition of a
// synthetic voice is word-stable but not guaranteed byte-identical (punctuation, casing, a
// homophone), so the suite judges words rather than characters.
static int SuiteMatchPct(const std::wstring& expected, const std::wstring& actual)
{
    std::vector<std::wstring> e = Words(NormText(expected)), a = Words(NormText(actual));
    if (e.empty()) return 0;
    size_t j = 0, hit = 0;
    for (size_t i = 0; i < e.size(); ++i)
        for (size_t k = j; k < a.size(); ++k)
            if (a[k] == e[i]) { ++hit; j = k + 1; break; }
    return (int)(hit * 100 / e.size());
}

// Text of one UIA element, through the value pattern or the text model, whichever it offers.
static std::wstring ReadElementText(IUIAutomationElement* el)
{
    std::wstring out;
    if (!el) return out;
    IUnknown* p = nullptr;
    if (SUCCEEDED(el->GetCurrentPattern(UIA_ValuePatternId, &p)) && p) {
        IUIAutomationValuePattern* vp = nullptr;
        if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&vp)))) {
            BSTR b = nullptr;
            if (SUCCEEDED(vp->get_CurrentValue(&b)) && b) { out = b; SysFreeString(b); }
            vp->Release();
        }
        p->Release();
        p = nullptr;
    }
    if (out.empty() && SUCCEEDED(el->GetCurrentPattern(UIA_TextPatternId, &p)) && p) {
        IUIAutomationTextPattern* tp = nullptr;
        if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&tp)))) {
            IUIAutomationTextRange* d = nullptr;
            if (SUCCEEDED(tp->get_DocumentRange(&d)) && d) {
                BSTR b = nullptr;
                if (SUCCEEDED(d->GetText(-1, &b)) && b) { out = b; SysFreeString(b); }
                d->Release();
            }
            tp->Release();
        }
        p->Release();
    }
    if (out.empty()) {
        // Scintilla (Notepad++) exposes neither pattern; read its HWND directly.
        UIA_HWND uiaHwnd = nullptr;
        if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&uiaHwnd)) && uiaHwnd && IsWindow((HWND)uiaHwnd)) {
            HWND hwnd = (HWND)uiaHwnd;
            if (g_debug) {
                wchar_t wcls[64]{}; GetClassNameW(hwnd, wcls, 64);
                wchar_t b[160];
                swprintf_s(b, L"ReadElementText: WM_GETTEXT fallback on hwnd=%p class=%ls", (void*)hwnd, wcls);
                Log(L"INFO", b);
            }
            // Ask for a generous buffer directly: Scintilla's WM_GETTEXTLENGTH
            // can lag the true length by a character right after typing.
            {
                std::vector<wchar_t> buf(200001, 0);
                if (SendMessageTimeoutW(hwnd, WM_GETTEXT, 200000, (LPARAM)buf.data(), SMTO_ABORTIFHUNG, 300, nullptr))
                    out = std::wstring(buf.data());
            }
        }
    }
    return out;
}


// Read the target back. Order matters: a text input (Edit) is tried before a document, because a
// Chromium window reports the page itself as a Document whose text is the page, while the box the
// user is dictating into is an Edit. Contenteditable surfaces arrive as Edit too. A document is
// still read when there is no Edit at all (Word), and a classic control is the last resort.
static std::wstring ReadTargetText(HWND target)
{
    IUIAutomation* uia = UiaSingleton();
    if (uia) {
        // 1. whatever holds focus, if it is a text surface: an Edit, the ComboBox a
        //    chat box presents as, or a Document. Word's body is a Document, and the
        //    tree search below cannot be the first choice there - Word's ribbon
        //    carries a writable Edit holding the font name, which wins the Edit sweep
        //    and made the harness report "Aptos (Body)" as the dictated text.
        IUIAutomationElement* el = nullptr;
        if (SUCCEEDED(uia->GetFocusedElement(&el)) && el) {
            CONTROLTYPEID ct = 0;
            el->get_CurrentControlType(&ct);
            if (ct == UIA_EditControlTypeId || ct == UIA_ComboBoxControlTypeId ||
                ct == UIA_DocumentControlTypeId) {
                std::wstring t = ReadElementText(el);
                el->Release();
                // Same rejection as the tree sweep: a Chromium frame's "text" can be
                // the page URL (VS Code's workbench document answers with a
                // vscode-file:// path), and that is never what was dictated.
                if (!t.empty() && t.find(L"://") == std::wstring::npos) return t;
            } else {
                el->Release();
            }
        }
        if (target) {
            IUIAutomationElement* root = nullptr;
            if (SUCCEEDED(uia->ElementFromHandle(target, &root)) && root) {
                wchar_t winTitle[192]{};
                GetWindowTextW(target, winTitle, 192);
                const CONTROLTYPEID order[3] = { UIA_EditControlTypeId, UIA_ComboBoxControlTypeId,
                                                  UIA_DocumentControlTypeId };
                for (int pass = 0; pass < 3; ++pass) {
                    VARIANT v; VariantInit(&v); v.vt = VT_I4; v.lVal = (LONG)order[pass];
                    IUIAutomationCondition* cond = nullptr;
                    if (FAILED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &cond)) || !cond)
                        continue;
                    IUIAutomationElementArray* arr = nullptr;
                    if (SUCCEEDED(root->FindAll(TreeScope_Descendants, cond, &arr)) && arr) {
                        int n = 0;
                        arr->get_Length(&n);
                        std::wstring pick;
                        // Three sweeps, best first: the writable input that holds keyboard focus,
                        // then any visible writable input, then anything with text at all. The
                        // first sweep matters in a Chromium window, where the (read-only) address
                        // element sits in the tree ahead of the box being dictated into.
                        for (int mode = 0; mode < 3 && pick.empty(); ++mode) {
                            for (int i = 0; i < n && i < 200; ++i) {
                                IUIAutomationElement* kid = nullptr;
                                if (FAILED(arr->GetElement(i, &kid)) || !kid) continue;
                                bool ro = false, offs = false, focus = false;
                                BOOL b = FALSE;
                                if (SUCCEEDED(kid->get_CurrentIsOffscreen(&b))) offs = b != FALSE;
                                b = FALSE;
                                if (SUCCEEDED(kid->get_CurrentHasKeyboardFocus(&b))) focus = b != FALSE;
                                IUnknown* pv = nullptr;
                                if (SUCCEEDED(kid->GetCurrentPattern(UIA_ValuePatternId, &pv)) && pv) {
                                    IUIAutomationValuePattern* vp = nullptr;
                                    if (SUCCEEDED(pv->QueryInterface(IID_PPV_ARGS(&vp)))) {
                                        BOOL r = FALSE;
                                        if (SUCCEEDED(vp->get_CurrentIsReadOnly(&r))) ro = r != FALSE;
                                        vp->Release();
                                    }
                                    pv->Release();
                                }
                                bool ok = (mode == 0) ? (focus && !ro)
                                        : (mode == 1) ? (!ro && !offs)
                                                      : true;
                                if (!ok) { kid->Release(); continue; }
                                std::wstring kt = ReadElementText(kid);
                                kid->Release();
                                // An Electron or Chromium frame exposes extra elements whose "text" is the
                                // page URL or the window title. Dictation never looks like either,
                                // so neither is the surface being judged.
                                if (kt.find(L"://") != std::wstring::npos) continue;
                                if (winTitle[0] && kt == winTitle) continue;
                                if (!kt.empty()) { pick = kt; break; }
                            }
                        }
                        arr->Release();
                        if (!pick.empty()) { cond->Release(); root->Release(); return pick; }
                    }
                    if (cond) cond->Release();
                }
                root->Release();
            }
        }
    }
    HWND ed = FocusedEditOf(target);
    if (ed) {
        DWORD_PTR len = 0;
        if (SendMessageTimeoutW(ed, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, 300, &len) && len < 200000) {
            std::vector<wchar_t> buf(len + 1, 0);
            if (SendMessageTimeoutW(ed, WM_GETTEXT, len, (LPARAM)buf.data(), SMTO_ABORTIFHUNG, 300, nullptr))
                return std::wstring(buf.data());
        }
    }
    return std::wstring();
}

// Inspect what immediately precedes the caret on the focused surface itself.
// Three honest answers:
//   kBeforeNone     field is empty/placeholder, caret sits at document start, or whitespace
//                   (including NBSP or a line break) already precedes the caret -> no space,
//                   no closing period.
//   kBeforeChar     a non-space character `ch` stands immediately before the caret.
//   kBeforeUnknown  the surface exposes neither TextPattern, ValuePattern, nor classic EDIT
//                   read-back (Scintilla, xterm PTY sink) -> caller falls back to memory.
static BeforeCaret ReadBeforeCaret(HWND target)
{
    if (!target || !IsWindow(target)) return {};
    IUIAutomation* uia = UiaSingleton();
    if (uia) {
        IUIAutomationElement* el = nullptr;
        if (SUCCEEDED(uia->GetFocusedElement(&el)) && el) {
            if (ElementInTop(target, el)) {
                const std::wstring cls = UiaClassName(el);
                if (IsTerminalSinkClass(cls)) {
                    el->Release();
                    return { kBeforeUnknown, 0 };
                }
                const std::wstring elName = TrimDocSpace(UiaName(el));

                bool hasVal = false;
                std::wstring valText;
                IUnknown* pVal = nullptr;
                if (SUCCEEDED(el->GetCurrentPattern(UIA_ValuePatternId, &pVal)) && pVal) {
                    IUIAutomationValuePattern* vp = nullptr;
                    if (SUCCEEDED(pVal->QueryInterface(IID_PPV_ARGS(&vp)))) {
                        BSTR b = nullptr;
                        if (SUCCEEDED(vp->get_CurrentValue(&b)) && b) {
                            valText = b;
                            SysFreeString(b);
                            hasVal = true;
                        }
                        vp->Release();
                    }
                    pVal->Release();
                }

                bool hasTxt = false;
                std::wstring docText;
                IUnknown* pTxt = nullptr;
                IUIAutomationTextPattern* tp = nullptr;
                IUIAutomationTextRange* doc = nullptr;
                if (SUCCEEDED(el->GetCurrentPattern(UIA_TextPatternId, &pTxt)) && pTxt) {
                    if (SUCCEEDED(pTxt->QueryInterface(IID_PPV_ARGS(&tp))) && tp) {
                        hasTxt = true;
                        if (SUCCEEDED(tp->get_DocumentRange(&doc)) && doc) {
                            BSTR b = nullptr;
                            if (SUCCEEDED(doc->GetText(4096, &b)) && b) {
                                docText = b;
                                SysFreeString(b);
                            }
                        }
                    }
                    pTxt->Release();
                }

                // Chromium EditContext (Monaco in VS Code when no screen reader is active)
                // keeps DOM text empty while exposing the active cursor line via ValuePattern.
                const bool isEditCtx =
                    (LowerCopy(cls).find(L"native-edit-context") != std::wstring::npos) ||
                    (hasTxt && StripZeroWidth(docText).empty() && hasVal && !StripZeroWidth(valText).empty());

                BeforeCaret out{};
                bool answered = false;
                if (isEditCtx && hasVal) {
                    std::wstring cleanVal = StripZeroWidth(valText);
                    if (cleanVal.empty() || (!elName.empty() && TrimDocSpace(cleanVal) == elName)) {
                        out = { kBeforeNone, 0 };
                    } else if (IsDocSpace(cleanVal.back())) {
                        out = { kBeforeNone, 0 };
                    } else {
                        out = { kBeforeChar, cleanVal.back() };
                    }
                    answered = true;
                } else if (hasTxt && tp && doc) {
                    const std::wstring trimmedDoc = TrimDocSpace(docText);
                    const bool isPlaceholder = !elName.empty() && trimmedDoc == elName &&
                        (!hasVal || TrimDocSpace(valText).empty() || TrimDocSpace(valText) == elName);
                    if (trimmedDoc.empty() || isPlaceholder) {
                        out = { kBeforeNone, 0 };
                        answered = true;
                    } else {
                        IUIAutomationTextRangeArray* sel = nullptr;
                        if (SUCCEEDED(tp->GetSelection(&sel)) && sel) {
                            int n = 0;
                            sel->get_Length(&n);
                            if (n > 0) {
                                IUIAutomationTextRange* r = nullptr;
                                if (SUCCEEDED(sel->GetElement(0, &r)) && r) {
                                    int cmpStart = 0;
                                    if (SUCCEEDED(doc->CompareEndpoints(TextPatternRangeEndpoint_Start, r,
                                                                        TextPatternRangeEndpoint_Start, &cmpStart)) &&
                                        cmpStart >= 0) {
                                        out = { kBeforeNone, 0 };
                                        answered = true;
                                    } else {
                                        // Step back across up to 3 code units (in case zero-width
                                        // fillers sit next to the caret), clamped to doc.Start so
                                        // the range can never walk into preceding UI chrome.
                                        std::wstring cleanBefore;
                                        for (int step = 1; step <= 3 && cleanBefore.empty(); ++step) {
                                            IUIAutomationTextRange* lead = nullptr;
                                            if (FAILED(r->Clone(&lead)) || !lead) break;
                                            lead->MoveEndpointByRange(TextPatternRangeEndpoint_End, r,
                                                                      TextPatternRangeEndpoint_Start);
                                            int moved = 0;
                                            lead->MoveEndpointByUnit(TextPatternRangeEndpoint_Start,
                                                                     TextUnit_Character, -step, &moved);
                                            int cmpLead = 0;
                                            if (SUCCEEDED(doc->CompareEndpoints(TextPatternRangeEndpoint_Start, lead,
                                                                                TextPatternRangeEndpoint_Start, &cmpLead)) &&
                                                cmpLead > 0) {
                                                lead->MoveEndpointByRange(TextPatternRangeEndpoint_Start, doc,
                                                                          TextPatternRangeEndpoint_Start);
                                            }
                                            BSTR b = nullptr;
                                            if (SUCCEEDED(lead->GetText(16, &b)) && b) {
                                                cleanBefore = StripZeroWidth(b);
                                                SysFreeString(b);
                                            }
                                            lead->Release();
                                        }
                                        if (cleanBefore.empty() || IsDocSpace(cleanBefore.back()))
                                            out = { kBeforeNone, 0 };
                                        else
                                            out = { kBeforeChar, cleanBefore.back() };
                                        answered = true;
                                    }
                                    r->Release();
                                }
                            }
                            sel->Release();
                        }
                    }
                } else if (hasVal) {
                    std::wstring cleanVal = StripZeroWidth(valText);
                    if (cleanVal.empty() || (!elName.empty() && TrimDocSpace(cleanVal) == elName) ||
                        IsDocSpace(cleanVal.back()))
                        out = { kBeforeNone, 0 };
                    else
                        out = { kBeforeChar, cleanVal.back() };
                    answered = true;
                }

                if (doc) doc->Release();
                if (tp) tp->Release();
                el->Release();
                if (answered) return out;
            } else {
                el->Release();
            }
        }
    }

    // Classic Win32 EDIT / RichEdit fallback (read directly from the focused child control,
    // never a tree-wide FindAll scan that could read unrelated chrome).
    HWND ed = FocusedEditOf(target);
    if (ed) {
        wchar_t cls[40]{};
        if (GetClassNameW(ed, cls, 40)) {
            std::wstring lcls = LowerCopy(cls);
            if (lcls.find(L"d2dpt") == std::wstring::npos) {
                const bool rich = lcls.find(L"richedit") != std::wstring::npos;
                const bool edit = !rich && lcls == L"edit";
                if (rich) {
                    CHARRANGE cr{};
                    if (SendMessageTimeoutW(ed, EM_EXGETSEL, 0, (LPARAM)&cr, SMTO_ABORTIFHUNG, 200, nullptr)) {
                        if (cr.cpMin <= 0) return { kBeforeNone, 0 };
                        std::wstring one;
                        if (ReadSpanBack(ed, true, cr.cpMin, 1, one) && !one.empty())
                            return IsDocSpace(one[0]) ? BeforeCaret{ kBeforeNone, 0 }
                                                      : BeforeCaret{ kBeforeChar, one[0] };
                    }
                } else if (edit) {
                    DWORD sel = 0;
                    if (SendMessageTimeoutW(ed, EM_GETSEL, 0, (LPARAM)&sel, SMTO_ABORTIFHUNG, 200, nullptr)) {
                        DWORD start = LOWORD(sel);
                        if (start == 0) return { kBeforeNone, 0 };
                        std::wstring one;
                        if (ReadSpanBack(ed, false, (LONG)start, 1, one) && !one.empty())
                            return IsDocSpace(one[0]) ? BeforeCaret{ kBeforeNone, 0 }
                                                      : BeforeCaret{ kBeforeChar, one[0] };
                    }
                }
            }
        }
    }
    return { kBeforeUnknown, 0 };
}

// Is this sentence still owed its closing period? Ask the page. The remembered last
// injected character describes the queue, not the document: when the speech model did
// emit its final period, that period sits in front of the caret while the memory still
// holds a word letter, and typing the period anyway put two full stops at the end of a
// live Teams draft. Unknown falls back to memory; a confirmed empty/space answer does not.
static bool ClosingPeriodOwed(HWND target, wchar_t remembered)
{
    const BeforeCaret bc = ReadBeforeCaret(target);
    if (bc.kind == kBeforeNone) return false;
    const wchar_t ch = (bc.kind == kBeforeChar) ? bc.ch : remembered;
    return iswalnum(ch) != 0;
}

// Bring a window to the foreground from a background process. Windows refuses SetForegroundWindow
// to a process that does not own the foreground and did not receive the last input, so attach to
// the foreground thread for the duration of the call; that is the part the ALT nudge alone cannot
// promise, and it is why switching between applications was unreliable.
static bool ForceForeground(HWND target)
{
    if (!target || !IsWindow(target)) return false;
    if (GetForegroundWindow() == target) return true;
    if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
    DWORD fgThread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    DWORD myThread = GetCurrentThreadId();
    bool attached = fgThread && fgThread != myThread &&
                    AttachThreadInput(myThread, fgThread, TRUE) != FALSE;
    BringWindowToTop(target);
    SetForegroundWindow(target);
    if (attached) AttachThreadInput(myThread, fgThread, FALSE);
    return GetForegroundWindow() == target;
}

static void SuiteWriteResult(const wchar_t* mode, const wchar_t* verdict, int pct, const std::wstring& text);
static void SuiteCheck();

static void SuiteWriteResult(const wchar_t* mode, const wchar_t* verdict, int pct, const std::wstring& text)
{
    if (g_suiteResult.empty()) return;
    FILE* f = nullptr;
    // One line per run: mode|verdict|match%|text. UTF-8 so a runner can parse it directly.
    if (_wfopen_s(&f, g_suiteResult.c_str(), L"w, ccs=UTF-8") == 0 && f) {
        fwprintf(f, L"%ls|%ls|%d|%ls\n", mode, verdict, pct, text.c_str());
        fclose(f);
    }
}

static void SuiteCheck()
{
    std::wstring read = ReadTargetText(GetForegroundWindow());
    int pctRead = g_suiteExpect.empty() ? (read.empty() ? 0 : 100)
                                        : SuiteMatchPct(g_suiteExpect, read);
    bool readOk = !read.empty() && pctRead >= 80;
    const std::wstring sent = g_suiteSent.empty() ? g_sessionText : g_suiteSent;
    int pctSent = g_suiteExpect.empty() ? (sent.empty() ? 0 : 100)
                                        : SuiteMatchPct(g_suiteExpect, sent);
    bool sentOk = !sent.empty() && pctSent >= 80;
    // The seam: the sentence must not be glued to whatever the document already held. Compare the
    // document against what this session actually typed and look at the character in front of it.
    bool seamOk = true;
    if (!read.empty() && sent.size() >= 20) {
        size_t pos = read.rfind(sent);
        if (pos != std::wstring::npos && pos > 0)
            seamOk = IsDocSpace(read[pos - 1]) || IsDocSpace(sent[0]);
    }
    const bool polishReq = (g_suiteMode == L"polish" || g_suiteMode == L"stream");
    // PASS              the target reads back the sentence (and applied polish in polish mode).
    // PASS_DELIVERED    the keystrokes were delivered in basic mode but accessibility cannot read
    //                   the surface back.
    // FAIL / FAIL_...   polish was refused/skipped in polish mode, seam glued, or nothing arrived.
    const wchar_t* verdict;
    bool pass;
    if (!seamOk)                        { verdict = L"FAIL_SEAM";      pass = false; }
    else if (polishReq && !g_suitePolished)
                                        { verdict = L"FAIL_POLISH";    pass = false; }
    else if (readOk)                    { verdict = L"PASS";           pass = true;  }
    else if (!polishReq && sentOk)      { verdict = L"PASS_DELIVERED"; pass = true;  }
    else if (polishReq && sentOk)       { verdict = L"PASS_DELIVERED"; pass = true;  }
    else if (!read.empty() || !sent.empty())
                                        { verdict = L"FAIL";           pass = false; }
    else                                { verdict = L"FAIL_DELIVERED"; pass = false; }
    std::wstring line = std::wstring(L"suite: ") + verdict +
                        L" | mode=" + g_suiteMode +
                        L" | read=" + std::to_wstring(pctRead) + L"% sent=" + std::to_wstring(pctSent) + L"%" +
                        L" | seam=" + std::wstring(seamOk ? L"ok" : L"GLUED") +
                        L" | read=\"" + read + L"\" | sent=\"" + sent + L"\"";
    Log(pass ? L"INFO" : L"ERROR", line);
    SuiteWriteResult(g_suiteMode.c_str(), verdict, readOk ? pctRead : pctSent,
                     readOk ? read : sent);
    PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
}

static size_t CodepointCount(const std::wstring& s)
{
    size_t n = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() &&
            s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF)
            ++i;
        ++n;
    }
    return n;
}

static bool AnyModifierHeld()
{
    static const int mods[] = { VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN };
    for (int m : mods)
        if (GetAsyncKeyState(m) & 0x8000) return true;
    return false;
}

// Select `count` characters behind the caret with Shift+Left in small extended-key batches,
// so neither the Win32 input queue nor Chromium's renderer drops events on a long sentence,
// and VK_SHIFT is never left down between batches.
static void SelectCharsLeft(size_t count)
{
    if (!count) return;
    const WORD scShift = (WORD)MapVirtualKeyW(VK_SHIFT, MAPVK_VK_TO_VSC);
    const WORD scLeft  = (WORD)MapVirtualKeyW(VK_LEFT, MAPVK_VK_TO_VSC);
    size_t rem = count;
    while (rem > 0) {
        if (g_polishCancel) return;
        const size_t batch = (std::min)(rem, (size_t)24);
        std::vector<INPUT> ins;
        ins.reserve(batch * 2 + 2);
        INPUT shDown{};
        shDown.type = INPUT_KEYBOARD;
        shDown.ki.wVk = VK_SHIFT;
        shDown.ki.wScan = scShift;
        ins.push_back(shDown);
        for (size_t i = 0; i < batch; ++i) {
            INPUT kd{};
            kd.type = INPUT_KEYBOARD;
            kd.ki.wVk = VK_LEFT;
            kd.ki.wScan = scLeft;
            kd.ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
            INPUT ku = kd;
            ku.ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
            ins.push_back(kd);
            ins.push_back(ku);
        }
        INPUT shUp = shDown;
        shUp.ki.dwFlags = KEYEVENTF_KEYUP;
        ins.push_back(shUp);
        SendInput((UINT)ins.size(), ins.data(), sizeof(INPUT));
        rem -= batch;
        if (rem > 0) Sleep(8);
    }
    Sleep(25);
}

static void SendInputBatched(const std::vector<INPUT>& ins)
{
    if (ins.empty()) return;
    size_t pos = 0;
    while (pos < ins.size()) {
        if (g_polishCancel) return;
        size_t chunk = (std::min)(ins.size() - pos, (size_t)96);
        if (chunk > 2 && (chunk & 1)) --chunk;
        SendInput((UINT)chunk, const_cast<INPUT*>(ins.data() + pos), sizeof(INPUT));
        pos += chunk;
        if (pos < ins.size()) Sleep(2);
    }
}

static void SendUnicodeBatch(const std::wstring& text)
{
    if (text.empty()) return;
    std::vector<INPUT> ins;
    ins.reserve(text.size() * 2);
    for (wchar_t ch : text) {
        INPUT kd{};
        kd.type = INPUT_KEYBOARD;
        kd.ki.wScan = ch;
        kd.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT ku = kd;
        ku.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        ins.push_back(kd);
        ins.push_back(ku);
    }
    SendInputBatched(ins);
}

static bool SameDocChar(wchar_t a, wchar_t b)
{
    wchar_t ca = (a == 0x00A0) ? L' ' : a;
    wchar_t cb = (b == 0x00A0) ? L' ' : b;
    return ca == cb;
}

static bool IsBmpNavSafe(const std::wstring& s)
{
    for (wchar_t c : s) {
        if (c < 0x0020) return false;
        if (c >= 0xD800 && c <= 0xDFFF) return false;
        if (c >= 0x0300 && c <= 0x036F) return false;
        if (IsZeroWidth(c)) return false;
    }
    return true;
}

static size_t CommonDocPrefix(const std::wstring& a, const std::wstring& b)
{
    const size_t lim = (std::min)(a.size(), b.size());
    size_t p = 0;
    while (p < lim && SameDocChar(a[p], b[p])) ++p;
    return p;
}

struct EditHunk {
    size_t pos = 0;
    size_t delLen = 0;
    std::wstring ins;
};

static void BuildEditHunks(const std::wstring& src, const std::wstring& dst,
                           std::vector<EditHunk>& hunks)
{
    hunks.clear();
    const size_t m = src.size(), n = dst.size();
    size_t p = CommonDocPrefix(src, dst);
    size_t s = 0;
    const size_t maxSuf = (std::min)(m - p, n - p);
    while (s < maxSuf && SameDocChar(src[m - 1 - s], dst[n - 1 - s])) ++s;

    const size_t mMid = m - p - s;
    const size_t nMid = n - p - s;
    if (mMid == 0 && nMid == 0) return;
    if (mMid == 0) { hunks.push_back({ p, 0, dst.substr(p, nMid) }); return; }
    if (nMid == 0) { hunks.push_back({ p, mMid, L"" }); return; }
    if (mMid > 512 || nMid > 512) {
        hunks.push_back({ p, mMid, dst.substr(p, nMid) });
        return;
    }

    const size_t stride = nMid + 1;
    std::vector<unsigned short> dp((mMid + 1) * stride, 0);
    for (size_t i = mMid; i-- > 0; ) {
        for (size_t j = nMid; j-- > 0; ) {
            if (SameDocChar(src[p + i], dst[p + j]))
                dp[i * stride + j] = (unsigned short)(dp[(i + 1) * stride + (j + 1)] + 1);
            else
                dp[i * stride + j] = (std::max)(dp[(i + 1) * stride + j], dp[i * stride + (j + 1)]);
        }
    }

    size_t i = 0, j = 0;
    while (i < mMid || j < nMid) {
        if (i < mMid && j < nMid && SameDocChar(src[p + i], dst[p + j])) {
            ++i; ++j;
            continue;
        }
        const size_t hPos = p + i;
        size_t del = 0;
        std::wstring ins;
        while (i < mMid || j < nMid) {
            if (i < mMid && j < nMid && SameDocChar(src[p + i], dst[p + j])) break;
            if (i < mMid && (j == nMid || dp[(i + 1) * stride + j] >= dp[i * stride + (j + 1)])) {
                ++del; ++i;
            } else {
                ins.push_back(dst[p + j]); ++j;
            }
        }
        hunks.push_back({ hPos, del, std::move(ins) });
    }
}

static bool CanSurgicalPatch(const std::wstring& src, const std::wstring& dst,
                             const std::vector<EditHunk>& hunks)
{
    if (!IsBmpNavSafe(src) || !IsBmpNavSafe(dst)) return false;
    if (hunks.empty()) return true;
    if (hunks.size() > 10) return false;
    size_t totalDel = 0, totalIns = 0;
    for (const auto& h : hunks) {
        totalDel += h.delLen;
        totalIns += h.ins.size();
    }
    if (totalDel > 18 || totalIns > 28) return false;
    if (src.size() - hunks[0].pos > 360) return false;
    return true;
}

// Apply minimal punctuation/casing hunks right-to-left from the caret at `src.size()` using
// collapsed VK_LEFT / VK_BACK / Unicode / VK_RIGHT transitions only - never VK_SHIFT and never
// TextRange::Select, so no selection highlight is ever painted and the paragraph never collapses.
static void PatchViaCollapsedCaret(const std::wstring& src, const std::wstring& dst,
                                   const std::vector<EditHunk>& hunks)
{
    if (hunks.empty()) return;
    const WORD scLeft  = (WORD)MapVirtualKeyW(VK_LEFT, MAPVK_VK_TO_VSC);
    const WORD scRight = (WORD)MapVirtualKeyW(VK_RIGHT, MAPVK_VK_TO_VSC);
    const WORD scBack  = (WORD)MapVirtualKeyW(VK_BACK, MAPVK_VK_TO_VSC);

    auto pushVk = [](std::vector<INPUT>& out, WORD vk, WORD sc, DWORD ext, size_t count) {
        for (size_t k = 0; k < count; ++k) {
            INPUT kd{};
            kd.type = INPUT_KEYBOARD;
            kd.ki.wVk = vk;
            kd.ki.wScan = sc;
            kd.ki.dwFlags = ext;
            INPUT ku = kd;
            ku.ki.dwFlags = ext | KEYEVENTF_KEYUP;
            out.push_back(kd);
            out.push_back(ku);
        }
    };
    auto pushStr = [](std::vector<INPUT>& out, const std::wstring& s) {
        for (wchar_t ch : s) {
            INPUT kd{};
            kd.type = INPUT_KEYBOARD;
            kd.ki.wScan = ch;
            kd.ki.dwFlags = KEYEVENTF_UNICODE;
            INPUT ku = kd;
            ku.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            out.push_back(kd);
            out.push_back(ku);
        }
    };

    std::vector<INPUT> ins;
    size_t curSrcPos = src.size();
    size_t extraAtCaret = 0;
    for (size_t idx = hunks.size(); idx-- > 0; ) {
        const EditHunk& h = hunks[idx];
        const size_t targetSrc = h.pos + h.delLen;
        const size_t leftSteps = (curSrcPos - targetSrc) + extraAtCaret;
        pushVk(ins, VK_LEFT, scLeft, KEYEVENTF_EXTENDEDKEY, leftSteps);
        pushVk(ins, VK_BACK, scBack, 0, h.delLen);
        pushStr(ins, h.ins);
        curSrcPos = h.pos;
        extraAtCaret = h.ins.size();
    }
    const size_t rightSteps = dst.size() - (curSrcPos + extraAtCaret);
    pushVk(ins, VK_RIGHT, scRight, KEYEVENTF_EXTENDEDKEY, rightSteps);
    SendInputBatched(ins);
}

static std::wstring BuildRetypeString(const std::wstring& polished, bool stripLead, bool stripTrail)
{
    std::wstring out = polished;
    if (stripLead)
        while (!out.empty() && IsDocSpace(out.front())) out.erase(out.begin());
    if (stripTrail)
        while (!out.empty() && IsDocSpace(out.back())) out.pop_back();
    return out;
}

// ---- In-place rewrite: surgical collapsed-caret patch or suffix retype ------
static bool RewriteViaRetype(HWND target, const std::wstring& raw, const std::wstring& polished,
                             const wchar_t** outVia = nullptr)
{
    if (g_polishCancel || !IsWindow(target) || raw.empty() || polished.empty()) return false;
    if (!IsTargetOrOwned(target, GetForegroundWindow())) return false;
    g_rewriteStage = L"retype";
    IUIAutomation* uia = UiaSingleton();
    if (!uia) return false;
    IUIAutomationElement* el = nullptr;
    if (FAILED(uia->GetFocusedElement(&el)) || !el) return false;
    bool ok = false;
    do {
        if (!ElementInTop(target, el)) { g_rewriteStage = L"retype:element-window"; break; }
        const std::wstring cls = UiaClassName(el);
        if (IsTerminalSinkClass(cls)) { g_rewriteStage = L"retype:terminal"; break; }
        const bool isEditCtx = LowerCopy(cls).find(L"native-edit-context") != std::wstring::npos;

        struct Cand { std::wstring text; bool stripLead = false; bool stripTrail = false; };
        Cand cands[2];
        int ncand = 1;
        cands[0] = { raw, false, false };
        {
            size_t w0 = 0, w1 = raw.size();
            while (w0 < w1 && IsDocSpace(raw[w0])) ++w0;
            while (w1 > w0 && IsDocSpace(raw[w1 - 1])) --w1;
            if (w0 < w1) {
                std::wstring t = raw.substr(w0, w1 - w0);
                if (t != raw) cands[ncand++] = { t, w0 > 0, w1 < raw.size() };
            }
        }

        bool typed = false;
        bool surgicalUsed = false;
        bool matched = false;
        int matchedShift = 0;
        int matchedIdx = 0;
        std::wstring kept = raw, matchedSeen, lastSeen;

        // Sub-path 1: UIA TextPattern span verification (Word, Teams, Chromium contenteditable).
        if (!isEditCtx) {
            IUnknown* pat = nullptr;
            if (SUCCEEDED(el->GetCurrentPattern(UIA_TextPatternId, &pat)) && pat) {
                IUIAutomationTextPattern* tp = nullptr;
                if (SUCCEEDED(pat->QueryInterface(IID_PPV_ARGS(&tp))) && tp) {
                    IUIAutomationTextRange* doc = nullptr;
                    tp->get_DocumentRange(&doc);
                    IUIAutomationTextRangeArray* sel = nullptr;
                    IUIAutomationTextRange* span = nullptr;
                    for (int try2 = 0; try2 < 4 && !sel; ++try2) {
                        if (SUCCEEDED(tp->GetSelection(&sel)) && sel) {
                            int c0 = 0; sel->get_Length(&c0);
                            if (c0 != 1) { sel->Release(); sel = nullptr; if (try2 < 3) Sleep(40); }
                        } else if (try2 < 3) Sleep(40);
                    }
                    if (sel) {
                        IUIAutomationTextRange* caret = nullptr;
                        if (SUCCEEDED(sel->GetElement(0, &caret)) && caret) {
                            for (int round = 0; round < 4 && !matched; ++round) {
                                if (round) {
                                    caret->Release(); caret = nullptr;
                                    Sleep(80);
                                    IUIAutomationTextRangeArray* sa = nullptr;
                                    if (SUCCEEDED(tp->GetSelection(&sa)) && sa) {
                                        int cn = 0; sa->get_Length(&cn);
                                        if (cn > 0) sa->GetElement(0, &caret);
                                        sa->Release();
                                    }
                                    if (!caret) break;
                                }
                                for (int ci = 0; ci < ncand && !matched; ++ci) {
                                    const int shifts[5] = { 0, 1, 2, -1, -2 };
                                    for (int si = 0; si < 5 && !matched; ++si) {
                                        const int shift = shifts[si];
                                        if (span) { span->Release(); span = nullptr; }
                                        if (FAILED(caret->Clone(&span)) || !span) break;
                                        span->MoveEndpointByRange(TextPatternRangeEndpoint_Start,
                                                                  caret, TextPatternRangeEndpoint_End);
                                        kept = cands[ci].text;
                                        int moved = 0;
                                        if (shift) {
                                            span->MoveEndpointByUnit(TextPatternRangeEndpoint_End,
                                                                     TextUnit_Character, -shift, &moved);
                                            if (moved != -shift && moved != shift) continue;
                                            span->MoveEndpointByRange(TextPatternRangeEndpoint_Start,
                                                                      span, TextPatternRangeEndpoint_End);
                                        }
                                        span->MoveEndpointByUnit(TextPatternRangeEndpoint_Start,
                                                                 TextUnit_Character, -(int)kept.size(), &moved);
                                        if (doc) {
                                            int cmp = 0;
                                            if (SUCCEEDED(doc->CompareEndpoints(TextPatternRangeEndpoint_Start,
                                                                                span, TextPatternRangeEndpoint_Start, &cmp)) &&
                                                cmp > 0) {
                                                continue;
                                            }
                                        }
                                        BSTR b = nullptr;
                                        std::wstring seen;
                                        if (SUCCEEDED(span->GetText(-1, &b))) { if (b) { seen = b; SysFreeString(b); } }
                                        if (EqualModNbsp(seen, kept)) {
                                            matched = true;
                                            matchedShift = shift;
                                            matchedIdx = ci;
                                            matchedSeen = seen;
                                        }
                                        lastSeen = seen;
                                    }
                                }
                            }
                            if (matched) {
                                const std::wstring toType = BuildRetypeString(
                                    polished, cands[matchedIdx].stripLead, cands[matchedIdx].stripTrail);
                                std::vector<EditHunk> hunks;
                                if (matchedSeen.size() == kept.size())
                                    BuildEditHunks(matchedSeen, toType, hunks);

                                if (EqualModNbsp(matchedSeen, toType)) {
                                    typed = true;
                                    surgicalUsed = true;
                                } else if (matchedShift == 0 && matchedSeen.size() == kept.size() &&
                                           CanSurgicalPatch(matchedSeen, toType, hunks)) {
                                    WaitForModifierRelease();
                                    if (!AnyModifierHeld() && !g_polishCancel &&
                                        IsTargetOrOwned(target, GetForegroundWindow())) {
                                        PatchViaCollapsedCaret(matchedSeen, toType, hunks);
                                        typed = true;
                                        surgicalUsed = true;
                                    } else if (AnyModifierHeld()) {
                                        g_rewriteStage = L"retype:modifier-held";
                                    }
                                } else {
                                    size_t pfx = (matchedSeen.size() == kept.size())
                                               ? CommonDocPrefix(matchedSeen, toType) : 0;
                                    std::wstring selExpect = kept;
                                    if (pfx > 0 && pfx < kept.size()) {
                                        IUIAutomationTextRange* tailSpan = nullptr;
                                        if (SUCCEEDED(span->Clone(&tailSpan)) && tailSpan) {
                                            int mvPfx = 0;
                                            tailSpan->MoveEndpointByUnit(TextPatternRangeEndpoint_Start,
                                                                         TextUnit_Character, (int)pfx, &mvPfx);
                                            BSTR bt = nullptr;
                                            std::wstring tailSeen;
                                            if (SUCCEEDED(tailSpan->GetText(-1, &bt)) && bt) {
                                                tailSeen = bt;
                                                SysFreeString(bt);
                                            }
                                            if (mvPfx == (int)pfx && EqualModNbsp(tailSeen, kept.substr(pfx))) {
                                                span->Release();
                                                span = tailSpan;
                                                tailSpan = nullptr;
                                                selExpect = kept.substr(pfx);
                                            } else {
                                                pfx = 0;
                                            }
                                            if (tailSpan) tailSpan->Release();
                                        } else {
                                            pfx = 0;
                                        }
                                    } else {
                                        pfx = 0;
                                    }

                                    ULONGLONG sinceDeliver = GetTickCount64() - g_lastDeliverDoneAt.load();
                                    if (sinceDeliver < 115) Sleep((DWORD)(115 - sinceDeliver));

                                    bool guard = false;
                                    if (FAILED(span->Select())) {
                                        g_rewriteStage = L"retype:select-refused";
                                    } else {
                                        for (int try3 = 0; try3 < 5 && !guard; ++try3) {
                                            IUIAutomationTextRangeArray* s2 = nullptr;
                                            if (SUCCEEDED(tp->GetSelection(&s2)) && s2) {
                                                int c3 = 0; s2->get_Length(&c3);
                                                for (int i = 0; i < c3 && !guard; ++i) {
                                                    IUIAutomationTextRange* r3 = nullptr;
                                                    if (SUCCEEDED(s2->GetElement(i, &r3)) && r3) {
                                                        BSTR b3 = nullptr;
                                                        std::wstring now;
                                                        if (SUCCEEDED(r3->GetText(-1, &b3))) { if (b3) { now = b3; SysFreeString(b3); } }
                                                        r3->Release();
                                                        if (EqualModNbsp(now, selExpect) || EqualModNbsp(now, raw) ||
                                                            EqualModNbsp(now, kept))
                                                            guard = true;
                                                    }
                                                }
                                                s2->Release();
                                            }
                                            if (!guard && try3 < 4) Sleep(25);
                                        }
                                        if (!guard) g_rewriteStage = L"retype:selection-not-held";
                                    }
                                    if (guard && !g_polishCancel && IsTargetOrOwned(target, GetForegroundWindow())) {
                                        WaitForModifierRelease();
                                        SendUnicodeBatch(toType.substr(pfx));
                                        typed = true;
                                    }
                                }
                            }
                            caret->Release();
                        } else {
                            g_rewriteStage = L"retype:no-selection";
                        }
                        sel->Release();
                    } else {
                        g_rewriteStage = L"retype:no-selection";
                    }
                    if (span) span->Release();
                    if (doc) doc->Release();
                    tp->Release();
                }
                pat->Release();
            } else {
                g_rewriteStage = L"retype:no-text-pattern";
            }
        }

        // Sub-path 2: Keyboard surgical / suffix replacement (VS Code EditContext & WebView2).
        int usedIdx = matchedIdx;
        // The tail-match poll below is the real safety check; this window only
        // keeps the fallback from acting long after dictation ended. It must
        // outlast the drain + model-wait pipeline (up to 8 s), or patch mode
        // silently degrades on every session.
        if (!typed && !g_polishCancel && g.state != kOn &&
            IsTargetOrOwned(target, GetForegroundWindow()) &&
            (GetTickCount64() - g_lastDeliverDoneAt.load() <= 12000)) {
            bool kbVerified = (matched && matchedShift == 0);
            if (!kbVerified && (isEditCtx || lastSeen.empty())) {
                // SendInput returns before the target processes the last
                // keystrokes, so a prefix-only read is still landing, not a
                // mismatch; give it up to 2 s before declaring one.
                for (int poll = 0; poll < 40 && !kbVerified; ++poll) {
                    if (poll) Sleep(50);
                    std::wstring cur = StripZeroWidth(ReadElementText(el));
                    while (!cur.empty() && (cur.back() == L'\r' || cur.back() == L'\n'))
                        cur.pop_back();
                    if (cur.empty()) continue;
                    lastSeen = cur;
                    for (int ci = 0; ci < ncand && !kbVerified; ++ci) {
                        const std::wstring& c = cands[ci].text;
                        if (c.empty() || c.find_first_of(L"\r\n") != std::wstring::npos) continue;
                        if (cur.size() >= c.size() &&
                            EqualModNbsp(cur.substr(cur.size() - c.size()), c)) {
                            kept = c;
                            usedIdx = ci;
                            kbVerified = true;
                        } else if (isEditCtx && c.size() >= 4) {
                            size_t pos = cur.find(c);
                            if (pos != std::wstring::npos && cur.find(c, pos + 1) == std::wstring::npos) {
                                bool tailSafe = (c.size() >= 10);
                                if (!tailSafe) {
                                    tailSafe = true;
                                    for (size_t k = pos + c.size(); k < cur.size(); ++k)
                                        if (iswalnum(cur[k])) { tailSafe = false; break; }
                                }
                                if (tailSafe) {
                                    kept = c;
                                    usedIdx = ci;
                                    kbVerified = true;
                                }
                            }
                        }
                    }
                }
            }
            if (kbVerified && kept.find_first_of(L"\r\n") == std::wstring::npos) {
                const std::wstring toType = BuildRetypeString(
                    polished, cands[usedIdx].stripLead, cands[usedIdx].stripTrail);
                std::vector<EditHunk> hunks;
                BuildEditHunks(kept, toType, hunks);
                if (EqualModNbsp(kept, toType)) {
                    typed = true;
                    surgicalUsed = true;
                } else {
                    WaitForModifierRelease();
                    if (!AnyModifierHeld() && !g_polishCancel && IsTargetOrOwned(target, GetForegroundWindow())) {
                        if (CanSurgicalPatch(kept, toType, hunks)) {
                            PatchViaCollapsedCaret(kept, toType, hunks);
                            typed = true;
                            surgicalUsed = true;
                        } else {
                            size_t pfx = IsBmpNavSafe(kept) ? CommonDocPrefix(kept, toType) : 0;
                            if (pfx > kept.size()) pfx = 0;
                            SelectCharsLeft(CodepointCount(kept.substr(pfx)));
                            if (!g_polishCancel && IsTargetOrOwned(target, GetForegroundWindow())) {
                                SendUnicodeBatch(toType.substr(pfx));
                                typed = true;
                            }
                        }
                    } else if (AnyModifierHeld()) {
                        g_rewriteStage = L"retype:modifier-held";
                    }
                }
            } else if (!matched) {
                g_rewriteStage = L"retype:span-mismatch";
                if (g_suiteRun)
                    Log(L"WARN", L"polish: span want(" + std::to_wstring(kept.size()) + L")=[" + kept +
                               L"] got(" + std::to_wstring(lastSeen.size()) + L")=[" + lastSeen + L"]");
                Log(L"WARN", L"polish: the span behind the caret is not the dictated text; left as typed");
            }
        } else if (!typed && !matched) {
            if (wcscmp(g_rewriteStage, L"retype") == 0) g_rewriteStage = L"retype:span-mismatch";
            Log(L"WARN", L"polish: the span behind the caret is not the dictated text; left as typed");
        }

        if (!typed) break;
        if (outVia) *outVia = surgicalUsed ? L"surgical" : L"retype";

        // Read back what the focused surface holds now. Give the target a brief moment to
        // commit the injected keystrokes first so poll #0 does not read pre-retype state.
        const std::wstring toType = BuildRetypeString(
            polished, cands[usedIdx].stripLead, cands[usedIdx].stripTrail);
        const std::wstring polCore = TrimDocSpace(toType);
        const std::wstring rawCore = TrimDocSpace(kept);
        Sleep(30);
        bool verified = false, stillRaw = false;
        for (int attempt = 0; attempt < 6; ++attempt) {
            std::wstring after = ReadElementText(el);
            if (after.empty()) after = ReadTargetText(target);
            if (after.empty()) break;
            std::wstring afterClean = TrimDocSpace(after);
            if (!polCore.empty() && afterClean.size() >= polCore.size() &&
                EqualModNbsp(afterClean.substr(afterClean.size() - polCore.size()), polCore)) {
                verified = true;
                stillRaw = false;
                break;
            }
            if (isEditCtx && !polCore.empty() && polCore != rawCore &&
                afterClean.find(polCore) != std::wstring::npos &&
                afterClean.find(rawCore) == std::wstring::npos) {
                verified = true;
                stillRaw = false;
                break;
            }
            stillRaw = (!rawCore.empty() && afterClean.size() >= rawCore.size() &&
                        EqualModNbsp(afterClean.substr(afterClean.size() - rawCore.size()), rawCore));
            if (attempt < 5) Sleep(45);
        }
        Log(verified ? L"INFO" : (stillRaw ? L"WARN" : L"INFO"),
            verified ? L"polish: retyped the dictated span with the corrected sentence"
                     : (stillRaw ? L"polish: retype refused; text left as typed"
                                 : L"polish: retyped the span (surface does not read back, unverified)"));
        ok = verified || !stillRaw;
    } while (false);
    el->Release();
    return ok;
}

// Does this surface expose a text or value pattern well enough for the dictated span
// to be verified and retyped? Excludes read-only fields and PTY terminal sinks.
static bool FocusedUiaTextSelectable(HWND target)
{
    IUIAutomation* uia = UiaSingleton();
    if (!uia) return false;
    IUIAutomationElement* el = nullptr;
    if (FAILED(uia->GetFocusedElement(&el)) || !el) return false;
    bool ok = false;
    do {
        if (!ElementInTop(target, el)) break;
        const std::wstring cls = UiaClassName(el);
        if (g_debug) {
            wchar_t b[200];
            swprintf_s(b, L"capability probe: focused element class=%ls", cls.c_str());
            Log(L"INFO", b);
        }
        if (IsTerminalSinkClass(cls)) break;
        bool hasSurface = false;
        IUnknown* pat = nullptr;
        if (SUCCEEDED(el->GetCurrentPattern(UIA_TextPatternId, &pat)) && pat) {
            hasSurface = true;
            pat->Release();
        }
        IUnknown* v = nullptr;   // a field that advertises a value and calls itself read-only stays untouched
        if (SUCCEEDED(el->GetCurrentPattern(UIA_ValuePatternId, &v)) && v) {
            IUIAutomationValuePattern* vp = nullptr;
            if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&vp)))) {
                BOOL ro = FALSE;
                if (SUCCEEDED(vp->get_CurrentIsReadOnly(&ro)) && ro) {
                    vp->Release();
                    v->Release();
                    break;
                }
                hasSurface = true;
                vp->Release();
            }
            v->Release();
        }
        ok = hasSurface;
    } while (false);
    el->Release();
    return ok;
}

// UIA calls into a misbehaving provider can block for seconds, so the query runs
// on its own MTA thread and waits at most 2500 ms. Heap-allocated and ref-counted
// so a slow or hung provider can never write onto a caller's dead stack frame.
struct CapResult { bool oneShot = false; bool retype = false; };
struct CapProbe {
    HWND top = nullptr;
    std::atomic<int> refs{ 2 };
    bool oneShot = false;
    bool retype  = false;
    HANDLE done  = nullptr;
    void Release() {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (done) CloseHandle(done);
            delete this;
        }
    }
};

static DWORD WINAPI CapProbeThread(LPVOID p)
{
    ComMtaScope com;
    CapProbe* c = (CapProbe*)p;
    c->oneShot = FocusedUiaValueWritable(c->top);
    c->retype  = FocusedUiaTextSelectable(c->top);
    if (g_debug) {
        wchar_t b[160];
        swprintf_s(b, L"capability probe: oneShot=%d retype=%d", c->oneShot ? 1 : 0, c->retype ? 1 : 0);
        Log(L"INFO", b);
    }
    if (c->done) SetEvent(c->done);
    c->Release();
    return 0;
}

static CapResult ProbeTargetCapabilities(HWND top)
{
    CapResult res{};
    if (!top || !IsWindow(top)) return res;
    HWND fe = FocusedEditOf(top);
    if (fe) {
        wchar_t cls[32]{};
        GetClassNameW(fe, cls, 32);
        // See RewriteViaReplaceSel: D2DPT hosts answer class checks but refuse
        // real work; declare them unsupported up front so the session keeps the
        // speech model's own punctuation and the closing-period rule.
        if (wcsstr(cls, L"D2DPT") || wcsstr(cls, L"d2dpt")) return res;
        if (_wcsicmp(cls, L"Edit") == 0 || wcsstr(cls, L"RICHEDIT")) {
            res.oneShot = true;
            return res;
        }
        // Scintilla (Notepad++) exposes no UIA Text/Value patterns, so the UIA
        // probe below would reject it. Its retype route is keyboard-based with
        // WM_GETTEXT read-back, which Scintilla supports.
        if (_wcsicmp(cls, L"Scintilla") == 0) {
            res.retype = true;
            return res;
        }
    }
    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!evt) return res;
    auto* probe = new CapProbe{};
    probe->top  = top;
    probe->done = evt;
    HANDLE th = CreateThread(nullptr, 0, CapProbeThread, probe, 0, nullptr);
    if (!th) {
        probe->Release();   // worker ref
        probe->Release();   // caller ref
        return res;
    }
    CloseHandle(th);
    if (WaitForSingleObject(probe->done, 2500) == WAIT_OBJECT_0) {
        res.oneShot = probe->oneShot;
        res.retype  = probe->retype;
    } else {
        // A cold UIA provider (freshly launched app) can take longer than a
        // probe window to answer; timing out here silently demotes patch mode
        // to speech-model punctuation for the whole session.
        Log(L"WARN", L"capability probe: timed out after 2500 ms; target treated as no-rewrite");
    }
    probe->Release();
    return res;
}

// Should the punctuation model run for this session at all? Yes if any rewrite route
// exists - the one-shot replace, or selecting the dictated span and retyping it. The
// second route is what Chromium/Electron editors and chat boxes accept after they
// refuse a value write, so VS Code and Teams keep polish instead of losing it.
static bool TargetSupportsPolish(HWND top)
{
    CapResult r = ProbeTargetCapabilities(top);
    return r.oneShot || r.retype;
}

// Both the separator read and the capability decision run here in the MTA so TurnOn
// opens the microphone immediately and the UI thread never blocks on accessibility.
static DWORD WINAPI ModeProbeThread(LPVOID p)
{
    ComMtaScope com;
    ModeProbeCtx* ctx = (ModeProbeCtx*)p;
    const int pm = g_activePolishMode.load();
    if (g_sessionGen == ctx->gen)
        PrimeSessionSeparator(ctx->target);
    bool ok = false;
    if (pm == kPolishStream) {
        ok = true;
    } else if (pm == kPolishPatch) {
        ok = TargetSupportsPolish(ctx->target);
    }
    if (g_sessionGen == ctx->gen) {
        g_sessionPolish = ok;
        g_probePending = false;
    }
    delete ctx;
    if (pm == kPolishStream) {
        Log(L"INFO", L"polish mode: Auto-Correct While Dictating (in-memory lookbehind stream)");
    } else if (pm == kPolishPatch) {
        Log(L"INFO", ok
            ? L"polish mode: punctuation model (target supports a rewrite)"
            : L"polish mode: speech-model punctuation (target supports no rewrite route)");
    } else {
        Log(L"INFO", L"polish mode: speech-model punctuation (polish disabled)");
    }
    return 0;
}

struct PolishJob { HWND target; std::wstring text; unsigned long long gen = 0; };

static void TypeClosingPeriodFallback(HWND target)
{
    if (!g_uttStarted || g_polishCancel || g.state == kOn) return;
    wchar_t last = 0;
    { std::lock_guard<std::mutex> il(g_injectMu); last = g_lastInjected; }
    if (ClosingPeriodOwed(target, last)) {
        g_drainActive = true;
        QueueInject(L".", false);
        Log(L"INFO", L"polish fallback: closing period typed instead");
        ULONGLONG pl = GetTickCount64() + 800;
        for (;;) {
            bool idle = false;
            { std::lock_guard<std::mutex> il(g_injectMu); idle = g_injectQ.empty(); }
            { std::lock_guard<std::mutex> pl2(g_polishMu); if (idle && !g_delivering) break; }
            if (GetTickCount64() > pl) {
                Log(L"WARN", L"polish fallback: closing period still queued at close");
                break;
            }
            Sleep(20);
        }
        g_drainActive = false;
    }
}

static DWORD WINAPI PolishThread(LPVOID p)
{
    ComMtaScope com;
    struct ActiveGuard { ~ActiveGuard() { g_polishActive = false; } } activeGuard;
    auto* job = (PolishJob*)p;
    if (job->gen == g_sessionGen.load()) {
        g_polishCancel = false;
    } else {
        Log(L"INFO", L"polish: cancelled by a new dictation session");
        delete job;
        return 0;
    }

    // A dictation right after launch can finish before the 641 MB punctuation model
    // has finished loading on PolishInitThread; wait briefly rather than dropping polish.
    for (ULONGLONG w0 = GetTickCount64();
         !punct::Ready() && g_polishLoading && !g_polishCancel &&
         job->gen == g_sessionGen.load() && g.state != kOn &&
         GetTickCount64() - w0 < 8000; ) {
        Sleep(50);
    }
    if (!punct::Ready()) {
        Log(L"INFO", L"polish skipped: model not ready yet");
        if (job->gen == g_sessionGen.load()) TypeClosingPeriodFallback(job->target);
        delete job;
        return 0;
    }

    std::wstring out;
    ULONGLONG t0 = GetTickCount64();
    try { out = punct::Polish(job->text); } catch (...) { out.clear(); }
    if (!out.empty() && !job->text.empty()) {
        // Ensure a finished utterance ends with a closing sentence mark when the model left
        // the final word bare (e.g. an open-looking noun phrase at user stop).
        if (iswalnum(out.back())) out.push_back(L'.');
        // The model trims; whitespace the user actually dictated at the span
        // edges (typically the leading space that joins this session to the
        // previous one) stays visible - the rewrite replaces those characters,
        // so it must re-emit them.
        if (IsDocSpace(job->text.front()) && !IsDocSpace(out.front()))
            out.insert(out.begin(), L' ');
        if (IsDocSpace(job->text.back()) && !IsDocSpace(out.back()))
            out.push_back(L' ');
    }
    ULONGLONG dt = GetTickCount64() - t0;

    wchar_t b[192];
    if (g_polishCancel || job->gen != g_sessionGen.load() || g.state == kOn) {
        Log(L"INFO", L"polish: cancelled by a new dictation session");
        delete job; return 0;
    }
    if (out.empty()) {
        Log(L"INFO", L"polish: model failed, text left as typed");
        TypeClosingPeriodFallback(job->target);
        delete job; return 0;
    }
    if (EqualModNbsp(out, job->text)) {
        g_suitePolished = true;
        {
            std::lock_guard<std::mutex> il(g_injectMu);
            if (!g_uttStarted && !out.empty()) {
                g_docTail = out.back();
                g_lastInjected = out.back();
            }
        }
        delete job;
        return 0;
    }
    if (!job->target || !IsWindow(job->target) || !IsTargetOrOwned(job->target, GetForegroundWindow())) {
        Log(L"INFO", L"polish: target window is no longer foreground, text left as typed");
        delete job; return 0;
    }
    ULONGLONG t1 = GetTickCount64();
    bool oneShot = RewriteViaReplaceSel(job->target, job->text, out);
    const wchar_t* via = L"replace-sel";
    if (!oneShot) {
        oneShot = RewriteViaUIAValue(job->target, job->text, out);
        via = L"uia-value";
    }
    if (!oneShot) {
        const wchar_t* retypeVia = L"retype";
        oneShot = RewriteViaRetype(job->target, job->text, out, &retypeVia);
        if (oneShot) via = retypeVia;
    }
    ULONGLONG dt2 = GetTickCount64() - t1;
    if (LogTextEnabled()) {
        // Raw in / polished out under the same diagnostic switch as the inject
        // lines: app.log carries words only when the user opts into LogText.
        Log(L"INFO", (L"polish raw: " + job->text).c_str());
        if (oneShot) Log(L"INFO", (L"polish out: " + out).c_str());
    }
    if (oneShot) {
        g_suitePolished = true;
        {
            std::lock_guard<std::mutex> il(g_injectMu);
            if (!g_uttStarted && !out.empty()) {
                g_docTail = out.back();
                g_lastInjected = out.back();
            }
        }
        swprintf_s(b, L"polish: %zu chars -> %zu via %ls in %llu ms (model %llu ms)",
                   job->text.size(), out.size(), via,
                   (unsigned long long)dt2, (unsigned long long)dt);
    } else {
        swprintf_s(b, L"polish: no one-shot rewrite (%ls refused, model %llu ms); text left as typed",
                   g_rewriteStage, (unsigned long long)dt);
    }
    Log(oneShot ? L"INFO" : L"WARN", b);
    if (!oneShot)
        TypeClosingPeriodFallback(job->target);
    delete job;
    return 0;
}

// Single stop path. Anything that ends dictation — the user, device loss, focus loss — goes
// through here so the teardown order is identical.
static void StopDictation(const wchar_t* why, bool userInitiated)
{
    if (g.state != kOn) return;
    HideEyeball();
    if (userInitiated)
    {
        // When the USER stops, the words still in flight are the end of their
        // sentence, not stale speech. Close the microphone and let the inference thread decode
        // what it already has; the injector types it (drainActive), the drain completes only
        // when the document has the words, and only then does the polish pass see the session.
        // Bounded by drainUntil so a slow decoder can never type long after the click.
        CloseCapture();
        if (!g_engine.active) {      // engine already gone: nothing will ever drain, so drop
            ClearInjectQueue();
            DropPendingAudio();
            SetState(kOff);
            Log(L"INFO", std::wstring(L"dictation off: ") + why);
            return;
        }
        g_drainActive = true;        // injector accepts the tail while the app is already Off
        {
            std::lock_guard<std::mutex> lk(g_engine.mu);
            g_engine.drain = true;
            g_engine.drainPolish = g_sessionPolish;
            g_engine.drainUntil = GetTickCount64() + 2000;
        }
        g_engine.cv.notify_all();
        SetState(kOff);
        Log(L"INFO", std::wstring(L"dictation off (draining tail): ") + why);
        return;
    }
    ResetStreamPolish();
    ClearInjectQueue();
    DropPendingAudio();
    CloseCapture();
    SetState(kOff);
    Log(L"INFO", std::wstring(L"dictation off: ") + why);
}

static void Toggle()
{
    if (g.state == kLoading) {
        Log(L"INFO", L"toggle ignored while loading");
        return;
    }
    if (g.state == kOn) {
        StopDictation(L"capture closed by the user", true);
    } else {
        // The click that took focus from the document also arrives here as a tray click. Without
        // this the guard stops dictation and the same click immediately turns it back on.
        if (GetTickCount64() - g.autoStopAt < 500) {
            Log(L"INFO", L"toggle ignored: it is the click that just ended dictation");
            return;
        }
        TurnOn();
    }
}

static bool StartupShortcutPath(std::wstring& out)
{
    wchar_t dir[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_STARTUP, nullptr, 0, dir))) return false;
    out = std::wstring(dir) + L"\\Tiro.lnk";
    return true;
}

// Per-user autostart, the honest way: one .lnk to this exe in the user's
// Startup folder (roaming profile). No registry Run key, no scripts, no admin.
static void StartupToggle()
{
    std::wstring lnk;
    if (!StartupShortcutPath(lnk)) {
        Log(L"WARN", L"startup: cannot resolve the user Startup folder");
        Notify(L"Could not find your Startup folder.");
        return;
    }
    if (GetFileAttributesW(lnk.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (DeleteFileW(lnk.c_str()))
            Log(L"INFO", L"startup: shortcut removed - " + lnk);
        else
            Log(L"WARN", L"startup: could not remove shortcut - " + lnk);
        return;
    }
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(g.hInst, exe, MAX_PATH);   // wherever this copy lives
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr)) {
        IShellLinkW* link = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_IShellLinkW, (void**)&link))) {
            link->SetPath(exe);
            link->SetWorkingDirectory(exe);       // so models\ beside the exe resolves
            link->SetDescription(L"Tiro dictation");
            IPersistFile* pf = nullptr;
            if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, (void**)&pf))) {
                hr = pf->Save(lnk.c_str(), TRUE);
                pf->Release();
            }
            link->Release();
        }
        CoUninitialize();
    }
    if (SUCCEEDED(hr))
        Log(L"INFO", L"startup: shortcut created - " + lnk);
    else {
        Log(L"WARN", L"startup: could not create shortcut");
        Notify(L"Could not create the Startup shortcut.");
    }
}

// Restart without scripting: hand a fresh copy of ourselves an inherited
// handle to OUR process object - the kernel signals it exactly when we exit,
// so the child takes the tray slot (and the single-instance mutex) cleanly.
static void RelaunchAndExit()
{
    if (g.state == kOn) SetState(kOff);
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(g.hInst, exe, MAX_PATH);
    // Nothing is inherited by the replacement instance. The child is told this process's id and
    // opens it for synchronisation itself, which needs no handle sharing at all. Two alternatives
    // were tried and measured: bInheritHandles=TRUE handed over every inheritable handle in the
    // process (how the old code behaved), and adding PROC_THREAD_ATTRIBUTE_HANDLE_LIST did not
    // restrict it - a child still received an unlisted event and could signal it.
    wchar_t cmd[MAX_PATH + 64]{};
    swprintf_s(cmd, L"\"%s\" --wait-pid %lu", exe, (unsigned long)GetCurrentProcessId());
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE,
                             DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                             nullptr, nullptr, &si, &pi);
    if (!ok) {
        Log(L"WARN", L"restart: could not launch the new instance");
        Notify(L"Could not restart.");
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Log(L"INFO", L"restart: new instance launched; exiting");
    DestroyWindow(g.hwnd);
}

static void HandleCommand(UINT cmd)
{
    if (cmd == IDM_RESTART) { RelaunchAndExit(); return; }
    if (cmd == IDM_STARTUP) { StartupToggle(); return; }
    if (cmd == IDM_EXIT) {
        Log(L"INFO", L"exit requested from tray menu");
        DestroyWindow(g.hwnd);
        return;
    }
    if (cmd == IDM_ABOUT) {
        // Stop through the one stop path: SetState(kOff) alone left the microphone open.
        if (g.state == kOn) StopDictation(L"a dialog was opened");
        DialogBoxW(g.hInst, MAKEINTRESOURCEW(IDD_ABOUT), g.hwnd, AboutProc);
        return;
    }
    if (cmd == IDM_HOTKEY) {
        if (g.state == kOn) StopDictation(L"a dialog was opened");
        HotkeyCtx ctx{};
        DialogBoxParamW(g.hInst, MAKEINTRESOURCEW(IDD_HOTKEY), g.hwnd, HotkeyProc, (LPARAM)&ctx);
        return;
    }
    if (cmd == IDM_EYE) {
        bool show = RegGetDword(L"ShowEye", 1) != 0;
        RegSetDword(L"ShowEye", show ? 0 : 1);
        if (show) HideEyeball();   // switching off mid-dictation: gone right now
        Log(L"INFO", show ? L"eyeball animation disabled from tray menu"
                          : L"eyeball animation enabled from tray menu");
        return;
    }
    if (cmd == IDM_POLISH_OFF || cmd == IDM_POLISH_PATCH || cmd == IDM_POLISH_STREAM) {
        if (cmd == IDM_POLISH_OFF) {
            RegSetDword(L"Polish", 0);
            Log(L"INFO", L"punctuation mode set to Built-in (model off; applies on next dictation)");
        } else if (cmd == IDM_POLISH_PATCH) {
            RegSetDword(L"Polish", 1);
            RegSetDword(L"PolishStyle", 0);
            EnsurePolishInit();
            Log(L"INFO", L"punctuation mode set to Auto-Correct After Dictating (in-place patch at stop; applies on next dictation)");
        } else {
            RegSetDword(L"Polish", 1);
            RegSetDword(L"PolishStyle", 1);
            EnsurePolishInit();
            Log(L"INFO", L"punctuation mode set to Auto-Correct While Dictating (lookbehind; applies on next dictation)");
        }
        if (g.state != kOn) {
            const PolishMode pm = ReadRegistryPolishMode();
            g_activePolishMode = pm;
            g_polishEnabled = (pm != kPolishOff);
        }
        return;
    }
    if (cmd == IDM_MIC_DEFAULT) {
        ApplyDeviceChange(L"", L"system default");
        return;
    }
    if (cmd >= IDM_MIC_FIRST && cmd <= IDM_MIC_LAST) {
        size_t i = cmd - IDM_MIC_FIRST;
        if (i < g.devices.size())
            ApplyDeviceChange(g.devices[i].id, g.devices[i].name);
        return;
    }
    if (cmd >= IDM_MODEL_FIRST && cmd <= IDM_MODEL_LAST) {
        size_t i = cmd - IDM_MODEL_FIRST;
        if (i < g.models.size()) {
            if (g.models[i].folder != g.modelFolder) {
                if (g.state == kOn) StopDictation(L"the model was changed");
                UnloadEngine();
                g.modelFolder = g.models[i].folder;
                RegSetStr(L"ModelFolder", g.modelFolder);
                Log(L"INFO", L"model selected: " + g.models[i].name +
                             L" (loads at the next dictation start)");
            }
        }
        return;
    }
}

static void ShowMenu()
{
    g.devices = EnumDevices();
    g.models  = EnumModels();

    HMENU root = CreatePopupMenu();
    HMENU mic  = CreatePopupMenu();
    HMENU mdl  = CreatePopupMenu();
    HMENU pol  = CreatePopupMenu();

    if (g.devices.empty()) {
        AppendMenuW(mic, MF_STRING | MF_GRAYED, 0, L"(no microphones)");
    } else {
        AppendMenuW(mic, MF_STRING | (g.deviceId.empty() ? MF_CHECKED : 0), IDM_MIC_DEFAULT,
                    L"(System default)");
        for (size_t i = 0; i < g.devices.size() && i < 90; ++i) {
            UINT flags = MF_STRING | ((g.deviceId == g.devices[i].id) ? MF_CHECKED : 0);
            AppendMenuW(mic, flags, IDM_MIC_FIRST + (UINT)i, g.devices[i].name.c_str());
        }
    }

    if (g.models.empty()) {
        AppendMenuW(mdl, MF_STRING | MF_GRAYED, 0, L"(no models found)");
    } else {
        for (size_t i = 0; i < g.models.size() && i < 90; ++i) {
            bool active = g.modelFolder.empty() ? (i == 0) : (g.models[i].folder == g.modelFolder);
            AppendMenuW(mdl, MF_STRING | (active ? MF_CHECKED : 0), IDM_MODEL_FIRST + (UINT)i,
                        g.models[i].name.c_str());
        }
    }

    const PolishMode curPol = ReadRegistryPolishMode();
    AppendMenuW(pol, MF_STRING | (curPol == kPolishOff    ? MF_CHECKED : 0),
                IDM_POLISH_OFF,    L"Built-in (Punctuation Model Off)");
    AppendMenuW(pol, MF_STRING | (curPol == kPolishPatch  ? MF_CHECKED : 0),
                IDM_POLISH_PATCH,  L"Auto-Correct After Dictating");
    AppendMenuW(pol, MF_STRING | (curPol == kPolishStream ? MF_CHECKED : 0),
                IDM_POLISH_STREAM, L"Auto-Correct While Dictating");

    UINT enable = (g.state == kLoading) ? MF_GRAYED : 0;
    AppendMenuW(root, MF_POPUP | enable, (UINT_PTR)mic, L"Select Microphone");
    AppendMenuW(root, MF_POPUP | enable, (UINT_PTR)mdl, L"Select Model");
    AppendMenuW(root, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(root, MF_STRING, IDM_HOTKEY, L"Configure Hotkey\u2026");
    AppendMenuW(root, MF_STRING | (RegGetDword(L"ShowEye", 1) == 0 ? MF_CHECKED : 0),
                IDM_EYE, L"Disable Eyeball Animation");
    AppendMenuW(root, MF_POPUP, (UINT_PTR)pol, L"Punctuation");
    std::wstring startupLnk;
    const bool startupOn = StartupShortcutPath(startupLnk) &&
                           GetFileAttributesW(startupLnk.c_str()) != INVALID_FILE_ATTRIBUTES;
    AppendMenuW(root, MF_STRING | (startupOn ? MF_CHECKED : 0),
                IDM_STARTUP, L"Enable at Startup");
    AppendMenuW(root, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(root, MF_STRING, IDM_RESTART, L"Restart");
    AppendMenuW(root, MF_STRING, IDM_ABOUT, L"About");
    AppendMenuW(root, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(g.hwnd);
    UINT cmd = TrackPopupMenu(root, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                              pt.x, pt.y, 0, g.hwnd, nullptr);
    PostMessageW(g.hwnd, WM_NULL, 0, 0);
    DestroyMenu(root);

    if (cmd) HandleCommand(cmd);
}

// ---------------------------------------------------------------- window

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP) { Toggle(); return 0; }
        if (LOWORD(lp) == WM_RBUTTONUP) { ShowMenu(); return 0; }
        return 0;

    case WM_APP_RUNNING:
        Log(L"INFO", L"second instance was refused: already running");
        return 0;

    case WM_APP_TEST_ABOUT:
        if (g.state == kOn) StopDictation(L"a dialog was opened");
        DialogBoxW(g.hInst, MAKEINTRESOURCEW(IDD_ABOUT), g.hwnd, AboutProc);
        if (g_debug) PostQuitMessage(0);      // a diagnostic command ends with its dialog
        return 0;

    case WM_APP_TEST_STARTUP:
        StartupToggle();
        if (g_debug) PostQuitMessage(0);
        return 0;

    case WM_APP_SUITE_STOP:
        // Stop exactly as a user would, so the polish pass (if enabled) is exercised too.
        if (g.state == kOn) StopDictation(L"app suite", true);
        g_suiteWaitTicks = 0;
        SetTimer(hwnd, IDT_SUITE_CHECK, 1500, nullptr);
        return 0;
    case WM_APP_SUITE_CHECK:
        SuiteCheck();
        return 0;
    case WM_APP_TEST_RESTART:
        RelaunchAndExit();
        return 0;

    case WM_APP_TEST_NOTIFY:
        Notify(L"This is a test notification. It disappears after five seconds.");
        if (g_debug) SetTimer(hwnd, IDT_DEBUGQUIT, 6000, nullptr);   // outlive the popup, then exit
        return 0;

    case WM_APP_TEST_HOTKEY: {
        if (g.state == kOn) StopDictation(L"a dialog was opened");
        HotkeyCtx ctx{};
        DialogBoxParamW(g.hInst, MAKEINTRESOURCEW(IDD_HOTKEY), g.hwnd, HotkeyProc, (LPARAM)&ctx);
        if (g_debug) PostQuitMessage(0);
        return 0;
    }

    case WM_APP_DEVICE_LOST:
        HideEyeball();
        StopEngine();
        CloseCapture();
        SetState(kOff);
        Log(L"WARN", L"microphone lost: capture stopped, dictation off");
        Notify(L"The microphone used for transcription was lost. Dictation stopped.");
        return 0;

    case WM_APP_FOCUS_LOST:
        if (g.state == kOn) {
            wchar_t title[128]{};
            if (g.target) GetWindowTextW(g.target, title, 128);
            g.autoStopAt = GetTickCount64();
            StopDictation(L"the target window lost focus");
            Notify(std::wstring(L"Dictation stopped: \"") + title + L"\" lost focus.");
        }
        return 0;

    case WM_APP_POLISH: {
        HWND target = g.target;
        std::wstring text;
        {   // let a segment that is mid-SendUnicode finish before the text is taken
            std::unique_lock<std::mutex> lk(g_polishMu);
            g_polishCv.wait_for(lk, std::chrono::seconds(3), [] { return !g_delivering; });
            text.swap(g_sessionText);
            // The polish worker now owns the text, so the suite would lose the record of what this
            // session actually typed - and judge a passing run on the closing period alone.
            if (g_suiteRun && g_suiteSent.empty()) g_suiteSent = text;
        }
        if (text.empty()) return 0;
        g_polishActive = true;
        auto* job = new PolishJob{ target, std::move(text), g_sessionGen.load() };
        HANDLE th = CreateThread(nullptr, 0, PolishThread, job, 0, nullptr);
        if (th) CloseHandle(th);
        else { g_polishActive = false; delete job; }
        return 0;
    }

    case WM_APP_POLISH_MISSING:
        // The model ships inside the zip; reaching this means the folder was
        // deleted or an unzip stopped early. Say what to restore, once.
        Notify(L"Punctuation model is missing from the Tiro folder. "
               L"Restore models\\punctuation beside Tiro.exe, then restart Tiro.");
        return 0;

    case WM_APP_ENGINE_READY:
        Log(L"INFO", L"engine ready");
        if (g.state == kLoading) SetState(kOff);
        return 0;

    case WM_APP_ENGINE_FAIL:
        Log(L"ERROR", L"engine failed to load");
        Notify(L"Transcription engine failed to load. See the log file.");
        if (g.state != kLoading) {     // runtime death: stop and fall back to Off
            StopEngine();
            CloseCapture();
            SetState(kOff);
        }
        return 0;                      // at startup we stay in Loading (pale loading arc), Exit only

    case WM_TIMER:
        if (wp == IDT_DEBUGQUIT) { KillTimer(hwnd, IDT_DEBUGQUIT); PostQuitMessage(0); return 0; }
        if (wp == IDT_WATCH) { WatchForeground(); return 0; }
        if (wp == IDT_EYE) {
            EyeballTick();
            return 0;
        }
        if (wp == IDT_SUITE_CHECK) {
            if ((g_drainActive || g_polishActive) && ++g_suiteWaitTicks < 40) {
                SetTimer(hwnd, IDT_SUITE_CHECK, 250, nullptr);
                return 0;
            }
            KillTimer(hwnd, IDT_SUITE_CHECK);
            SuiteCheck();
            return 0;
        }
        if (wp == IDT_METER) {
            // The meter keeps the eye's gain honest: CaptureThread high-passes out DC offset
            // and mains/fan hum; avgRms tracks the ambient hum envelope itself (not just
            // troughs) when below speech level - and also steps up if unbroken fan hum stays
            // elevated across 1.6 s - so background hum never pins the lens open; refRms skips
            // the first 180 ms open/hotkey pop window and slew-limits jumps. The eye itself is
            // shown and hidden by the state, never by this timer.
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG openTick = g_audio.openTick.load(std::memory_order_relaxed);
            const ULONGLONG pktTick  = g_audio.lastPacketTick.load(std::memory_order_relaxed);
            const double cur = (pktTick && now - pktTick <= 150)
                             ? g_audio.rms.load(std::memory_order_relaxed) : 0.0;
            const double r = (std::max)(cur, g_audio.meterRms.exchange(0.0, std::memory_order_relaxed));

            if (!openTick || now - openTick >= 180) {
                g_eye.win[g_eye.winPos] = cur;
                g_eye.winPos = (g_eye.winPos + 1) & 15;
                if (g_eye.winCount < 16) ++g_eye.winCount;
                double wmin = cur;
                for (int i = 0; i < g_eye.winCount; ++i)
                    if (g_eye.win[i] < wmin) wmin = g_eye.win[i];

                const double quietPrev = (std::max)(0.0015, g_eye.avgRms * 2.0);
                if (r < g_eye.avgRms) {
                    g_eye.avgRms += (r - g_eye.avgRms) * 0.15;
                } else if (r < quietPrev * 1.5) {
                    g_eye.avgRms += (r - g_eye.avgRms) * 0.08;
                } else if (g_eye.winCount >= 16 && wmin > g_eye.avgRms * 1.5) {
                    const double capped = (std::min)(r, 0.05);
                    g_eye.avgRms += (capped - g_eye.avgRms) * 0.15;
                }

                const double quiet = (std::max)(0.0015, g_eye.avgRms * 2.0);
                if (r > quiet) {
                    if (r > g_eye.refRms) {
                        const double cap = (std::max)(g_eye.refRms * 3.0, 0.006);
                        const double step = (std::min)(r, cap);
                        g_eye.refRms += (step - g_eye.refRms) * 0.40;
                    } else if (r < g_eye.refRms * 0.55) {
                        g_eye.refRms = (std::max)(r, g_eye.refRms * 0.94);
                    } else {
                        g_eye.refRms *= 0.998;
                    }
                } else {
                    g_eye.refRms *= 0.997;
                }
            }

            double p = g_audio.peak;
            g_audio.peak = 0.0;
            static int ticks = 0;
            if (++ticks % 20 == 0) {
                wchar_t b[128];
                swprintf_s(b, L"audio: peak=%d%% frames=%llu", (int)(p * 100),
                           (unsigned long long)g_audio.frames);
                Log(L"DEBUG", b);
            }
            return 0;
        }
        if (wp == IDT_LOAD) {
            KillTimer(hwnd, IDT_LOAD);
            DetectCores();
            g.models = EnumModels();
            Log(L"INFO", std::wstring(L"core map: ") + std::to_wstring(g.pcores) + L" P-cores of "
                         + std::to_wstring(g.allcores) + L", " + std::to_wstring(g.models.size()) + L" model(s)");
            StartEngine();     // Loading ends when the engine reports ready
        }
        return 0;

    case WM_HOTKEY:
        if (wp == HOTKEY_TOGGLE) { Toggle(); return 0; }
        return 0;

    case WM_CREATE: {
        g.wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        int cx = GetSystemMetrics(SM_CXSMICON);
        g.icon[kLoading] = (HICON)LoadImageW(g.hInst, MAKEINTRESOURCEW(IDI_LOADING), IMAGE_ICON, cx, cx, LR_DEFAULTCOLOR);
        g.icon[kOff]     = (HICON)LoadImageW(g.hInst, MAKEINTRESOURCEW(IDI_OFF),     IMAGE_ICON, cx, cx, LR_DEFAULTCOLOR);
        g.icon[kOn]      = (HICON)LoadImageW(g.hInst, MAKEINTRESOURCEW(IDI_ON),      IMAGE_ICON, cx, cx, LR_DEFAULTCOLOR);
        Log(L"DEBUG", L"icons loaded: loading=" + std::to_wstring((INT_PTR)g.icon[kLoading]) +
                      L" off=" + std::to_wstring((INT_PTR)g.icon[kOff]) +
                      L" on=" + std::to_wstring((INT_PTR)g.icon[kOn]) +
                      L" size=" + std::to_wstring(cx));
        return 0;
    }

    case WM_DESTROY:
        if (g.trayAdded) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            g.trayAdded = false;
        }
        PostQuitMessage(0);
        return 0;
    }

    if (msg == g.wmTaskbarCreated && g.wmTaskbarCreated) {
        g.trayAdded = false;
        UpdateTray();
        if (g.hkVk) RegisterHotKey(g.hwnd, HOTKEY_TOGGLE, g.hkMods | MOD_NOREPEAT, g.hkVk);
        Log(L"INFO", L"explorer restarted: tray icon re-added");
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int)
{
    g.hInst = hInst;
    g_debug = HasSwitch(L"--debug");               // the one switch that unlocks diagnostics
    const bool debug = g_debug;
    RotateLogIfLarge();

    // Restart handoff: wait for the launching instance to die before we even
    // look at the mutex, so the tray slot and the mutex transfer cleanly.
    {
        int n = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &n);
        for (int i = 1; argv && i < n; ++i) {
            if (!_wcsicmp(argv[i], L"--wait-pid") && i + 1 < n) {
                // The launching instance passes its process id, not a handle: nothing is
                // inherited across the restart, so there is no handle to validate or close.
                DWORD pid = (DWORD)wcstoul(argv[i + 1], nullptr, 10);
                if (pid) {
                    HANDLE hp = nullptr;
                    // The parent is alive at this instant, but it may already be tearing down.
                    for (int t = 0; t < 40 && !hp; ++t) {
                        hp = OpenProcess(SYNCHRONIZE, FALSE, pid);
                        if (!hp) Sleep(25);
                    }
                    if (hp) {
                        WaitForSingleObject(hp, 15000);   // cap it: a wedged parent must not wed us
                        CloseHandle(hp);
                    } else {
                        Log(L"WARN", L"restart: could not open the previous instance; starting anyway");
                    }
                }
            }
        }
        if (argv) LocalFree(argv);
    }

    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\Tiro.SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!debug) {
            HWND other = FindWindowW(kWndClass, nullptr);
            if (other) PostMessageW(other, WM_APP_RUNNING, 0, 0);
            CloseHandle(mutex);
            return 0;
        }
        // A diagnostic run must be possible while the daily-driver instance keeps the tray:
        // selftest, a replay or a dialog probe is a separate short-lived process.
        Log(L"INFO", L"debug mode: running alongside the live instance");
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    CO_MTA_USAGE_COOKIE mtaCookie = nullptr;
    CoIncrementMTAUsage(&mtaCookie);   // keep the MTA alive across worker-thread lifetimes
    InitCommonControls();
    DetectCores();

    g.deviceId    = RegGetStr(L"DeviceId");
    g.modelFolder = RegGetStr(L"ModelFolder");
    g.hkMods      = RegGetDword(L"HotkeyMods", MOD_CONTROL | MOD_ALT);
    g.hkVk        = RegGetDword(L"HotkeyVk", VK_SPACE);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    // A message-only window (HWND_MESSAGE) cannot host a tray icon: the shell needs a real
    // top-level window to post to. Create a normal window and simply never show it.
    g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kWndClass, kAppName, WS_POPUP,
                             0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g.hwnd) return 1;

    // Offline polish harness (verification only, no tray, no dictation):
    //   --polish-file  <in.txt> <out.txt>   punctuate a UTF-8 text file
    //   --polish-tokens <in.txt> <out.txt>  dump "id start end piece" per subtoken
    if (debug) {
        int nac = 0;
        LPWSTR* nav = CommandLineToArgvW(GetCommandLineW(), &nac);
        for (int i = 1; nav && i + 2 < nac; ++i) {
            bool toks = !_wcsicmp(nav[i], L"--polish-tokens");
            if (toks || !_wcsicmp(nav[i], L"--polish-file")) {
                HANDLE h = CreateFileW(nav[i + 1], GENERIC_READ, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                std::string raw;
                if (h != INVALID_HANDLE_VALUE) {
                    // Heap, not a 64 KB stack frame: wWinMain's frame has to stay small.
                    std::vector<char> buf(65536);
                    DWORD got = 0;
                    while (ReadFile(h, buf.data(), (DWORD)buf.size(), &got, nullptr) && got)
                        raw.append(buf.data(), got);
                    CloseHandle(h);
                }
                if (!raw.empty() && raw.compare(0, 3, "\xEF\xBB\xBF") == 0) raw.erase(0, 3);
                std::wstring text;
                if (!raw.empty()) {
                    int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), nullptr, 0);
                    text.resize(n);
                    MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), &text[0], n);
                }
                if (!punct::Init(ExeDir() + L"\\models\\punctuation", PolishLog, 1)) {
                    fwprintf(stderr, L"polish model init failed\n");
                    return 2;
                }
                bool ok = toks && punct::DumpTokens(text, nav[i + 2]);
                if (!toks) {
                    std::wstring out = punct::Polish(text);
                    std::string u8(out.size() * 3 + 4, '\0');
                    int n = WideCharToMultiByte(CP_UTF8, 0, out.data(), (int)out.size(),
                                                u8.data(), (int)u8.size(), nullptr, nullptr);
                    h = CreateFileW(nav[i + 2], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (h != INVALID_HANDLE_VALUE) {
                        DWORD wrote;
                        WriteFile(h, u8.data(), (DWORD)n, &wrote, nullptr);
                        CloseHandle(h);
                        ok = true;
                    }
                }
                if (nav) LocalFree(nav);
                return ok ? 0 : 3;
            }
        }
        if (nav) LocalFree(nav);
    }

    InitNotify();
    InitEyeball();
    InstallForegroundHook();
    StartInjector();
    // The punctuation model ships OFF on a fresh install ("Built-in"). When enabled
    // (Polish=1), PolishStyle=0 is Auto-Correct After Dictating (surgical in-place patch
    // at stop) and PolishStyle=1 is Auto-Correct While Dictating (4-word lookbehind).
    {
        const PolishMode initPm = ReadRegistryPolishMode();
        g_activePolishMode = initPm;
        g_polishEnabled = (initPm != kPolishOff);
        if (g_polishEnabled) EnsurePolishInit();
    }
    Log(L"INFO", std::wstring(L"startup: Tiro ") + kAppVersion + L" (" TIRO_GIT_HASH L")");
    if (debug) Log(L"INFO", L"debug mode: diagnostic switches enabled, single instance not enforced");
    SetState(kLoading);
    SetTimer(g.hwnd, IDT_LOAD, 1200, nullptr);

    if (g.hkVk) {
        if (!RegisterHotKey(g.hwnd, HOTKEY_TOGGLE, g.hkMods | MOD_NOREPEAT, g.hkVk))
            Log(L"WARN", L"hotkey registration failed at startup");
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        if (debug && !_wcsicmp(argv[i], L"--rewrite-demo")) {
            // End-to-end check of the one-shot rewrite against a RICHEDIT50W control
            // that Tiro owns (Win11 Notepad is WinUI and cannot be driven or read this
            // way; a classic edit window can).
            Log(L"INFO", L"rewrite-demo: begin");
            const wchar_t* raw = L"hello world this is raw dictated text without any punctuation at all and it keeps going because short text would hide the selection crawl that a user actually sees when they dictate a real paragraph into an application on their machine today";
            const wchar_t* pol = L"Hello world. This is raw dictated text without any punctuation at all, and it keeps going because short text would hide the selection crawl that a user actually sees when they dictate a real paragraph into an application on their machine today.";
            // The real tray window's IDT_LOAD timer would otherwise fire inside our pumps and
            // boot the ASR engine under the demo; silence it.
            KillTimer(g.hwnd, IDT_LOAD);
            WNDCLASSEXW wcd = { sizeof(wcd) };
            wcd.lpfnWndProc = DefWindowProcW;
            wcd.hInstance = GetModuleHandleW(nullptr);
            wcd.lpszClassName = L"TiroRewriteDemo";
            RegisterClassExW(&wcd);
            HWND top = CreateWindowExW(WS_EX_TOPMOST, wcd.lpszClassName, L"Tiro rewrite demo",
                                       WS_OVERLAPPEDWINDOW, 200, 200, 600, 300,
                                       nullptr, nullptr, wcd.hInstance, nullptr);
            // Msftedit.dll lives in System32; a bare name would search this app's own
            // folder first, and Tiro is portable - it normally runs from Downloads,
            // the Desktop, or wherever it was unzipped. Never load a DLL from there.
            LoadLibraryExW(L"Msftedit.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);   // RICHEDIT50W lives here (riched20 is the older class)
            HWND ed = CreateWindowExW(0, L"RICHEDIT50W", L"",
                                      WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL,
                                      10, 10, 560, 260, top, nullptr, wc.hInstance, nullptr);
            wchar_t edg[120];
            swprintf_s(edg, L"rewrite-demo: PROBE edit hwnd=%p err=%u", (void*)ed, GetLastError());
            Log(L"INFO", edg);
            ShowWindow(top, SW_SHOW);
            Log(L"INFO", L"rewrite-demo: window shown");
            // Take the foreground without AttachThreadInput (that call blocks on a busy
            // foreground thread). ALT nudge + SwitchToThisWindow is the allowed path from a
            // background process; retry until our window actually owns the foreground.
            for (int t = 0; t < 20 && GetForegroundWindow() != top; ++t) {
                keybd_event(VK_MENU, 0, 0, 0); keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
                SwitchToThisWindow(top, TRUE);
                SetForegroundWindow(top);
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
                Sleep(100);
            }
            SetFocus(ed);
            Log(L"INFO", L"rewrite-demo: focused, pumping");
            // This thread owns the EDIT control: it must pump, or injected keys never run
            // and WM_GETTEXT would deadlock. Pump for roughly d milliseconds.
            auto Pump = [](int d) {
                ULONGLONG e = GetTickCount64() + d;
                do {
                    MSG m;
                    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
                    Sleep(10);
                } while ((long long)(e - GetTickCount64()) > 0);
            };
            Pump(400);
            Log(L"INFO", L"rewrite-demo: first pump done");
            wchar_t fg[128] = L"?";
            HWND f = GetForegroundWindow();
            if (f) GetClassNameW(f, fg, 128);
            SendUnicode(raw);
            Log(L"INFO", L"rewrite-demo: keys sent");
            Pump(400);
            Log(L"INFO", L"rewrite-demo: typed, spawning rewrite thread");
            wchar_t p0[256] = L"(empty)";
            SendMessageW(ed, WM_GETTEXT, 255, (LPARAM)p0);
            wchar_t e0[300];
            swprintf_s(e0, L"rewrite-demo: PROBE pre-rewrite-edit=\"%ls\"", p0);
            Log(L"INFO", e0);
            // Run the rewrite on a worker thread exactly as PolishThread does in production,
            // while this (the target's) thread pumps.
            struct RWJob { HWND top; std::wstring raw; const wchar_t* pol; bool ok; }
                job = { top, raw, pol, false };
            ULONGLONG t0 = GetTickCount64();
            HANDLE th = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
                RWJob* j = (RWJob*)p;
                j->ok = RewriteViaReplaceSel(j->top, j->raw, j->pol);
                Log(j->ok ? L"INFO" : L"ERROR",
                    j->ok ? L"rewrite-demo: replaced via EM_REPLACESEL"
                          : L"rewrite-demo: EM_REPLACESEL failed on own control");
                return 0; }, &job, 0, nullptr);
            Pump(1500);
            if (th) { WaitForSingleObject(th, 5000); CloseHandle(th); }
            ULONGLONG ms = GetTickCount64() - t0;
            bool ok = job.ok;
            Pump(500);
            wchar_t early[256] = L"(empty)";
            SendMessageW(ed, WM_GETTEXT, 255, (LPARAM)early);
            wchar_t eb[300];
            swprintf_s(eb, L"rewrite-demo: PROBE early-edit=\"%ls\"", early);
            Log(L"INFO", eb);
            wchar_t got[256] = L"(empty)";
            SendMessageW(ed, WM_GETTEXT, 255, (LPARAM)got);
            bool textOk = wcscmp(got, pol) == 0;
            wchar_t b[512];
            swprintf_s(b, L"rewrite-demo: %ls | edit=\"%ls\" | fg=%ls | rewrite %s in %llu ms",
                       (textOk && ok) ? L"PASS" : L"FAIL", got, fg,
                       ok ? L"ok" : L"failed", ms);
            Log(textOk && ok ? L"INFO" : L"ERROR", b);
            DestroyWindow(top);
            if (argv) LocalFree(argv);
            CoUninitialize();
            return (textOk && ok) ? 0 : 1;
        }
        if (debug && !_wcsicmp(argv[i], L"--uia-rewrite")) {
            // Automated check of the UIA one-shot rewrite against an external target that the
            // harness owns: a Chromium page whose title carries the marker below. The test types
            // into the marker window only after proving this process owns the foreground, so a
            // failed focus grab can never spill keystrokes into whatever the user is doing.
            const wchar_t* marker = L"TIRO-UIA-TARGET";
            const wchar_t* raw = L"hello world this is raw dictated text without any punctuation at all";
            const wchar_t* pol = L"Hello world. This is raw dictated text without any punctuation at all.";
            struct Find { const wchar_t* m; HWND h; } fnd = { marker, nullptr };
            EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                Find* f = (Find*)lp;
                wchar_t t[256] = L"";
                if (!IsWindowVisible(h) || GetWindowTextW(h, t, 256) <= 0) return TRUE;
                if (wcsstr(t, f->m)) { f->h = h; return FALSE; }
                return TRUE; }, (LPARAM)&fnd);
            if (!fnd.h) { Log(L"ERROR", L"uia-rewrite: FAIL no window carries the marker"); return 0; }
            HWND top = fnd.h;
            for (int t = 0; t < 20 && GetForegroundWindow() != top; ++t) {
                keybd_event(VK_MENU, 0, 0, 0); keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
                SwitchToThisWindow(top, TRUE);
                SetForegroundWindow(top);
                Sleep(100);
            }
            if (GetForegroundWindow() != top) {
                Log(L"ERROR", L"uia-rewrite: FAIL could not take the foreground; nothing typed");
                return 0;
            }
            Sleep(300);
            SendUnicode(raw);
            {
                // How long to leave between typing and the rewrite. Default 700 ms; the test
                // sweep sets it low to reproduce "polish runs right after the last keystroke".
                wchar_t sv[32] = L"";
                DWORD n = GetEnvironmentVariableW(L"TIRO_UIA_SETTLE", sv, 32);
                int settle = (n && n < 32) ? _wtoi(sv) : 700;
                Sleep(settle ? settle : 1);
            }
            std::wstring pre = UiaFocusedValue(top);
            wchar_t pb[520];
            swprintf_s(pb, L"uia-rewrite: pre-rewrite value=\"%ls\"", pre.c_str());
            Log(L"INFO", pb);
            ULONGLONG t0 = GetTickCount64();
            bool ok = RewriteViaUIAValue(top, raw, pol);
            ULONGLONG ms = GetTickCount64() - t0;
            std::wstring after = UiaFocusedValue(top);
            // TIRO_UIA_EXPECT=raw asserts the documented behaviour for a target that cannot be
            // rewritten (a Chromium contenteditable): the dictation is left exactly as typed.
            wchar_t ev[16] = L"";
            DWORD en = GetEnvironmentVariableW(L"TIRO_UIA_EXPECT", ev, 16);
            bool expectRaw = (en && en < 16 && !_wcsicmp(ev, L"raw"));
            bool pass = expectRaw ? (after == raw) : (ok && after == pol);
            wchar_t b[640];
            swprintf_s(b, L"uia-rewrite: %ls | expect=%ls | stage=%ls hr=0x%08lX | rewrite %s in %llu ms | value=\"%ls\"",
                       pass ? L"PASS" : L"FAIL", expectRaw ? L"unchanged" : L"polished",
                       g_rewriteStage, (unsigned long)g_rewriteHr,
                       ok ? L"ok" : L"failed", (unsigned long long)ms, after.c_str());
            Log(pass ? L"INFO" : L"ERROR", b);
            // Close the harness's own target so the caller does not have to hunt the process;
            // the app window owns the whole Chrome instance, so this ends it.
            PostMessageW(top, WM_CLOSE, 0, 0);
            return pass ? 0 : 1;
        }
        if (debug && !_wcsicmp(argv[i], L"--probe-focus")) {
            // Read-only interrogation of the control that currently has keyboard focus,
            // so a test harness can record which rewrite path each target supports.
            // Waits 2.5 s first: the harness focuses the target, then runs this.
            // Modifies nothing - only GET/query messages are sent.
            Sleep(2500);
            HWND top = GetForegroundWindow();
            if (!top) { Log(L"ERROR", L"probe: no foreground window"); return 0; }
            wchar_t topCls[80] = L"?", topTtl[160] = L"", proc[160] = L"?";
            GetClassNameW(top, topCls, 80);
            GetWindowTextW(top, topTtl, 160);
            DWORD pid = 0; GetWindowThreadProcessId(top, &pid);
            { HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
              if (hp) { DWORD n = 160; QueryFullProcessImageNameW(hp, 0, proc, &n); CloseHandle(hp); } }
            HWND ed = FocusedEditOf(top);
            wchar_t edCls[80] = L"(none)";
            if (ed) GetClassNameW(ed, edCls, 80);
            wchar_t b[512];
            swprintf_s(b, L"probe: fg=\"%ls\" [%ls] proc=%ls pid=%lu focused=%ls",
                       topTtl, topCls, wcsrchr(proc, L'\\') ? wcsrchr(proc, L'\\') + 1 : proc, pid, edCls);
            Log(L"INFO", b);
            // Classic edit messages (read-only).
            BOOL richLike = FALSE, editLike = FALSE;
            for (wchar_t* p = edCls; *p; ++p) *p = towlower(*p);
            if (ed) {
                if (wcsstr(edCls, L"richedit")) richLike = TRUE;
                else if (wcscmp(edCls, L"edit") == 0) editLike = TRUE;
            }
            if (ed && (richLike || editLike)) {
                DWORD_PTR res = 0;
                BOOL alive = SendMessageTimeoutW(ed, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, 200, &res) != 0;
                DWORD sel = 0; BOOL r = SendMessageTimeoutW(ed, EM_GETSEL, 0, (LPARAM)&sel, SMTO_ABORTIFHUNG, 200, nullptr) != 0;
                swprintf_s(b, L"probe: edit msgs alive=%d textlen=%lu caret=%u", alive, (unsigned long)res, r ? LOWORD(sel) : 0);
                Log(L"INFO", b);
            }
            // UIA patterns on the focused element.
            BOOL hasText = FALSE, hasValue = FALSE, valueRO = TRUE;
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IUIAutomation* uia = nullptr;
            if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&uia)))) {
                IUIAutomationElement* el = nullptr;
                if (SUCCEEDED(uia->GetFocusedElement(&el)) && el) {
                    IUnknown* p = nullptr;
                    if (SUCCEEDED(el->GetCurrentPattern(UIA_TextPatternId, &p))) { hasText = TRUE; p->Release(); }
                    p = nullptr;
                    if (SUCCEEDED(el->GetCurrentPattern(UIA_ValuePatternId, &p))) {
                        hasValue = TRUE;
                        IUIAutomationValuePattern* vp = nullptr;
                        if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&vp)))) { vp->get_CurrentIsReadOnly(&valueRO); vp->Release(); }
                        p->Release();
                    }
                    el->Release();
                }
                uia->Release();
            }
            swprintf_s(b, L"probe: uia TextPattern=%d ValuePattern=%d%s", hasText, hasValue,
                       hasValue ? (valueRO ? L" (readonly)" : L" (writable)") : L"");
            Log(L"INFO", b);
            // Verdict: whether the one-shot rewrite would apply to this target.
            const wchar_t* verdict =
                (richLike || editLike) ? L"one-shot EM_REPLACESEL applies"
              : hasValue && !valueRO   ? L"one-shot UIA SetValue applies"
                                       : L"unsupported - text will be left as typed";
            swprintf_s(b, L"probe: verdict=%ls", verdict);
            Log(L"INFO", b);
            wprintf(L"%s\n", b);
            CoUninitialize();
            return 0;
        }
        if (debug && !_wcsicmp(argv[i], L"--live") && i + 1 < argc) {
            // Feeds a WAV through the same queue the microphone fills, so endpointing and
            // injection are exercised exactly as they are live.
            g.modelFolder = RegGetStr(L"ModelFolder");
            if (!ReadWav16kMono(argv[i + 1], g_feeder)) {
                Log(L"ERROR", L"live test: expected 16 kHz mono 16-bit WAV");
                if (argv) LocalFree(argv);
                CoUninitialize();
                return 0;
            }
            g_feeder.resize(g_feeder.size() + 32000, 0.0f);   // 2 s of trailing silence:
                                                               // a real microphone always supplies it,
                                                               // and it is what triggers the endpoint
            DetectCores();
            StartEngine();
            g.state  = kOn;                 // exercise the real injection path
            SetTimer(g.hwnd, IDT_METER, 100, nullptr);   // and the flush that rides on it
            g.target = PickTarget();
            // A test harness can name the window instead of racing for the foreground: Windows
            // blocks SetForegroundWindow from a background process, so "whatever is in front"
            // is not something a script can promise. Delivery still requires the window to
            // actually hold focus, which is the behaviour under test.
            for (int j = 1; j + 1 < argc; ++j) {
                if (!_wcsicmp(argv[j], L"--target")) {
                    for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, nullptr, nullptr)) != nullptr; ) {
                        wchar_t t[128]{};
                        GetWindowTextW(h, t, 128);
                        wchar_t c[128]{};
                        GetClassNameW(h, c, 128);
                        // Edge exposes a TabProxyWindow that carries the page title and would
                        // otherwise win the match while never accepting a single keystroke.
                        const bool shellSurface = wcsstr(c, L"TabProxyWindow") != nullptr ||
                                                  !_wcsicmp(c, L"Progman") || !_wcsicmp(c, L"WorkerW") ||
                                                  !_wcsicmp(c, L"Shell_TrayWnd") ||
                                                  !_wcsicmp(c, L"Shell_SecondaryTrayWnd");
                        if (wcsstr(t, argv[j + 1]) && IsWindowVisible(h) && !shellSurface) {
                            g.target = h;
                            break;
                        }
                    }
                }
                else if (!_wcsicmp(argv[j], L"--expect") && j + 1 < argc) g_suiteExpect = argv[j + 1];
                else if (!_wcsicmp(argv[j], L"--result") && j + 1 < argc) g_suiteResult = argv[j + 1];
                else if (!_wcsicmp(argv[j], L"--mode")   && j + 1 < argc) g_suiteMode   = argv[j + 1];
            }
            for (int j = 1; j < argc; ++j) {
                if (!_wcsicmp(argv[j], L"--stop"))  g_suiteStop  = true;
                if (!_wcsicmp(argv[j], L"--focus")) g_suiteFocus = true;
            }
            g_suiteRun = g_suiteStop || !g_suiteExpect.empty();
            if (g_suiteRun) {
                // A suite run types into a named window or not at all: without --target the
                // harness would type into whatever happens to hold focus.
                bool haveTarget = false;
                for (int j = 1; j < argc; ++j)
                    if (!_wcsicmp(argv[j], L"--target")) haveTarget = true;
                if (!haveTarget) {
                    Log(L"ERROR", L"suite: refusing to run without --target; nothing was typed");
                    SuiteWriteResult(g_suiteMode.c_str(), L"FAIL_NO_TARGET", 0, L"");
                    PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
                    if (argv) LocalFree(argv);
                    return 0;
                }
            }
            if (g_suiteFocus) {
                // Bring the target forward. Windows refuses SetForegroundWindow from a background
                // process, so nudge with ALT and retry; the delivery itself still needs the
                // window to hold focus, which is the behaviour under test.
                int tries = 0;
                // A foreground change can land late when the window that holds it is a shell
                // proxy: the request is granted but applied asynchronously, so keep asking for
                // up to six seconds instead of concluding it was refused after one second.
                for (; tries < 24 && !ForceForeground(g.target); ++tries) {
                    // Second mechanism, then a pause: a window that is still painting drops the
                    // request, and a process without foreground rights needs the ALT nudge.
                    keybd_event(VK_MENU, 0, 0, 0);
                    keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
                    SwitchToThisWindow(g.target, TRUE);
                    SetForegroundWindow(g.target);
                    Sleep(250);
                }
                {
                    // Class only: a window title is the user's document name and never goes in the
                    // log, not even on the suite path.
                    wchar_t db[128];
                    wchar_t clsNow[64]{};
                    GetClassNameW(GetForegroundWindow(), clsNow, 64);
                    swprintf_s(db, L"suite: foreground after %d attempts, class=%ls, on target=%d",
                               tries, clsNow, GetForegroundWindow() == g.target ? 1 : 0);
                    Log(L"INFO", db);
                }
                bool fgOk = GetForegroundWindow() == g.target;
                Log(fgOk ? L"INFO" : L"ERROR",
                    fgOk ? L"suite: target holds the foreground"
                         : L"suite: FAIL could not bring the target forward; nothing was typed");
                if (!fgOk) {
                    SuiteWriteResult(g_suiteMode.c_str(), L"FAIL_NOFOCUS", 0, L"");
                    PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
                    if (argv) LocalFree(argv);
                    return 0;
                }
            }
            {
                wchar_t cls[64]{}; wchar_t title[128]{};
                GetClassNameW(g.target, cls, 64);
                GetWindowTextW(g.target, title, 128);
                Log(L"INFO", std::wstring(L"live test: target pinned (") + title + L", " +
                    cls + L"), feeding audio");
            }
            if (g_suiteRun) {
                // No microphone here, so TurnOn never runs - but the session must still begin the
                // way TurnOn begins it: a fresh sentence, and the punctuation-capability probe
                // that the stop path waits on. Without this the suite exercises no polish at all.
                const PolishMode pm = ReadRegistryPolishMode();
                Log(L"INFO", std::wstring(L"suite: polish mode resolved = ") +
                    (pm == kPolishOff ? L"off" : pm == kPolishPatch ? L"patch" : L"stream") +
                    L" (Polish=" + std::to_wstring(RegGetDword(L"Polish", 0)) +
                    L", PolishStyle=" + std::to_wstring(RegGetDword(L"PolishStyle", 0)) + L")");
                g_activePolishMode = pm;
                g_polishEnabled = (pm != kPolishOff);
                if (g_polishEnabled) EnsurePolishInit();
                g_uttStarted = false;
                g_suitePolished = false;
                g_suiteSent.clear();
                g_probePending = true;
                ModeProbeCtx* ctx = new ModeProbeCtx{ g.target, ++g_sessionGen };
                HANDLE probeTh = CreateThread(nullptr, 0, ModeProbeThread, ctx, 0, nullptr);
                if (probeTh) CloseHandle(probeTh);
                else {
                    delete ctx;
                    PrimeSessionSeparator(g.target);
                    g_probePending = false;
                    g_sessionPolish = (pm == kPolishStream) ||
                                      (pm == kPolishPatch && TargetSupportsPolish(g.target));
                }
            }
            CreateThread(nullptr, 0, FeederThread, nullptr, 0, nullptr);
            if (argv) LocalFree(argv);
            argv = nullptr;
            argc = 0;
            break;              // fall through to the normal message loop
        }
        if (debug && !_wcsicmp(argv[i], L"--eyeball-demo")) {
            // Regression check for the 1.3.0 contract: the eye is the On state's own
            // indicator - it does not time out - and clicking the badge ends dictation
            // without taking focus, while a click on its transparent corners falls
            // through to the window underneath. Everything runs against a window this
            // process creates, so a failure can never type into the user's work.
            Log(L"INFO", L"eyeball-demo: begin");
            KillTimer(g.hwnd, IDT_LOAD);      // no engine boot under the demo
            WNDCLASSEXW wcd = { sizeof(wcd) };
            wcd.lpfnWndProc = DefWindowProcW;
            wcd.hInstance = GetModuleHandleW(nullptr);
            wcd.lpszClassName = L"TiroEyeballDemo";
            RegisterClassExW(&wcd);
            // The demo window has to sit *under* the eye, because the corner check is that a
            // click on the transparent part falls through to whatever is beneath - and a
            // window elsewhere on screen would make that click land on the desktop, which
            // ends dictation by design and would be read as a failure here.
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
            HWND top = CreateWindowExW(0, wcd.lpszClassName, L"Tiro eyeball demo",
                                       WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                       mi.rcWork.right - 640, mi.rcWork.bottom - 480,
                                       620, 460,
                                       nullptr, nullptr, wcd.hInstance, nullptr);
            ShowWindow(top, SW_SHOW);
            for (int t = 0; t < 20 && GetForegroundWindow() != top; ++t) {
                keybd_event(VK_MENU, 0, 0, 0); keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
                SwitchToThisWindow(top, TRUE);
                SetForegroundWindow(top);
                Sleep(100);
            }
            auto Pump = [](int ms) {
                const ULONGLONG end = GetTickCount64() + ms;
                do {
                    MSG m;
                    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&m); DispatchMessageW(&m);
                    }
                    Sleep(10);
                } while ((long long)(end - GetTickCount64()) > 0);
            };
            auto MouseTo = [](int x, int y, DWORD down, DWORD up) {
                SetCursorPos(x, y);
                INPUT in[2]{};
                in[0].type = INPUT_MOUSE; in[0].mi.dwFlags = down;
                in[1].type = INPUT_MOUSE; in[1].mi.dwFlags = up;
                SendInput(2, in, sizeof(INPUT));
            };

            // The eye must be testable even on a machine where the user switched it off.
            const DWORD savedShowEye = RegGetDword(L"ShowEye", 1);
            RegSetDword(L"ShowEye", 1);

            char fail[16] = "";
            int nf = 0;
            auto Check = [&](bool ok, char tag) {
                if (!ok && nf < (int)sizeof(fail) - 1) fail[nf++] = tag;
            };

            Pump(300);
            Check(GetForegroundWindow() == top, 'F');   // the demo window holds focus

            g.target = top;
            g.targetFocused = true;
            g.onAt = GetTickCount64();
            SetState(kOn);
            ShowEyeball();
            Pump(250);
            Check(g_eye.visible && IsWindowVisible(g_eye.hwnd), 'S');   // shown with the state

            // No silence timeout: five and a half seconds of quiet must not hide it.
            Pump(5600);
            Check(g_eye.visible && IsWindowVisible(g_eye.hwnd), 'T');

            RECT rcEye{};
            GetWindowRect(g_eye.hwnd, &rcEye);
            const int cx = (rcEye.left + rcEye.right) / 2;
            const int cy = (rcEye.top + rcEye.bottom) / 2;

            // The rectangle's corner is fully transparent: it must not swallow a click.
            Check(SendMessageW(g_eye.hwnd, WM_NCHITTEST, 0,
                               MAKELPARAM(rcEye.left + 2, rcEye.top + 2)) == HTTRANSPARENT, 'P');
            MouseTo(rcEye.left + 2, rcEye.top + 2, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP);
            Pump(400);
            Check(g.state == kOn, 'C');                 // corner click did not stop dictation
            Check(GetForegroundWindow() == top, 'G');   // and never took focus

            // A message replaces the eye; the eye comes back when the message expires.
            Notify(L"eyeball demo: this message replaces the eye for five seconds.");
            Pump(300);
            Check(!g_eye.visible, 'N');
            Pump(5600);
            Check(g_eye.visible && g.state == kOn, 'B');

            // The badge itself is the stop button - and it must not take the caret with it.
            MouseTo(cx, cy, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP);
            Pump(500);
            Check(g.state == kOff, 'K');
            Check(!g_eye.visible && !IsWindowVisible(g_eye.hwnd), 'H');
            Check(GetForegroundWindow() == top, 'O');

            RegSetDword(L"ShowEye", savedShowEye);
            if (g.state == kOn) SetState(kOff);
            DestroyWindow(top);

            wchar_t b[192];
            swprintf_s(b, L"eyeball-demo: %ls%hs%ls", nf ? L"FAIL " : L"PASS",
                       nf ? fail : "", nf ? L" (the letters name the failed checks)" : L"");
            Log(nf ? L"ERROR" : L"INFO", b);
            if (argv) LocalFree(argv);
            CoUninitialize();
            return nf ? 1 : 0;
        }
        if (debug && !_wcsicmp(argv[i], L"--selftest") && i + 1 < argc) {
            g.modelFolder = RegGetStr(L"ModelFolder");
            RunSelfTest(argv[i + 1]);
            if (argv) LocalFree(argv);
            CoUninitialize();
            return 0;
        }
    }
    // Diagnostic switches: --debug --about | --hotkey | --notify | --startup-toggle | --restart.
    // Without --debug they are inert, and each one says so once in the log.
    for (int i = 1; argv && i < argc; ++i) {
        const bool known = !_wcsicmp(argv[i], L"--about") || !_wcsicmp(argv[i], L"--hotkey") ||
                           !_wcsicmp(argv[i], L"--notify") || !_wcsicmp(argv[i], L"--startup-toggle") ||
                           !_wcsicmp(argv[i], L"--restart") || !_wcsicmp(argv[i], L"--selftest") ||
                           !_wcsicmp(argv[i], L"--live") || !_wcsicmp(argv[i], L"--rewrite-demo") ||
                           !_wcsicmp(argv[i], L"--uia-rewrite") ||
                           !_wcsicmp(argv[i], L"--eyeball-demo") ||
                           !_wcsicmp(argv[i], L"--probe-focus") ||
                           !_wcsicmp(argv[i], L"--polish-file") || !_wcsicmp(argv[i], L"--polish-tokens");
        if (!debug) {
            if (known)
                Log(L"INFO", std::wstring(L"diagnostic switch ignored (needs --debug): ") + argv[i]);
            continue;
        }
        if (!_wcsicmp(argv[i], L"--about"))  PostMessageW(g.hwnd, WM_APP_TEST_ABOUT, 0, 0);
        if (!_wcsicmp(argv[i], L"--startup-toggle"))  PostMessageW(g.hwnd, WM_APP_TEST_STARTUP, 0, 0);
        if (!_wcsicmp(argv[i], L"--restart"))  PostMessageW(g.hwnd, WM_APP_TEST_RESTART, 0, 0);
        if (!_wcsicmp(argv[i], L"--hotkey")) PostMessageW(g.hwnd, WM_APP_TEST_HOTKEY, 0, 0);
        if (!_wcsicmp(argv[i], L"--notify")) PostMessageW(g.hwnd, WM_APP_TEST_NOTIFY, 0, 0);
    }
    if (argv) LocalFree(argv);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    {
        std::lock_guard<std::mutex> lk(g_injectMu);
        g_injectStop = true;
    }
    g_injectCv.notify_all();
    if (g_injectThread) {
        WaitForSingleObject(g_injectThread, 5000);
        CloseHandle(g_injectThread);
        g_injectThread = nullptr;
    }
    UnloadEngine();
    CloseCapture();
    if (g.hkVk) UnregisterHotKey(g.hwnd, HOTKEY_TOGGLE);
    Log(L"INFO", L"shutdown");
    if (mutex) CloseHandle(mutex);
    CoUninitialize();
    return 0;
}
