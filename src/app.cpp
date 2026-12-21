// fl_pathmap.exe  -  path-map helper front for FL EDIT's live path remap.
//
// One-shot worker: FL EDIT runs it to do a single job, and it exits again.
// It never stays running in the background.
//
//   fl_pathmap.exe arm "<path>" [--json]
//        Loads the helper into every running DaVinci Resolve and arms <path>,
//        then returns AT ONCE (does not block). This is what FL EDIT uses: the
//        UI then lets the user do the folder-pick in Resolve and click Done,
//        which calls `cancel`. The helper stays dormant in Resolve until the
//        swap fires, a cancel arrives, or it self-expires.
//
//   fl_pathmap.exe run "<path>" [--timeout N] [--json]
//        Clears state, arms <path>, loads the helper into every running
//        DaVinci Resolve, and BLOCKS until the next folder dialog swaps its
//        result to <path> (one path map), or until timeout. Then it exits and
//        the helper unloads itself from Resolve. Default timeout 180 s, and it
//        is a HARD cap: the exe never runs longer than TIMEOUT_MAX even if a
//        larger --timeout is passed, so it can never be left running.
//   fl_pathmap.exe cancel [--json]
//        Disarms and tells any loaded helper to unload now. Call this when the
//        user backs out of the remap.
//   fl_pathmap.exe status [--json]
//        Reports whether Resolve is running / carrying the helper, the armed
//        path, and the last served path.
//   fl_pathmap.exe version [--json]
//
//   fl_pathmap.exe "<path>"      shorthand for: run "<path>"
//
// Exit codes: 0 ok / served, 1 usage, 2 core dll missing, 3 Resolve not
// running, 4 state write failed, 5 attach failed, 6 timeout.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <string>
#include <vector>
#include <cstdio>

#pragma comment(lib, "psapi.lib")

static const wchar_t* CORE_DLL  = L"fl_pathmap_core.dll";
static const wchar_t* TOOL_VER  = L"1.0.0";
static const int      PROTOCOL  = 1;        // bump if the exe<->front-end contract changes
static const int      TIMEOUT_DEFAULT = 180;  // 3 min
static const int      TIMEOUT_MAX     = 180;  // hard cap: never run longer than this

// ---- state files (shared with the core library) -------------------------- //
static std::wstring StateDir()
{
    wchar_t tmp[MAX_PATH]; DWORD n = GetTempPathW(MAX_PATH, tmp);
    std::wstring p(tmp, n);
    if (!p.empty() && p.back() != L'\\') p += L'\\';
    return p + L"fl_pathmap";
}
static std::wstring TargetFile() { return StateDir() + L"\\target.txt"; }
static std::wstring ResultFile() { return StateDir() + L"\\result.txt"; }
static std::wstring UnloadFlag() { return StateDir() + L"\\unload.flag"; }

static bool FileExists(const std::wstring& p)
{ return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static std::wstring ExeDir()
{
    wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p); size_t slash = s.find_last_of(L'\\');
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

static std::wstring ReadWide(const std::wstring& path)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    DWORD size = GetFileSize(h, nullptr), got = 0; std::wstring out;
    if (size && size != INVALID_FILE_SIZE) {
        std::wstring buf(size / sizeof(wchar_t), L'\0');
        if (ReadFile(h, &buf[0], size, &got, nullptr)) out.assign(buf.c_str(), got / sizeof(wchar_t));
    }
    CloseHandle(h);
    if (!out.empty() && out[0] == 0xFEFF) out.erase(0, 1);
    while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n')) out.pop_back();
    return out;
}

static bool WriteWide(const std::wstring& path, const std::wstring& text)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    wchar_t bom = 0xFEFF; DWORD wrote;
    WriteFile(h, &bom, sizeof(bom), &wrote, nullptr);
    WriteFile(h, text.c_str(), (DWORD)(text.size() * sizeof(wchar_t)), &wrote, nullptr);
    CloseHandle(h);
    return true;
}

// ---- JSON helper (hand-rolled; must escape \ and " in Windows paths) ------ //
static std::wstring JsonEsc(const std::wstring& s)
{
    std::wstring o; o.reserve(s.size() + 8);
    for (wchar_t c : s) {
        if (c == L'\\' || c == L'"') { o += L'\\'; o += c; }
        else if (c == L'\n') o += L"\\n";
        else if (c == L'\r') o += L"\\r";
        else if (c == L'\t') o += L"\\t";
        else o += c;
    }
    return o;
}

// ---- Resolve processes --------------------------------------------------- //
static std::vector<DWORD> FindResolve()
{
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe{ sizeof(pe) };
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, L"Resolve.exe") == 0) pids.push_back(pe.th32ProcessID);
    CloseHandle(snap);
    return pids;
}

static bool HasCore(HANDLE proc)
{
    HMODULE mods[1024]; DWORD need;
    if (!EnumProcessModulesEx(proc, mods, sizeof(mods), &need, LIST_MODULES_ALL)) return false;
    for (unsigned i = 0; i < need / sizeof(HMODULE); ++i) {
        wchar_t name[MAX_PATH];
        if (GetModuleBaseNameW(proc, mods[i], name, MAX_PATH) && _wcsicmp(name, CORE_DLL) == 0)
            return true;
    }
    return false;
}

// Load the core library into one Resolve process via LoadLibraryW on a new thread.
static int AttachOne(DWORD pid, const std::wstring& dllPath, bool& already)
{
    already = false;
    HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                              PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                              FALSE, pid);
    if (!proc) return -1;
    int rc = -1;
    if (HasCore(proc)) { already = true; rc = 0; }
    else {
        SIZE_T bytes = (dllPath.size() + 1) * sizeof(wchar_t);
        LPVOID mem = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (mem && WriteProcessMemory(proc, mem, dllPath.c_str(), bytes, nullptr)) {
            auto loadLib = (LPTHREAD_START_ROUTINE)GetProcAddress(
                               GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
            HANDLE th = CreateRemoteThread(proc, nullptr, 0, loadLib, mem, 0, nullptr);
            if (th) {
                WaitForSingleObject(th, 10000);
                DWORD code = 0; GetExitCodeThread(th, &code);
                rc = code ? 0 : -1;
                CloseHandle(th);
            }
        }
        if (mem) VirtualFreeEx(proc, mem, 0, MEM_RELEASE);
    }
    CloseHandle(proc);
    return rc;
}

// ---- commands ------------------------------------------------------------ //
static int CmdStatus(bool json)
{
    std::vector<DWORD> pids = FindResolve();
    std::vector<DWORD> carrying;
    for (DWORD pid : pids) {
        HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
        if (p) { if (HasCore(p)) carrying.push_back(pid); CloseHandle(p); }
    }
    std::wstring armed = FileExists(TargetFile()) ? ReadWide(TargetFile()) : L"";
    std::wstring last  = FileExists(ResultFile()) ? ReadWide(ResultFile()) : L"";
    if (json) {
        wprintf(L"{\"ok\":true,\"version\":\"%ls\",\"protocol\":%d,\"resolve_running\":%ls,",
                TOOL_VER, PROTOCOL, pids.empty() ? L"false" : L"true");
        wprintf(L"\"pids\":["); for (size_t i = 0; i < pids.size(); ++i) wprintf(L"%s%lu", i ? L"," : L"", pids[i]); wprintf(L"],");
        wprintf(L"\"active\":["); for (size_t i = 0; i < carrying.size(); ++i) wprintf(L"%s%lu", i ? L"," : L"", carrying[i]); wprintf(L"],");
        wprintf(L"\"armed\":%ls,\"armed_path\":\"%ls\",", armed.empty() ? L"false" : L"true", JsonEsc(armed).c_str());
        if (last.empty()) wprintf(L"\"last_result\":null}\n");
        else wprintf(L"\"last_result\":\"%ls\"}\n", JsonEsc(last).c_str());
    } else {
        wprintf(L"Resolve running: %ls (%zu)\n", pids.empty() ? L"no" : L"yes", pids.size());
        wprintf(L"Helper active in: %zu\n", carrying.size());
        wprintf(L"Armed: %ls\n", armed.empty() ? L"(no)" : armed.c_str());
        wprintf(L"Last result: %ls\n", last.empty() ? L"(none)" : last.c_str());
    }
    return 0;
}

static int CmdCancel(bool json)
{
    DeleteFileW(TargetFile().c_str());
    WriteWide(UnloadFlag(), L"1");                 // ask any loaded helper to unload
    if (json) wprintf(L"{\"ok\":true,\"cancelled\":true}\n");
    else      wprintf(L"Cancelled; helper will unload.\n");
    return 0;
}

// Shared preflight: check the core library + Resolve, clear stale state, write
// the armed path, and load the helper into every Resolve. Prints an error and
// returns a non-zero exit code on failure; on success returns 0 and the counts.
static int Prepare(const std::wstring& path, bool json, int& attached, int& already)
{
    attached = already = 0;
    std::wstring dll = ExeDir() + L"\\" + CORE_DLL;
    if (!FileExists(dll)) {
        if (json) wprintf(L"{\"ok\":false,\"error\":\"core dll not found\"}\n");
        else      wprintf(L"Core library not found next to this exe:\n  %ls\n", dll.c_str());
        return 2;
    }
    std::vector<DWORD> pids = FindResolve();
    if (pids.empty()) {
        if (json) wprintf(L"{\"ok\":false,\"error\":\"resolve not running\"}\n");
        else      wprintf(L"DaVinci Resolve is not running. Open your project first.\n");
        return 3;
    }
    CreateDirectoryW(StateDir().c_str(), nullptr);
    DeleteFileW(UnloadFlag().c_str());             // clear a stale cancel
    DeleteFileW(ResultFile().c_str());             // clear an old result
    if (!WriteWide(TargetFile(), path)) {
        if (json) wprintf(L"{\"ok\":false,\"error\":\"state write failed\"}\n");
        else      wprintf(L"Could not write the target file.\n");
        return 4;
    }
    for (DWORD pid : pids) { bool a; if (AttachOne(pid, dll, a) == 0) (a ? already : attached)++; }
    if (attached + already == 0) {
        DeleteFileW(TargetFile().c_str());
        if (json) wprintf(L"{\"ok\":false,\"error\":\"attach failed\"}\n");
        else      wprintf(L"Could not load the helper into Resolve.\n");
        return 5;
    }
    return 0;
}

// Non-blocking: load the helper and arm the path, then return at once. The UI
// then lets the user do the map and click Done (which calls `cancel`). This is
// what FL EDIT uses; the helper self-expires if no one cancels.
static int CmdArm(const std::wstring& path, bool json)
{
    int attached, already, rc = Prepare(path, json, attached, already);
    if (rc) return rc;
    if (json) wprintf(L"{\"ok\":true,\"armed\":true,\"path\":\"%ls\",\"attached\":%d,\"already\":%d}\n",
                      JsonEsc(path).c_str(), attached, already);
    else      wprintf(L"Armed: %ls\nIn Resolve: Project Settings > Path Mapping > Add, pick ANY folder.\n", path.c_str());
    return 0;
}

// Blocking convenience (CLI / manual): arm, then wait for the swap or timeout.
static int CmdRun(const std::wstring& path, int timeoutSec, bool json)
{
    int attached, already, rc = Prepare(path, json, attached, already);
    if (rc) return rc;

    if (!json) {
        wprintf(L"Armed: %ls\n", path.c_str());
        wprintf(L"In Resolve: Project Settings > Path Mapping > Add, pick ANY folder.\n"
                L"Waiting for the pick (up to %d s)...\n", timeoutSec);
    }

    ULONGLONG start = GetTickCount64();
    std::wstring served;
    while ((GetTickCount64() - start) / 1000 < (ULONGLONG)timeoutSec) {
        if (FileExists(ResultFile())) { served = ReadWide(ResultFile()); if (!served.empty()) break; }
        Sleep(150);
    }

    if (!served.empty()) {
        WriteWide(UnloadFlag(), L"1");             // make sure every helper unloads
        if (json) wprintf(L"{\"ok\":true,\"served\":true,\"path\":\"%ls\"}\n", JsonEsc(served).c_str());
        else      wprintf(L"Done. Stored path: %ls\n", served.c_str());
        return 0;
    }
    DeleteFileW(TargetFile().c_str());
    WriteWide(UnloadFlag(), L"1");
    if (json) wprintf(L"{\"ok\":true,\"served\":false,\"timeout\":true}\n");
    else      wprintf(L"Timed out; nothing was changed. Helper unloaded.\n");
    return 6;
}

static int Usage()
{
    wprintf(L"Resolve PathMap Helper %ls\n\n"
            L"  fl_pathmap.exe arm \"<path>\" [--json]      load helper + arm, return at once\n"
            L"  fl_pathmap.exe cancel [--json]            disarm + unload the helper\n"
            L"  fl_pathmap.exe run \"<path>\" [--timeout N] [--json]   arm, then block for the swap\n"
            L"  fl_pathmap.exe status [--json]\n"
            L"  fl_pathmap.exe version [--json]\n\n"
            L"  fl_pathmap.exe \"<path>\"   shorthand for run\n", TOOL_VER);
    return 1;
}

int wmain(int argc, wchar_t** argv)
{
    bool json = false; int timeoutSec = TIMEOUT_DEFAULT;
    std::vector<std::wstring> pos;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--json") json = true;
        else if (a == L"--timeout" && i + 1 < argc) timeoutSec = _wtoi(argv[++i]);
        else pos.push_back(a);
    }
    if (pos.empty()) return Usage();

    std::wstring cmd = pos[0];
    if (cmd == L"version")      { if (json) wprintf(L"{\"ok\":true,\"version\":\"%ls\",\"protocol\":%d}\n", TOOL_VER, PROTOCOL); else wprintf(L"%ls (protocol %d)\n", TOOL_VER, PROTOCOL); return 0; }
    if (cmd == L"status")       return CmdStatus(json);
    if (cmd == L"cancel" || cmd == L"disarm" || cmd == L"--disarm") return CmdCancel(json);
    if (cmd == L"arm")          { if (pos.size() < 2) return Usage(); return CmdArm(pos[1], json); }

    if (timeoutSec < 10) timeoutSec = 10;
    if (timeoutSec > TIMEOUT_MAX) timeoutSec = TIMEOUT_MAX;   // enforce the hard 3-min cap
    if (cmd == L"run")          { if (pos.size() < 2) return Usage(); return CmdRun(pos[1], timeoutSec, json); }
    return CmdRun(cmd, timeoutSec, json);   // shorthand: a bare path
}
