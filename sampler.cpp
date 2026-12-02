// ============================================================================
//  sampler.cpp - Glidepath's hitch recorder (diagnostics; off by default)
// ----------------------------------------------------------------------------
//  Glidepath only sees what a game asks of Direct3D 12. A hitch with no slow
//  GPU memory request and no shader compile in it happened in the game's own
//  CPU work - gameplay, physics, garbage collection, streaming objects in -
//  and this finds out which.
//
//  A sampler thread looks at the game's main threads (GameThread,
//  RenderThread, RHIThread by default) about 1000 times a second: it pauses
//  each one for a few microseconds, reads where it is and walks its call
//  stack, and lets it go. The last few seconds of samples are kept in a ring.
//  When Glidepath logs a HITCH, the samples from that frame are summed up per
//  thread and written to glidepath_hitches.txt as module+offset addresses:
//  the functions the thread spent its time in ("self") and the calls on its
//  stack ("stack"). tools/symbolize.py turns those into function names, with
//  the game's PDB when it ships one.
//
//  Safety: while a thread is paused nothing here takes a lock or allocates.
//  Stacks are walked with a module table built beforehand (each module's
//  .pdata) and RtlVirtualUnwind, which only reads memory; every read is
//  guarded, and a walk that goes wrong just stops early.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <string>
#include <algorithm>
#include <unordered_map>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
#define SLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// ----------------------------------------------------------------------------
// Settings ([Diagnostics] in glidepath.ini)
// ----------------------------------------------------------------------------
static int  s_on = 0, s_hz = 1000;
static int  s_testEverySec = 0;   // [Diagnostics] TestReportEverySec: testing only - a report on a timer, no hitch needed
static char s_names[256] = "GameThread,RenderThread,RHIThread";
static char s_outPath[MAX_PATH];
static LONGLONG s_freq;

// ----------------------------------------------------------------------------
// Modules: built by the sampler thread while no game thread is paused
// ----------------------------------------------------------------------------
struct Mod
{
    UINT64 base, end;
    const RUNTIME_FUNCTION* pdata;
    DWORD npdata;
    char name[64];
    char path[MAX_PATH];
};
static std::vector<Mod> s_mods;   // sorted by base; only the sampler thread touches it

// The module's unwind table (.pdata), read under a guard (no C++ objects here: __try).
static void ReadPdata(Mod& m)
{
    __try
    {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)m.base;
        IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(m.base + dos->e_lfanew);
        IMAGE_DATA_DIRECTORY& ex = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (ex.VirtualAddress && ex.Size)
        {
            m.pdata = (const RUNTIME_FUNCTION*)(m.base + ex.VirtualAddress);
            m.npdata = ex.Size / sizeof(RUNTIME_FUNCTION);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { m.pdata = NULL; m.npdata = 0; }
}

static void BuildModules()
{
    HMODULE list[1024]; DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), list, sizeof(list), &need)) return;
    DWORD n = std::min<DWORD>(need / sizeof(HMODULE), 1024);
    std::vector<Mod> mods;
    mods.reserve(n);
    for (DWORD i = 0; i < n; ++i)
    {
        MODULEINFO mi = {};
        if (!K32GetModuleInformation(GetCurrentProcess(), list[i], &mi, sizeof(mi))) continue;
        Mod m = {};
        m.base = (UINT64)mi.lpBaseOfDll; m.end = m.base + mi.SizeOfImage;
        GetModuleFileNameA(list[i], m.path, MAX_PATH);
        const char* slash = strrchr(m.path, '\\');
        strncpy_s(m.name, sizeof(m.name), slash ? slash + 1 : m.path, _TRUNCATE);
        ReadPdata(m);
        mods.push_back(m);
    }
    std::sort(mods.begin(), mods.end(), [](const Mod& a, const Mod& b) { return a.base < b.base; });
    s_mods.swap(mods);
}

static int ModOf(UINT64 pc)
{
    int lo = 0, hi = (int)s_mods.size() - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        if (pc < s_mods[mid].base) hi = mid - 1;
        else if (pc >= s_mods[mid].end) lo = mid + 1;
        else return mid;
    }
    return -1;
}

static const RUNTIME_FUNCTION* FuncOf(const Mod& m, UINT64 pc)
{
    if (!m.pdata) return NULL;
    DWORD rva = (DWORD)(pc - m.base);
    int lo = 0, hi = (int)m.npdata - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        if (rva < m.pdata[mid].BeginAddress) hi = mid - 1;
        else if (rva >= m.pdata[mid].EndAddress) lo = mid + 1;
        else return &m.pdata[mid];
    }
    return NULL;
}

// ----------------------------------------------------------------------------
// Samples
// ----------------------------------------------------------------------------
static const int MAX_FRAMES = 28;
static const int MAX_THREADS = 64;
static const int RING = 65536;   // ~4 s at 250 Hz x 64 threads

struct Sample { LONGLONG qpc; BYTE thread, n; UINT64 pc[MAX_FRAMES]; };
static Sample* s_ring;
static LONG64  s_written;

struct Tracked { DWORD tid; HANDLE h; char name[48]; };
static Tracked s_threads[MAX_THREADS];
static int     s_nThreads;

// Walks the paused thread's stack into `out`. No locks, no allocation.
static int Walk(CONTEXT* c, UINT64* out)
{
    int n = 0;
    __try
    {
        while (n < MAX_FRAMES && c->Rip)
        {
            out[n++] = c->Rip;
            int mi = ModOf(c->Rip);
            const RUNTIME_FUNCTION* f = mi >= 0 ? FuncOf(s_mods[mi], c->Rip) : NULL;
            if (!f)
            {
                // a leaf function (or code without unwind data): the return address is on top
                c->Rip = *(UINT64*)c->Rsp;
                c->Rsp += 8;
            }
            else
            {
                void* handler = NULL; UINT64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, s_mods[mi].base, c->Rip, (PRUNTIME_FUNCTION)f, c, &handler, &frame, NULL);
            }
            if (c->Rip < 0x10000) break;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return n;
}

static LONG s_dropSuspend, s_dropContext, s_dropEmpty;   // samples lost, by why (in each report)
static DWORD s_lastCtxError;

static void SampleThread(int t)
{
    HANDLE h = s_threads[t].h;
    if (SuspendThread(h) == (DWORD)-1) { ++s_dropSuspend; return; }
    CONTEXT c = {};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    Sample* s = &s_ring[s_written % RING];
    s->n = 0;
    if (GetThreadContext(h, &c)) { s->n = (BYTE)Walk(&c, s->pc); if (!s->n) ++s_dropEmpty; }
    else { ++s_dropContext; s_lastCtxError = GetLastError(); }
    ResumeThread(h);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    s->qpc = q.QuadPart; s->thread = (BYTE)t;
    if (s->n) s_written++;
}

// ----------------------------------------------------------------------------
// Finding the game's threads by name
// ----------------------------------------------------------------------------
static bool NameWanted(const char* name)
{
    char list[256]; strncpy_s(list, sizeof(list), s_names, _TRUNCATE);
    char* ctx = NULL;
    for (char* w = strtok_s(list, ",", &ctx); w; w = strtok_s(NULL, ",", &ctx))
    {
        while (*w == ' ') ++w;
        size_t n = strlen(w);
        while (n && w[n - 1] == ' ') w[--n] = 0;
        if (n && _strnicmp(name, w, n) == 0) return true;
    }
    return false;
}

// Threads = * : for engines whose thread names aren't known (Wild Hearts' Katana engine).
// Every 2 s each thread's CPU time is read; at 30 s and again at 60 s the threads that used
// the most CPU since the last look (up to MAX_THREADS, Glidepath's own left out) are sampled,
// and every named thread is listed once in the log with its CPU use.
static void FindBusiestThreads(double secs)
{
    struct Seen { DWORD tid; ULONGLONG cpu; ULONGLONG delta; char name[48]; };
    static Seen seen[1024]; static int nSeen = 0; static int picks = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = { sizeof(te) };
    DWORD me = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != me) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME c, x, k, u; ULONGLONG cpu = 0;
        if (GetThreadTimes(h, &c, &x, &k, &u))
            cpu = (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
        int i = 0;
        while (i < nSeen && seen[i].tid != te.th32ThreadID) ++i;
        if (i == nSeen)
        {
            if (nSeen >= 1024) { CloseHandle(h); continue; }
            ++nSeen; seen[i].tid = te.th32ThreadID; seen[i].cpu = cpu; seen[i].delta = 0; seen[i].name[0] = 0;
            PWSTR wname = NULL;
            if (SUCCEEDED(GetThreadDescription(h, &wname)) && wname)
            { WideCharToMultiByte(CP_UTF8, 0, wname, -1, seen[i].name, sizeof(seen[i].name), NULL, NULL); LocalFree(wname); }
        }
        else { seen[i].delta = cpu - seen[i].cpu; seen[i].cpu = cpu; }
        CloseHandle(h);
    }
    CloseHandle(snap);
    if (!((picks == 0 && secs >= 30) || (picks == 1 && secs >= 60) || (picks == 2 && secs >= 90))) return;
    ++picks;
    // the busiest since the last look
    int order[1024]; for (int i = 0; i < nSeen; ++i) order[i] = i;
    std::sort(order, order + nSeen, [](int a, int b) { return seen[a].delta > seen[b].delta; });
    if (picks == 1)
        for (int j = 0; j < nSeen && j < 24; ++j)
            SLOG("HITCHREC: thread %lu '%s' - %.0f%% of a core over the last 2 s", seen[order[j]].tid, seen[order[j]].name[0] ? seen[order[j]].name : "(no name)", seen[order[j]].delta / 200000.0);
    for (int j = 0; j < nSeen && s_nThreads < MAX_THREADS; ++j)
    {
        Seen& s = seen[order[j]];
        // any thread that has done real work: a loading thread is busy only in bursts (Wild Hearts)
        if ((s.delta < 10000 && s.cpu < 3000000) || !_strnicmp(s.name, "Glidepath", 9) || s.tid == GetCurrentThreadId()) continue;
        bool known = false;
        for (int t = 0; t < s_nThreads && !known; ++t) known = s_threads[t].tid == s.tid;
        if (known) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, s.tid);
        if (!h) continue;
        Tracked& t = s_threads[s_nThreads++];
        t.tid = s.tid; t.h = h;
        if (s.name[0]) strncpy_s(t.name, sizeof(t.name), s.name, _TRUNCATE);
        else _snprintf_s(t.name, sizeof(t.name), _TRUNCATE, "thread%lu", s.tid);
        typedef LONG (NTAPI* PFN_NtQIT)(HANDLE, int, PVOID, ULONG, PULONG);
        static PFN_NtQIT qit = (PFN_NtQIT)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
        ULONG io = 99; if (qit) qit(h, 43 /* ThreadIoPriority */, &io, sizeof(io), NULL);
        SLOG("HITCHREC: sampling %s (thread %lu, %.1f%% of a core lately, %.2f s CPU so far, priority %d, I/O priority %lu)", t.name, s.tid, s.delta / 200000.0, s.cpu / 1e7, GetThreadPriority(h), io);
    }
}

static void FindThreads()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te = { sizeof(te) };
    DWORD me = GetCurrentProcessId(), self = GetCurrentThreadId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != me || te.th32ThreadID == self || s_nThreads >= MAX_THREADS) continue;
        bool known = false;
        for (int i = 0; i < s_nThreads && !known; ++i) known = s_threads[i].tid == te.th32ThreadID;
        if (known) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        PWSTR wname = NULL; char name[48] = "";
        if (SUCCEEDED(GetThreadDescription(h, &wname)) && wname)
        {
            WideCharToMultiByte(CP_UTF8, 0, wname, -1, name, sizeof(name), NULL, NULL);
            LocalFree(wname);
        }
        if (name[0] && NameWanted(name))
        {
            Tracked& t = s_threads[s_nThreads++];
            t.tid = te.th32ThreadID; t.h = h;
            strncpy_s(t.name, sizeof(t.name), name, _TRUNCATE);
            SLOG("HITCHREC: sampling %s (thread %lu)", name, te.th32ThreadID);
        }
        else CloseHandle(h);
    }
    CloseHandle(snap);
}

// ----------------------------------------------------------------------------
// Hitch reports
// ----------------------------------------------------------------------------
struct Request { LONGLONG end, dur; double atMs; };
static Request       s_req[64];
static volatile LONG s_reqHead, s_reqTail;   // the frame thread writes head, the sampler reads tail
static LONG          s_reports;

void SamplerOnHitch(LONGLONG frameEnd, LONGLONG frameTicks, double atMs)
{
    if (!s_on || !s_ring) return;
    LONG h = s_reqHead;
    if (h - s_reqTail >= 64) return;   // full: drop this one
    s_req[h % 64] = { frameEnd, frameTicks, atMs };
    InterlockedExchange(&s_reqHead, h + 1);
}

static std::string Where(UINT64 pc, bool function)
{
    int mi = ModOf(pc);
    char b[128];
    if (mi < 0) { _snprintf_s(b, sizeof(b), _TRUNCATE, "?+0x%llX", (unsigned long long)pc); return b; }
    const Mod& m = s_mods[mi];
    UINT64 at = pc;
    if (function) { const RUNTIME_FUNCTION* f = FuncOf(m, pc); if (f) at = m.base + f->BeginAddress; }
    _snprintf_s(b, sizeof(b), _TRUNCATE, "%s+0x%llX", m.name, (unsigned long long)(at - m.base));
    return b;
}

static void WriteModules(FILE* f)
{
    fprintf(f, "MODULES\n");
    for (auto& m : s_mods) fprintf(f, "  %s | 0x%llX | %s\n", m.name, (unsigned long long)(m.end - m.base), m.path);
}

static void Report(const Request& r)
{
    LONGLONG margin = s_freq / 100;   // 10 ms before the frame: the game thread works a frame ahead
    LONGLONG from = r.end - r.dur - margin, to = r.end;
    FILE* f = NULL;
    bool fresh = GetFileAttributesA(s_outPath) == INVALID_FILE_ATTRIBUTES;
    if (fopen_s(&f, s_outPath, "a") || !f) return;
    if (fresh || s_reports == 0)
    {
        fprintf(f, "=== Glidepath hitch recorder - %d Hz on: %s\n", s_hz, s_names);
        WriteModules(f);
    }
    ++s_reports;
    fprintf(f, "\nHITCH %.1f ms at %.1f ms (frame plus 10 ms before it) | samples lost so far: suspend %ld, context %ld (error %lu), empty %ld\n",
            r.dur * 1000.0 / s_freq, r.atMs, s_dropSuspend, s_dropContext, s_lastCtxError, s_dropEmpty);
    LONG64 last = s_written;
    LONG64 first = last > RING ? last - RING : 0;
    for (int t = 0; t < s_nThreads; ++t)
    {
        std::unordered_map<std::string, int> self, incl;
        int samples = 0;
        for (LONG64 i = last - 1; i >= first; --i)
        {
            const Sample& s = s_ring[i % RING];
            if (s.qpc < from) break;
            if (s.qpc > to || s.thread != t) continue;
            ++samples;
            self[Where(s.pc[0], true)]++;
            std::vector<std::string> seen;
            for (int k = 0; k < s.n; ++k)
            {
                std::string w = Where(s.pc[k], true);
                if (std::find(seen.begin(), seen.end(), w) == seen.end()) { seen.push_back(w); incl[w]++; }
            }
        }
        fprintf(f, "  %s: %d samples\n", s_threads[t].name, samples);
        if (!samples) continue;
        auto top = [&](std::unordered_map<std::string, int>& m, const char* label, size_t k) {
            std::vector<std::pair<std::string, int>> v(m.begin(), m.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            fprintf(f, "    %s:", label);
            for (size_t i = 0; i < v.size() && i < k; ++i) fprintf(f, " %s x%d%s", v[i].first.c_str(), v[i].second, i + 1 < std::min(k, v.size()) ? " |" : "");
            fprintf(f, "\n");
        };
        top(self, "self", 8);
        top(incl, "stack", 24);
    }
    fclose(f);
}

static DWORD WINAPI SamplerThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath hitch recorder");
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LONGLONG period = 10000000ll / s_hz;   // 100 ns units
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    LONGLONG lastScan = 0;
    for (;;)
    {
        QueryPerformanceCounter(&q);
        if (q.QuadPart - lastScan > s_freq * 2)   // new threads and modules every 2 s
        {
            lastScan = q.QuadPart;
            static LONGLONG t0 = q.QuadPart;
            if (s_names[0] == '*') FindBusiestThreads((double)(q.QuadPart - t0) / s_freq);
            else if (s_nThreads < MAX_THREADS) FindThreads();   // until every configured thread is found (new ones keep appearing)
            BuildModules();
        }
        for (int t = 0; t < s_nThreads; ++t) SampleThread(t);
        static LONGLONG lastTest = 0;
        if (s_testEverySec && q.QuadPart - lastTest > s_freq * s_testEverySec)
        {
            if (lastTest) Report({ q.QuadPart, s_freq / 5, 0.0 });   // the last 200 ms
            lastTest = q.QuadPart;
        }
        while (s_reqTail != s_reqHead)
        {
            Request r = s_req[s_reqTail % 64];
            InterlockedIncrement(&s_reqTail);
            Report(r);
        }
        if (timer)
        {
            LARGE_INTEGER due; due.QuadPart = -period;
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(timer, 100);
        }
        else Sleep(1);
    }
}

// ----------------------------------------------------------------------------
// Interface (glidepath.cpp)
// ----------------------------------------------------------------------------
void SamplerSetLog(PFN_Log fn) { s_log = fn; }

void SamplerInit(const char* ini, const char* dir)
{
    s_on = GetPrivateProfileIntA("Diagnostics", "HitchRecorder", 0, ini) ? 1 : 0;
    s_hz = GetPrivateProfileIntA("Diagnostics", "SampleHz", 1000, ini);
    if (s_hz < 100 || s_hz > 4000) s_hz = 1000;
    s_testEverySec = GetPrivateProfileIntA("Diagnostics", "TestReportEverySec", 0, ini);
    GetPrivateProfileStringA("Diagnostics", "Threads", "GameThread,RenderThread,RHIThread", s_names, sizeof(s_names), ini);
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    _snprintf_s(s_outPath, sizeof(s_outPath), _TRUNCATE, "%sglidepath_hitches.txt", dir);
    SLOG("config: [Diagnostics] HitchRecorder = %d | SampleHz = %d | Threads = %s", s_on, s_hz, s_names);
    if (!s_on) return;
    DeleteFileA(s_outPath);   // one launch per file
    s_ring = (Sample*)VirtualAlloc(NULL, sizeof(Sample) * RING, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!s_ring) { s_on = 0; SLOG("HITCHREC: no memory - off"); return; }
    HANDLE t = CreateThread(NULL, 0, SamplerThread, NULL, 0, NULL);
    if (t) CloseHandle(t); else s_on = 0;
    SLOG("HITCHREC: %s - reports to glidepath_hitches.txt", s_on ? "on" : "FAILED to start");
}
