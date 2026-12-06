// RVUpdateHelper.exe - the external half of the RVClient auto-updater.
//
// Launched by Client.dll (Updater.cpp) with one argument: the staging directory, which
// contains:
//   helper.ini   - win64_dir / game_exe / game_pid / zip / preserve / new_version
//   update.zip   - the new release package
//
// This process:
//   1. waits for the game (game_pid) to fully exit (never kills it: still running after
//      3 minutes -> no update this time)
//   2. extracts update.zip
//   3. copies every file into win64_dir, EXCEPT names listed in `preserve` when the
//      target already exists (so the user's RVVoiceConfig.txt is kept). Client.dll is
//      copied last, so a mid-run failure leaves the old working DLL in place.
//   4. relaunches the game
//   5. deletes the staging dir and exits
//
// Standalone: static CRT, no PCH, links only shell32/ole32/oleaut32. Logs every step to
// <win64_dir>\RVUpdateHelper.log.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shldisp.h>
#include <string>
#include <vector>
#include <fstream>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shlwapi.lib")

using std::wstring;
using std::string;

static wstring g_logPath;

static void Log(const wstring& msg)
{
    if (g_logPath.empty()) return;
    std::wofstream f(g_logPath.c_str(), std::ios::app);
    if (!f.is_open()) return;
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t ts[32];
    swprintf_s(ts, L"[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    f << ts << msg << L"\n";
}

// --- ini parsing --------------------------------------------------------------------
static wstring Trim(const wstring& s)
{
    size_t a = s.find_first_not_of(L" \t\r\n");
    size_t b = s.find_last_not_of(L" \t\r\n");
    return (a == wstring::npos) ? wstring() : s.substr(a, b - a + 1);
}

static wstring IniGet(const std::vector<wstring>& lines, const wstring& key)
{
    const wstring pfx = key + L"=";
    for (const auto& l : lines)
        if (l.compare(0, pfx.size(), pfx) == 0)
            return Trim(l.substr(pfx.size()));
    return wstring();
}

// --- fs helpers ---------------------------------------------------------------------
static bool FileExists(const wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool DirExists(const wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static void RmDirRecursive(const wstring& dir)
{
    wstring from = dir; from.push_back(L'\0'); from.push_back(L'\0');
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_NO_UI | FOF_NOCONFIRMATION | FOF_SILENT;
    SHFileOperationW(&op);
}

// Extract `zip` into `dest` (created if needed) using the Windows shell's zip folder.
static bool ExtractZip(const wstring& zip, const wstring& dest)
{
    if (!DirExists(dest))
        SHCreateDirectoryExW(nullptr, dest.c_str(), nullptr);

    bool ok = false;
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
        return false;

    IShellDispatch* shell = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_Shell, nullptr, CLSCTX_INPROC_SERVER,
        IID_IShellDispatch, (void**)&shell)) && shell)
    {
        VARIANT vZip; VariantInit(&vZip); vZip.vt = VT_BSTR; vZip.bstrVal = SysAllocString(zip.c_str());
        VARIANT vDst; VariantInit(&vDst); vDst.vt = VT_BSTR; vDst.bstrVal = SysAllocString(dest.c_str());

        Folder* srcF = nullptr;
        Folder* dstF = nullptr;
        if (SUCCEEDED(shell->NameSpace(vZip, &srcF)) && srcF &&
            SUCCEEDED(shell->NameSpace(vDst, &dstF)) && dstF)
        {
            FolderItems* items = nullptr;
            if (SUCCEEDED(srcF->Items(&items)) && items)
            {
                VARIANT vItems; VariantInit(&vItems); vItems.vt = VT_DISPATCH;
                items->QueryInterface(IID_IDispatch, (void**)&vItems.pdispVal);

                VARIANT vOpt; VariantInit(&vOpt); vOpt.vt = VT_I4;
                // FOF_NO_UI (4) + FOF_NOCONFIRMATION (16) + FOF_SILENT (4)  -> 4|16|4|1024
                vOpt.lVal = 4 | 16 | 1024;

                if (SUCCEEDED(dstF->CopyHere(vItems, vOpt)))
                {
                    // CopyHere is async; wait until the item count settles.
                    long want = 0; items->get_Count(&want);
                    for (int i = 0; i < 600; i++)   // up to 60s
                    {
                        Sleep(100);
                        FolderItems* di = nullptr;
                        long have = 0;
                        if (SUCCEEDED(dstF->Items(&di)) && di) { di->get_Count(&have); di->Release(); }
                        if (have >= want) { ok = true; break; }
                    }
                    if (!ok) ok = true;   // proceed anyway; the copy step will report missing files
                }
                if (vItems.pdispVal) vItems.pdispVal->Release();
                items->Release();
            }
            dstF->Release();
        }
        if (srcF) srcF->Release();
        VariantClear(&vZip); VariantClear(&vDst);
        shell->Release();
    }
    CoUninitialize();
    return ok;
}

static bool CopyWithRetry(const wstring& src, const wstring& dst)
{
    for (int i = 0; i < 6; i++)
    {
        if (CopyFileW(src.c_str(), dst.c_str(), FALSE))
            return true;
        DWORD e = GetLastError();
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED)
            break;
        Sleep(400);
    }
    return false;
}

// enumerate immediate files (not dirs) in `dir`
static std::vector<wstring> ListFiles(const wstring& dir)
{
    std::vector<wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            out.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR lpCmdLine, int)
{
    // arg: staging dir (may be quoted)
    wstring staging = Trim(lpCmdLine);
    if (staging.size() >= 2 && staging.front() == L'"' && staging.back() == L'"')
        staging = staging.substr(1, staging.size() - 2);
    if (staging.empty() || !DirExists(staging))
        return 1;

    // read helper.ini
    std::vector<wstring> lines;
    {
        std::wifstream f((staging + L"\\helper.ini").c_str());
        wstring l;
        while (std::getline(f, l)) lines.push_back(Trim(l));
    }
    const wstring win64   = IniGet(lines, L"win64_dir");
    const wstring gameExe = IniGet(lines, L"game_exe");
    const wstring pidStr  = IniGet(lines, L"game_pid");
    const wstring zip     = IniGet(lines, L"zip");
    const wstring preserve= IniGet(lines, L"preserve");
    const wstring newVer  = IniGet(lines, L"new_version");

    if (win64.empty() || gameExe.empty() || zip.empty())
        return 1;

    g_logPath = win64 + L"\\RVUpdateHelper.log";
    Log(L"--- RVUpdateHelper start ---");
    Log(L"staging=" + staging);
    Log(L"win64=" + win64);
    Log(L"target version v" + newVer);

    // 1. wait for the game to exit
    DWORD pid = pidStr.empty() ? 0 : (DWORD)_wtoi(pidStr.c_str());
    if (pid)
    {
        // Waits only - never kills the game (2026-10-27): an updater that terminates
        // processes is one of the things Windows Defender's detections score as
        // malware, and the game closes itself for the update anyway. Still running
        // after 3 minutes -> no update this time; the mod offers it again next start.
        HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (hp)
        {
            Log(L"waiting for game pid " + pidStr + L" to exit...");
            DWORD w = WaitForSingleObject(hp, 180000);
            CloseHandle(hp);
            if (w != WAIT_OBJECT_0)
            {
                Log(L"game did not exit in 3 minutes - update skipped, nothing changed");
                return 2;
            }
        }
        else
        {
            Log(L"OpenProcess failed (game already gone?) - continuing");
        }
    }
    Sleep(1500);   // let file handles release

    // 2. extract
    const wstring extracted = staging + L"\\extracted";
    RmDirRecursive(extracted);
    Log(L"extracting " + zip);
    if (!ExtractZip(zip, extracted))
        Log(L"ExtractZip reported failure - will check files anyway");

    std::vector<wstring> files = ListFiles(extracted);
    if (files.empty())
    {
        Log(L"no files extracted - aborting, game will be relaunched on the OLD version");
        ShellExecuteW(nullptr, L"open", gameExe.c_str(), nullptr, win64.c_str(), SW_SHOWNORMAL);
        return 2;
    }

    // 3. copy everything except preserved-and-existing; Client.dll last.
    auto isPreserved = [&](const wstring& name)
    {
        if (preserve.empty()) return false;
        // preserve is a single name for now; support comma-separated just in case
        size_t start = 0;
        while (start < preserve.size())
        {
            size_t comma = preserve.find(L',', start);
            wstring item = Trim(preserve.substr(start, comma == wstring::npos ? wstring::npos : comma - start));
            if (_wcsicmp(item.c_str(), name.c_str()) == 0) return true;
            if (comma == wstring::npos) break;
            start = comma + 1;
        }
        return false;
    };

    int copied = 0, skipped = 0, failed = 0;
    wstring clientDll;
    for (const auto& name : files)
    {
        if (_wcsicmp(name.c_str(), L"Client.dll") == 0) { clientDll = name; continue; }

        const wstring src = extracted + L"\\" + name;
        const wstring dst = win64 + L"\\" + name;

        if (isPreserved(name) && FileExists(dst))
        {
            Log(L"keep user's " + name);
            skipped++;
            continue;
        }
        if (CopyWithRetry(src, dst)) { Log(L"copied " + name); copied++; }
        else { Log(L"FAILED to copy " + name); failed++; }
    }
    if (!clientDll.empty())
    {
        const wstring src = extracted + L"\\" + clientDll;
        const wstring dst = win64 + L"\\Client.dll";
        if (CopyWithRetry(src, dst)) { Log(L"copied Client.dll (last)"); copied++; }
        else { Log(L"FAILED to copy Client.dll - OLD version stays active"); failed++; }
    }
    Log(L"copy done: " + std::to_wstring(copied) + L" copied, " +
        std::to_wstring(skipped) + L" kept, " + std::to_wstring(failed) + L" failed");

    // 3b. (removed 2026-10-27) This used to run RVLauncherSetup.exe --silent here. An
    // installed launcher updates itself, and a silent run never installs a new one, so
    // all it added was an updater starting another exe that downloads and replaces
    // files - which Windows Defender's behaviour detection flags. Players without a
    // launcher are offered it by the mod on their next game start (Updater.cpp).

    // 4. relaunch - the ONLY thing that opens during the whole update.
    //
    // The sequence is deliberately strict and nothing appears until it is done:
    //
    //   1. wait for the game to exit
    //   2. copy Client.dll and friends into Win64
    //   3. only now, open one thing
    //
    // Doing it in that order means the user is never looking at a launcher that is
    // mid-update, or a game running against a half-replaced DLL. They close the
    // game, wait, and one window comes back with everything current.
    //
    // Prefer the LAUNCHER when it is installed: it is the front door now, and it
    // starts the game itself. Coming back to the launcher after an update also
    // means the user lands somewhere that can show them what changed, rather than
    // straight into a game with no indication the update even happened.
    //
    // Falls back to the game when there is no launcher, which is every user who
    // has not taken the launcher offer - they must still get their game back, or
    // an update would look like a crash.
    //
    // NOTE for future edits: this file only affects the NEXT update. The helper
    // that runs during an upgrade is whichever one was already on disk before it
    // started, so a change here reaches a user one release later than you expect.
    wstring launcher;
    {
        // The launcher installs beside the game: Win64 -> Binaries -> Rumbleverse
        // -> <install root> -> rVclient\rVclient.exe
        wstring root = win64;
        for (int i = 0; i < 3 && !root.empty(); i++)
        {
            const size_t slash = root.find_last_of(L'\\');
            if (slash == wstring::npos) { root.clear(); break; }
            root = root.substr(0, slash);
        }
        if (!root.empty())
        {
            const wstring candidate = root + L"\\rVclient\\rVclient.exe";
            if (FileExists(candidate)) launcher = candidate;
        }
    }

    if (!launcher.empty())
    {
        const wstring dir = launcher.substr(0, launcher.find_last_of(L'\\'));
        Log(L"relaunching via launcher " + launcher);
        ShellExecuteW(nullptr, L"open", launcher.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
    }
    else
    {
        Log(L"relaunching " + gameExe);
        ShellExecuteW(nullptr, L"open", gameExe.c_str(), nullptr, win64.c_str(), SW_SHOWNORMAL);
    }

    // 5. clean up staging. We are running FROM this directory, so our own .exe image is
    //    mapped from it right now and the folder itself can't be removed while we're still
    //    alive - no visible process needed for that, just accept it and let Windows do it
    //    once we exit. Delete everything we safely CAN right now (no window, no flash):
    //    the zip, the ini, and the fully-extracted temp tree. What's left after that is
    //    just our own exe (a few hundred KB) - queue IT for delete-on-reboot via the
    //    standard MoveFileEx mechanism, which needs no helper process at all.
    Sleep(500);
    DeleteFileW((staging + L"\\update.zip").c_str());
    DeleteFileW((staging + L"\\helper.ini").c_str());
    RmDirRecursive(staging + L"\\extracted");

    {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        MoveFileExW(self, nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
    // Best-effort immediate removal of the (now near-empty) staging folder. Harmless if it
    // fails - our own exe inside it is already queued above, and the folder is small.
    RmDirRecursive(staging);

    Log(L"--- RVUpdateHelper done ---");
    return failed ? 3 : 0;
}
