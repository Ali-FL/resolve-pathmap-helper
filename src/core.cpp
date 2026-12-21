// fl_pathmap_core.dll  -  path-swap helper for FL EDIT's live path remap.
//
// Loaded into DaVinci Resolve. When "armed", it makes the next folder-picker
// dialog return a path we choose instead of the folder the user actually picked.
// This lets Resolve store a Path Mapping Location that no file explorer could
// browse to (an old A:\ path, a Mac /Volumes/... path, a dead network share).
//
// Lifecycle: do one job, then disappear. After it serves one swap (or on a
// cancel / expiry signal) the helper restores every patch it made and unloads
// itself, so Resolve is left exactly as it was and nothing keeps running. The
// helper exe re-attaches it next time it is needed.
//
// How the swap works, all through standard Windows interfaces (stable since
// Win7), so Resolve updates do not move it:
//   Resolve's dialog is Qt's native "common item dialog". Qt creates it with
//   ole32!CoCreateInstance(CLSID_FileOpenDialog). qwindows.dll imports that
//   function in its normal import table, so we patch exactly that one import
//   slot.
//   After the user clicks OK, Qt reads the result:
//       IFileOpenDialog::GetResults -> IShellItemArray::GetItemAt -> IShellItem
//       (or IFileDialog::GetResult -> IShellItem for save-style dialogs)
//       IShellItem::GetDisplayName(...)  <-- the string that becomes the path
//   We intercept GetResult(s) (the dialog is already closed by then) and swap
//   the one result item's GetDisplayName.
//
// Files in %TEMP%\fl_pathmap\ carry the conversation with the helper exe:
//   target.txt   (UTF-16LE)  the armed path. Present + fresh = armed.
//   result.txt   (UTF-16LE)  written when a swap fires; the served path.
//   unload.flag  (empty)     asks any loaded helper to restore and unload now.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>
#include <string>

#pragma comment(lib, "ole32.lib")

// ---- vtable method indices (fixed by the COM interface ABI) --------------- //
static const int IDX_GETRESULT  = 20;  // IFileDialog::GetResult
static const int IDX_GETRESULTS = 27;  // IFileOpenDialog::GetResults
static const int IDX_GETITEMAT  = 8;   // IShellItemArray::GetItemAt
static const int IDX_GETDISPLAY = 5;   // IShellItem::GetDisplayName

static const DWORD    ARM_EXPIRY_SEC   = 300;   // safety net: drop a forgotten arm (> exe hard timeout)
static const ULONGLONG STARTUP_GRACE_MS = 5000; // let the exe write target after attach
static const ULONGLONG IDLE_UNLOAD_MS   = 4000;  // leave when idle with nothing to do
static const DWORD    POLL_MS          = 150;

typedef HRESULT (STDMETHODCALLTYPE *CoCreate_t)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
typedef HRESULT (STDMETHODCALLTYPE *GetResult_t)(IFileOpenDialog*, IShellItem**);
typedef HRESULT (STDMETHODCALLTYPE *GetResults_t)(IFileOpenDialog*, IShellItemArray**);
typedef HRESULT (STDMETHODCALLTYPE *GetItemAt_t)(IShellItemArray*, DWORD, IShellItem**);
typedef HRESULT (STDMETHODCALLTYPE *GetDisplay_t)(IShellItem*, SIGDN, LPWSTR*);

static HMODULE          g_self = nullptr;
static CRITICAL_SECTION g_cs;

static CoCreate_t    g_realCoCreate   = nullptr;
static GetResult_t   g_realGetResult  = nullptr;
static GetResults_t  g_realGetResults = nullptr;
static GetDisplay_t  g_realGetDisplay = nullptr;
static volatile ULONGLONG* g_importSlot = nullptr; // qwindows.dll import slot we patched
static void**        g_dlgVtbl        = nullptr;    // FileOpenDialog shared vtable

static bool          g_armed  = false;
static std::wstring  g_path;
static volatile bool g_served = false;

// -------------------------------------------------------------------------- //
static std::wstring StateDir()
{
    wchar_t tmp[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (!n) return L"";
    std::wstring p(tmp, n);
    if (!p.empty() && p.back() != L'\\') p += L'\\';
    return p + L"fl_pathmap\\";
}
static std::wstring TargetFile() { return StateDir() + L"target.txt"; }
static std::wstring ResultFile() { return StateDir() + L"result.txt"; }
static std::wstring UnloadFlag() { return StateDir() + L"unload.flag"; }

static bool FileExists(const std::wstring& p)
{
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static std::wstring ReadWideFile(const std::wstring& path, FILETIME* mtime = nullptr)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    if (mtime) GetFileTime(h, nullptr, nullptr, mtime);
    DWORD size = GetFileSize(h, nullptr), got = 0;
    std::wstring out;
    if (size && size != INVALID_FILE_SIZE) {
        std::wstring buf(size / sizeof(wchar_t), L'\0');
        if (ReadFile(h, &buf[0], size, &got, nullptr))
            out.assign(buf.c_str(), got / sizeof(wchar_t));
    }
    CloseHandle(h);
    if (!out.empty() && out[0] == 0xFEFF) out.erase(0, 1);
    while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n' ||
                            out.back() == L' '  || out.back() == L'\t'))
        out.pop_back();
    return out;
}

static std::wstring ReadTarget()
{
    FILETIME ft{};
    std::wstring p = ReadWideFile(TargetFile(), &ft);
    if (p.empty()) return L"";
    FILETIME now; GetSystemTimeAsFileTime(&now);
    ULONGLONG a = (ULONGLONG(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    ULONGLONG b = (ULONGLONG(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    if (a && b > a && (b - a) / 10000000ULL > ARM_EXPIRY_SEC) {
        DeleteFileW(TargetFile().c_str());
        return L"";
    }
    return p;
}

static void WriteResult(const std::wstring& path)
{
    HANDLE h = CreateFileW(ResultFile().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    wchar_t bom = 0xFEFF; DWORD wrote;
    WriteFile(h, &bom, sizeof(bom), &wrote, nullptr);
    WriteFile(h, path.c_str(), (DWORD)(path.size() * sizeof(wchar_t)), &wrote, nullptr);
    CloseHandle(h);
}

// ---- vtable / import patch helpers --------------------------------------- //
static void* PatchSlot(void* obj, int index, void* replacement)
{
    void** vtbl = *reinterpret_cast<void***>(obj);
    DWORD old;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old))
        return nullptr;
    void* prev = vtbl[index];
    vtbl[index] = replacement;
    VirtualProtect(&vtbl[index], sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), &vtbl[index], sizeof(void*));
    return prev;
}
static void RestoreVtbl(void** vtbl, int index, void* orig)
{
    if (!vtbl || !orig) return;
    DWORD old;
    if (VirtualProtect(&vtbl[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        vtbl[index] = orig;
        VirtualProtect(&vtbl[index], sizeof(void*), old, &old);
        FlushInstructionCache(GetCurrentProcess(), &vtbl[index], sizeof(void*));
    }
}

// ---- intercepted IShellItem::GetDisplayName ------------------------------ //
static HRESULT STDMETHODCALLTYPE On_GetDisplayName(IShellItem* self, SIGDN sigdn, LPWSTR* out)
{
    EnterCriticalSection(&g_cs);
    bool serve = g_armed && !g_path.empty();
    std::wstring path = g_path;
    GetDisplay_t real = g_realGetDisplay;
    if (serve) {
        PatchSlot(self, IDX_GETDISPLAY, (void*)g_realGetDisplay);   // self-heal shared vtable
        WriteResult(path);
        g_armed = false;
        g_path.clear();
        DeleteFileW(TargetFile().c_str());
        g_served = true;                                            // tells the thread to leave
    }
    LeaveCriticalSection(&g_cs);

    if (serve && out) {
        *out = (LPWSTR)CoTaskMemAlloc((path.size() + 1) * sizeof(wchar_t));
        if (!*out) return E_OUTOFMEMORY;
        memcpy(*out, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
        return S_OK;
    }
    return real ? real(self, sigdn, out) : E_FAIL;
}

static void ArmResultItem(IShellItem* item)
{
    if (!item) return;
    void* prev = PatchSlot(item, IDX_GETDISPLAY, (void*)On_GetDisplayName);
    if (prev && prev != (void*)On_GetDisplayName) g_realGetDisplay = (GetDisplay_t)prev;
}

static HRESULT STDMETHODCALLTYPE On_GetResults(IFileOpenDialog* self, IShellItemArray** arr)
{
    HRESULT hr = g_realGetResults(self, arr);
    EnterCriticalSection(&g_cs);
    if (g_armed && SUCCEEDED(hr) && arr && *arr) {
        void** v = *reinterpret_cast<void***>(*arr);
        GetItemAt_t getItem = (GetItemAt_t)v[IDX_GETITEMAT];
        IShellItem* item = nullptr;
        if (SUCCEEDED(getItem(*arr, 0, &item)) && item) { ArmResultItem(item); item->Release(); }
    }
    LeaveCriticalSection(&g_cs);
    return hr;
}

static HRESULT STDMETHODCALLTYPE On_GetResult(IFileOpenDialog* self, IShellItem** item)
{
    HRESULT hr = g_realGetResult(self, item);
    EnterCriticalSection(&g_cs);
    if (g_armed && SUCCEEDED(hr) && item && *item) ArmResultItem(*item);
    LeaveCriticalSection(&g_cs);
    return hr;
}

// ---- intercepted ole32!CoCreateInstance ---------------------------------- //
static HRESULT STDMETHODCALLTYPE On_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer,
                                                     DWORD ctx, REFIID iid, LPVOID* out)
{
    HRESULT hr = g_realCoCreate(clsid, outer, ctx, iid, out);
    if (SUCCEEDED(hr) && out && *out && IsEqualCLSID(clsid, CLSID_FileOpenDialog)) {
        std::wstring target = ReadTarget();
        if (!target.empty()) {
            EnterCriticalSection(&g_cs);
            g_armed = true;
            g_path  = target;
            g_dlgVtbl = *reinterpret_cast<void***>(*out);
            if (g_dlgVtbl[IDX_GETRESULTS] != (void*)On_GetResults) {
                void* p = PatchSlot(*out, IDX_GETRESULTS, (void*)On_GetResults);
                if (p) g_realGetResults = (GetResults_t)p;
            }
            if (g_dlgVtbl[IDX_GETRESULT] != (void*)On_GetResult) {
                void* p = PatchSlot(*out, IDX_GETRESULT, (void*)On_GetResult);
                if (p) g_realGetResult = (GetResult_t)p;
            }
            LeaveCriticalSection(&g_cs);
        }
    }
    return hr;
}

// ---- install / remove the import patch on qwindows.dll ------------------- //
static bool PatchImport(HMODULE mod)
{
    BYTE* base = reinterpret_cast<BYTE*>(mod);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt  = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY imp = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!imp.VirtualAddress) return false;
    auto desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imp.VirtualAddress);
    for (; desc->Name; ++desc) {
        if (_stricmp((const char*)(base + desc->Name), "ole32.dll") != 0) continue;
        auto thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
        auto orig  = reinterpret_cast<IMAGE_THUNK_DATA*>(
                         base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        for (; orig->u1.AddressOfData; ++orig, ++thunk) {
            if (orig->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
            auto by = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + orig->u1.AddressOfData);
            if (strcmp((const char*)by->Name, "CoCreateInstance") != 0) continue;
            g_realCoCreate = (CoCreate_t)(ULONG_PTR)thunk->u1.Function;
            g_importSlot = reinterpret_cast<volatile ULONGLONG*>(&thunk->u1.Function);
            DWORD old;
            VirtualProtect((void*)g_importSlot, sizeof(void*), PAGE_READWRITE, &old);
            *g_importSlot = (ULONGLONG)On_CoCreateInstance;
            VirtualProtect((void*)g_importSlot, sizeof(void*), old, &old);
            return true;
        }
    }
    return false;
}

static void Uninstall()
{
    EnterCriticalSection(&g_cs);
    if (g_importSlot && g_realCoCreate) {               // restore the import slot first
        DWORD old;
        VirtualProtect((void*)g_importSlot, sizeof(void*), PAGE_READWRITE, &old);
        *g_importSlot = (ULONGLONG)g_realCoCreate;
        VirtualProtect((void*)g_importSlot, sizeof(void*), old, &old);
        g_importSlot = nullptr;
    }
    if (g_dlgVtbl) {                                     // restore the dialog vtable slots
        if (g_realGetResults) RestoreVtbl(g_dlgVtbl, IDX_GETRESULTS, (void*)g_realGetResults);
        if (g_realGetResult)  RestoreVtbl(g_dlgVtbl, IDX_GETRESULT,  (void*)g_realGetResult);
        g_dlgVtbl = nullptr;
    }
    g_armed = false;
    LeaveCriticalSection(&g_cs);
}

// One job then gone: install the patch, wait for the swap (or a cancel / idle /
// expiry), then undo every patch and unload this library.
static DWORD WINAPI LifeThread(LPVOID)
{
    HMODULE qt = nullptr;
    for (int i = 0; i < 300 && !qt; ++i) {              // wait up to ~30 s for Qt
        qt = GetModuleHandleW(L"qwindows.dll");
        if (qt && !PatchImport(qt)) qt = nullptr;
        if (!qt) Sleep(100);
    }
    if (!qt) { FreeLibraryAndExitThread(g_self, 0); return 0; }

    ULONGLONG loaded = GetTickCount64(), lastArmed = loaded;
    bool everArmed = false;
    for (;;) {
        Sleep(POLL_MS);
        if (g_served) break;
        if (FileExists(UnloadFlag())) break;
        bool armed = FileExists(TargetFile()) && !ReadTarget().empty();
        ULONGLONG now = GetTickCount64();
        if (armed) { everArmed = true; lastArmed = now; continue; }
        if (now - loaded > STARTUP_GRACE_MS &&
            (!everArmed || now - lastArmed > IDLE_UNLOAD_MS))
            break;
    }
    Uninstall();
    FreeLibraryAndExitThread(g_self, 0);
    return 0;
}

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = mod;
        DisableThreadLibraryCalls(mod);
        InitializeCriticalSection(&g_cs);
        CreateThread(nullptr, 0, LifeThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
