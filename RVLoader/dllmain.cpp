// RVLoader - rVclient's own mod loader, built as dxgi.dll (replaces the third-party UE4-Librarian).
//
// The game loads dxgi.dll from its own folder before System32, so this file sits in Binaries\Win64:
//   1. Every DXGI function the game calls is passed on to the real dxgi.dll in the system folder.
//   2. It reads `cnfg` next to itself, or on a game server `DList.ini` (1.1: the list server kits ship and the
//      supervisor maintains) - same format as before, so launchers, server kits and RV Modes keep working:
//      [DLL] DLL0=Client.dll ...   [Timer] Timer0=0 ...   (seconds; DLL0..DLL10)
//      Timer 0 loads the DLL at once, while the game starts (Client.dll must be in before the game's own
//      code runs). A timer above 0 loads it from its own thread after that many seconds (Server.dll 14 s
//      on a game server). The [GUI] section of old cnfg files is ignored - nothing pops up.
//   3. RVLoader.log next to it says what was loaded and when.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cwchar>

static HMODULE g_Self = nullptr;
static wchar_t g_Dir[MAX_PATH] = {};          // folder of this dll, with trailing backslash
static CRITICAL_SECTION g_LogLock;
static HMODULE g_Real = nullptr;              // the system's dxgi.dll
static wchar_t g_LogName[96] = L"RVLoader.log"; // game servers: RVLoader-<instance>.log (several share a folder)

// ---- log ----------------------------------------------------------------------------------------------
static void Log(const wchar_t* fmt, ...)
{
    wchar_t line[1024];
    SYSTEMTIME t; GetLocalTime(&t);
    int n = swprintf_s(line, L"[%02u:%02u:%02u.%03u] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, fmt);
    vswprintf_s(line + n, _countof(line) - n, fmt, a);
    va_end(a);
    wchar_t path[MAX_PATH]; swprintf_s(path, L"%s%s", g_Dir, g_LogName);
    EnterCriticalSection(&g_LogLock);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        char utf8[2048];
        int len = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8) - 2, nullptr, nullptr);
        if (len > 0) { utf8[len - 1] = '\r'; utf8[len] = '\n'; DWORD w; WriteFile(h, utf8, len + 1, &w, nullptr); }
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_LogLock);
}

// ---- the real dxgi.dll --------------------------------------------------------------------------------
static HMODULE Real()
{
    if (g_Real) return g_Real;
    wchar_t path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n > MAX_PATH - 12) return nullptr;
    wcscat_s(path, L"\\dxgi.dll");
    HMODULE m = LoadLibraryW(path);
    if (!m) Log(L"ERROR: could not load the system dxgi.dll (%s), error %lu", path, GetLastError());
    g_Real = m;
    return m;
}

// Every export is passed on with the caller's arguments untouched. On x64 the caller sets up the arguments
// and cleans the stack, so passing on six pointer-sized arguments covers every DXGI function (the largest
// takes six) and the extra ones are simply ignored by functions that take fewer.
typedef INT_PTR(WINAPI* AnyFn)(void*, void*, void*, void*, void*, void*);
#define PASS_ON(name)                                                                                   \
    extern "C" INT_PTR WINAPI RV_##name(void* a, void* b, void* c, void* d, void* e, void* f)           \
    {                                                                                                   \
        static AnyFn fn = nullptr;                                                                      \
        if (!fn) { HMODULE m = Real(); fn = m ? (AnyFn)GetProcAddress(m, #name) : nullptr; }            \
        if (!fn) { Log(L"ERROR: system dxgi.dll has no " L## #name); return (INT_PTR)E_NOTIMPL; }       \
        return fn(a, b, c, d, e, f);                                                                    \
    }
PASS_ON(CreateDXGIFactory)
PASS_ON(CreateDXGIFactory1)
PASS_ON(CreateDXGIFactory2)
PASS_ON(DXGID3D10CreateDevice)
PASS_ON(DXGID3D10CreateLayeredDevice)
PASS_ON(DXGID3D10GetLayeredDeviceSize)
PASS_ON(DXGID3D10RegisterLayers)
PASS_ON(DXGIDumpJournal)
PASS_ON(DXGIGetDebugInterface1)
PASS_ON(DXGIReportAdapterConfiguration)
PASS_ON(DXGIDeclareAdapterRemovalSupport)
PASS_ON(DXGIDisableVBlankVirtualization)

// ---- cnfg -----------------------------------------------------------------------------------------------
struct Entry { wchar_t name[MAX_PATH]; DWORD seconds; };

static bool ValidName(const wchar_t* s)
{
    // a plain file name ending in .dll, no folders (nothing outside the game folder gets loaded)
    size_t n = wcslen(s);
    if (n < 5 || n > 100 || _wcsicmp(s + n - 4, L".dll") != 0) return false;
    if (wcspbrk(s, L"\\/:*?\"<>|")) return false;
    return _wcsicmp(s, L"PutYourDLLHere.dll") != 0 && _wcsicmp(s, L"dxgi.dll") != 0;
}

static void LoadOne(const Entry& e)
{
    wchar_t path[MAX_PATH * 2];
    swprintf_s(path, L"%s%s", g_Dir, e.name);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) { Log(L"%s: not found next to dxgi.dll - skipped", e.name); return; }
    HMODULE m = LoadLibraryW(path);
    if (m) Log(L"%s loaded (after %lu s)", e.name, e.seconds);
    else   Log(L"ERROR: %s failed to load, error %lu", e.name, GetLastError());
}

static DWORD WINAPI TimedLoad(void* p)
{
    Entry* e = static_cast<Entry*>(p);
    Sleep(e->seconds * 1000);
    LoadOne(*e);
    delete e;
    return 0;
}

// Does this list (cnfg or DList.ini - same layout) name Server.dll? That marks a game server's list.
static bool ListsServerDll(const wchar_t* cfg)
{
    for (int i = 0; i <= 10; i++)
    {
        wchar_t key[16], name[MAX_PATH] = {};
        swprintf_s(key, L"DLL%d", i);
        GetPrivateProfileStringW(L"DLL", key, L"", name, MAX_PATH, cfg);
        if (_wcsicmp(name, L"Server.dll") == 0) return true;
    }
    return false;
}

static void Start()
{
    // Which list to read. Players: cnfg (written by the launcher). Game servers: DList.ini (the list the
    // server kit ships and the supervisor keeps the Server.dll timer in); a server folder also holds an old
    // cnfg with other timers, so DList.ini wins whenever it names Server.dll. Either file alone works too.
    wchar_t cnfg[MAX_PATH], dlist[MAX_PATH], cfg[MAX_PATH];
    swprintf_s(cnfg, L"%scnfg", g_Dir);
    swprintf_s(dlist, L"%sDList.ini", g_Dir);
    const bool haveCnfg = GetFileAttributesW(cnfg) != INVALID_FILE_ATTRIBUTES;
    const bool haveDList = GetFileAttributesW(dlist) != INVALID_FILE_ATTRIBUTES;
    if (haveDList && ListsServerDll(dlist)) wcscpy_s(cfg, dlist);
    else if (haveCnfg) wcscpy_s(cfg, cnfg);
    else if (haveDList) wcscpy_s(cfg, dlist);
    else { Log(L"no cnfg or DList.ini next to dxgi.dll - nothing to load"); return; }
    Log(L"reading %s", wcsrchr(cfg, L'\\') ? wcsrchr(cfg, L'\\') + 1 : cfg);
    int count = 0;
    for (int i = 0; i <= 10; i++)
    {
        wchar_t key[16], name[MAX_PATH] = {}, secs[32] = {};
        swprintf_s(key, L"DLL%d", i);
        GetPrivateProfileStringW(L"DLL", key, L"", name, MAX_PATH, cfg);
        if (!name[0] || _wcsicmp(name, L"PutYourDLLHere.dll") == 0) continue;   // empty slot
        if (!ValidName(name)) { Log(L"%s=%s: not a plain .dll name - skipped", key, name); continue; }
        swprintf_s(key, L"Timer%d", i);
        GetPrivateProfileStringW(L"Timer", key, L"0", secs, 32, cfg);
        DWORD seconds = wcstoul(secs, nullptr, 10);
        if (seconds > 3600) seconds = 3600;
        count++;
        if (seconds == 0)
        {
            Entry e{}; wcscpy_s(e.name, name); e.seconds = 0;
            LoadOne(e);                       // at once, while the game starts
        }
        else
        {
            Entry* e = new Entry{}; wcscpy_s(e->name, name); e->seconds = seconds;
            HANDLE t = CreateThread(nullptr, 0, TimedLoad, e, 0, nullptr);
            if (t) { CloseHandle(t); Log(L"%s will load in %lu s", name, seconds); }
            else { Log(L"ERROR: no thread for %s (%lu)", name, GetLastError()); delete e; }
        }
    }
    if (!count) Log(L"the list names no DLLs");
}

BOOL APIENTRY DllMain(HMODULE self, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_Self = self;
        DisableThreadLibraryCalls(self);
        InitializeCriticalSection(&g_LogLock);
        DWORD n = GetModuleFileNameW(self, g_Dir, MAX_PATH);
        if (n && n < MAX_PATH) { wchar_t* slash = wcsrchr(g_Dir, L'\\'); if (slash) slash[1] = 0; }
        // A game server started by the supervisor carries -RVInstance=<id>: it gets its own log, so the
        // servers sharing this folder do not wipe each other's (a fresh log per start of that server).
        const wchar_t* cmd = GetCommandLineW();
        const wchar_t* inst = cmd ? wcsstr(cmd, L"-RVInstance=") : nullptr;
        if (inst)
        {
            inst += 12;
            wchar_t id[64] = {}; int k = 0;
            while (inst[k] && k < 63 && (iswalnum(inst[k]) || inst[k] == L'-' || inst[k] == L'_')) { id[k] = inst[k]; k++; }
            if (k) swprintf_s(g_LogName, L"RVLoader-%s.log", id);
        }
        wchar_t path[MAX_PATH]; swprintf_s(path, L"%s%s", g_Dir, g_LogName);
        DeleteFileW(path);                    // a fresh log per start
        wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        Log(L"RVLoader 1.1 started in %s", exe);
        Start();
    }
    return TRUE;
}
