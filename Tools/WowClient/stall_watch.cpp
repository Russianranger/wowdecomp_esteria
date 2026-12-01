// Not in the original: the stall watch, built with the crash logger (WOWCLIENT_CRASH_LOG).
//
// WOWCLIENT_STALL_WATCH=<seconds> (5..600) starts a thread that watches the main thread's progress
// (Engine/Source/Platform/LoadWatch.h: painted frames, interface files and add-ons, finished reads). When none
// comes for that long it writes a report to Logs\WowClient_stall.log and stderr: what the interface load and the
// file reads were doing, how busy the main thread was, its native stack (module+offset; symbolize with the
// build's PDB) and its Lua stack. It repeats while the stall lasts (every 30 s for two minutes, then every five).
//
// WOWCLIENT_STALL_ABORT=<seconds> also stops a Lua script that has kept the main thread busy that long without
// progress: a Lua error at its current line ("stopped by the Esteria stall watch"), so the interface goes on
// loading without it and the error names the file and line.
//
// WOWCLIENT_UI_TRACE=1 writes the interface load trace, Logs\UILoad.log: each stage, add-on and file as it
// begins, the slow ones when they end, and each add-on's load errors.
//
// While the main thread is suspended for a sample nothing here takes a lock: only its registers, its own stack
// and the Lua state's call frames are read, and every read of the Lua state is guarded.
#include <windows.h>
#include <tlhelp32.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "Engine/Source/Platform/LoadWatch.h"
#include "Engine/Source/lua-5.1/src/lua.h"

lua_State* FrameScript_GetContext();

namespace Blizzard {
namespace Log {
void Printf(int32_t logClass, const char* name, const char* format, ...);
}
}

// The crash logger does not report the stall watch's own guarded reads (crash_log.cpp).
std::atomic<DWORD> g_stallWatchProbeThread{0};

namespace {

constexpr int kFrames = 40;
constexpr int kLuaText = 2048;
constexpr int kMaxReports = 40;
constexpr int kMaxThreadDumps = 3;

HANDLE s_mainThread = nullptr;
DWORD s_mainThreadId = 0;
ULONG_PTR s_mainStackBase = 0;
uint32_t s_stallSeconds = 0;
uint32_t s_abortSeconds = 0;
HANDLE s_log = INVALID_HANDLE_VALUE;
CRITICAL_SECTION s_writeLock;
uintptr_t s_exeBase = 0;
uintptr_t s_exeCodeBegin = 0;
uintptr_t s_exeCodeEnd = 0;

// What the hook does when it next runs on the main thread: 1 writes the Lua stack, 2 also stops the script.
std::atomic<int> s_hookAction{0};
std::atomic<uint32_t> s_hookStall{0};

uint32_t EnvSeconds(const char* name, uint32_t low, uint32_t high) {
    const char* value = std::getenv(name);

    if (!value || !*value) {
        return 0;
    }

    const unsigned long seconds = std::strtoul(value, nullptr, 10);
    return seconds < low ? low : seconds > high ? high : static_cast<uint32_t>(seconds);
}

// Account, realm and character names are private: WTF\Account\<name>\...\SavedVariables -> WTF\Account\*\SavedVariables.
void Sanitize(char* text) {
    static const char kAccount[] = "wtf\\account\\";
    const size_t length = sizeof(kAccount) - 1;

    for (char* at = text; *at; at++) {
        size_t i = 0;

        for (; i < length && at[i]; i++) {
            const char c = at[i] == '/' ? '\\' : static_cast<char>(at[i] >= 'A' && at[i] <= 'Z' ? at[i] + 32 : at[i]);

            if (c != kAccount[i]) {
                break;
            }
        }

        if (i != length) {
            continue;
        }

        char* name = at + length;
        char* end = name;

        // Realm names may hold spaces: only a quote, a line end or a "file:line" colon ends the path early.
        while (*end && *end != '"' && *end != '\'' && *end != '\n' && *end != ':' && _strnicmp(end, "SavedVariables", 14)) {
            end++;
        }

        // "*\" before SavedVariables (the name ended with a separator), else "*".
        const bool keepSeparator = *end && !_strnicmp(end, "SavedVariables", 14) && end - name >= 2;

        if (end > name) {
            name[0] = '*';
            char* rest = name + 1;

            if (keepSeparator) {
                *rest++ = '\\';
            }

            std::memmove(rest, end, std::strlen(end) + 1);
            at = rest - 1;
        }
    }
}

void Write(const char* text) {
    char line[4096];
    strncpy_s(line, sizeof(line), text, _TRUNCATE);
    Sanitize(line);
    EnterCriticalSection(&s_writeLock);

    if (s_log != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(s_log, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    }

    std::fputs(line, stderr);
    std::fflush(stderr);
    LeaveCriticalSection(&s_writeLock);
}

void Writef(const char* format, ...) {
    char line[4096];
    va_list args;
    va_start(args, format);
    _vsnprintf_s(line, sizeof(line), _TRUNCATE, format, args);
    va_end(args);
    Write(line);
}

void TraceLine(const char* text) {
    char line[700];
    strncpy_s(line, sizeof(line), text, _TRUNCATE);
    Sanitize(line);
    Blizzard::Log::Printf(1, "Logs/UILoad.log", "%s\n", line);
}

void ModuleOffset(uintptr_t address, char* out, size_t size) {
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &module) && module) {
        GetModuleFileNameA(module, path, sizeof(path));
        const char* name = std::strrchr(path, '\\');
        _snprintf_s(out, size, _TRUNCATE, "%s+0x%llX", name ? name + 1 : path,
                    static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(module)));
    } else {
        _snprintf_s(out, size, _TRUNCATE, "0x%llX", static_cast<unsigned long long>(address));
    }
}

void FindExeCode() {
    s_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(s_exeBase);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(s_exeBase + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);

    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, section++) {
        if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            const uintptr_t begin = s_exeBase + section->VirtualAddress;
            const uintptr_t end = begin + section->Misc.VirtualSize;

            if (!s_exeCodeBegin || begin < s_exeCodeBegin) s_exeCodeBegin = begin;
            if (end > s_exeCodeEnd) s_exeCodeEnd = end;
        }
    }
}

bool InExeCode(uintptr_t address) {
    return address >= s_exeCodeBegin && address < s_exeCodeEnd;
}

// ------------------------------------------------------------------ a sample of a suspended thread

struct Sample {
    uintptr_t frames[kFrames];
    int count = 0;
    bool scanned = false;  // the frames are return-address candidates from a stack scan, not a frame chain
    char lua[kLuaText];
    int luaFrames = 0;
    bool luaGuardFailed = false;
};

#if defined(_M_ARM64)
uintptr_t ProgramCounter(const CONTEXT& context) { return context.Pc; }
uintptr_t StackPointer(const CONTEXT& context) { return context.Sp; }
#elif defined(_M_X64)
uintptr_t ProgramCounter(const CONTEXT& context) { return context.Rip; }
uintptr_t StackPointer(const CONTEXT& context) { return context.Rsp; }
#else
uintptr_t ProgramCounter(const CONTEXT& context) { return context.Eip; }
uintptr_t StackPointer(const CONTEXT& context) { return context.Esp; }
#endif

// [sp, top) of the thread's committed stack, or false.
bool StackRange(uintptr_t sp, uintptr_t knownTop, uintptr_t& top) {
    if (knownTop && sp < knownTop && knownTop - sp <= (256u << 20)) {
        top = knownTop;
        return true;
    }

    MEMORY_BASIC_INFORMATION info = {};

    if (!VirtualQuery(reinterpret_cast<LPCVOID>(sp), &info, sizeof(info)) || info.State != MEM_COMMIT) {
        return false;
    }

    top = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    return top > sp;
}

void Add(Sample& sample, uintptr_t pc) {
    if (pc && sample.count < kFrames) {
        sample.frames[sample.count++] = pc;
    }
}

// ARM64 Windows keeps the {x29, x30} frame chain (the ABI requires it); x64 code has none, so there the stack is
// scanned for values that point into the executable's code.
void Walk(const CONTEXT& context, uintptr_t knownTop, int limit, Sample& sample) {
    const uintptr_t sp = StackPointer(context);
    uintptr_t top = 0;
    Add(sample, ProgramCounter(context));

    if (!StackRange(sp, knownTop, top)) {
        return;
    }

#if defined(_M_ARM64)
    Add(sample, context.Lr);
    uintptr_t fp = context.Fp;
    uintptr_t previous = sp;

    while (sample.count < limit && fp >= previous && fp + 16 <= top && !(fp & 7)) {
        const uintptr_t next = reinterpret_cast<const uintptr_t*>(fp)[0];
        const uintptr_t ret = reinterpret_cast<const uintptr_t*>(fp)[1];

        if (!ret) {
            break;
        }

        Add(sample, ret);

        if (next <= fp) {
            break;
        }

        previous = fp;
        fp = next;
    }

    if (sample.count >= 4) {
        return;
    }
#endif

    sample.scanned = true;

    constexpr uintptr_t word = sizeof(uintptr_t);

    for (uintptr_t at = (sp + word - 1) & ~(word - 1); at + word <= top && at < sp + (256u << 10) && sample.count < limit; at += word) {
        const uintptr_t value = *reinterpret_cast<const uintptr_t*>(at);

        if (InExeCode(value)) {
            Add(sample, value);
        }
    }
}

void LuaStack(lua_State* L, char* out, size_t size, int& frames) {
    size_t used = 0;
    frames = 0;
    out[0] = '\0';
    lua_Debug ar;

    for (int level = 0; level < 24 && lua_getstack(L, level, &ar); level++) {
        if (!lua_getinfo(L, "Sln", &ar)) {
            break;
        }

        const int written = _snprintf_s(out + used, size - used, _TRUNCATE, "    [%d] %s:%d%s%s%s%s\n", level, ar.short_src,
                                        ar.currentline, ar.namewhat && *ar.namewhat ? " in " : "",
                                        ar.namewhat ? ar.namewhat : "", ar.name ? " " : "", ar.name ? ar.name : "");

        if (written < 0) {
            break;
        }

        used += static_cast<size_t>(written);
        frames++;
    }
}

bool GuardedLuaStack(lua_State* L, char* out, size_t size, int& frames) {
    __try {
        LuaStack(L, out, size, frames);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
        frames = 0;
        return false;
    }
}

void LuaHook(lua_State* L, lua_Debug*);

// Suspends the main thread, samples it, optionally arms the Lua hook, resumes it. No lock is taken meanwhile.
bool SampleMain(Sample& sample, int armHook) {
    if (SuspendThread(s_mainThread) == static_cast<DWORD>(-1)) {
        return false;
    }

    CONTEXT context = {};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    const bool haveContext = GetThreadContext(s_mainThread, &context) != 0;

    if (haveContext) {
        Walk(context, s_mainStackBase, kFrames, sample);
    }

    lua_State* L = FrameScript_GetContext();

    if (L) {
        sample.luaGuardFailed = !GuardedLuaStack(L, sample.lua, sizeof(sample.lua), sample.luaFrames);

        if (armHook && sample.luaFrames > 0 && !sample.luaGuardFailed) {
            // Line events: a loop's backward jump runs the hook too. The hook removes itself.
            const int previous = s_hookAction.load();
            s_hookAction.store(armHook > previous ? armHook : previous);
            lua_sethook(L, LuaHook, LUA_MASKLINE, 0);
        }
    }

    ResumeThread(s_mainThread);
    return haveContext;
}

void WriteFrames(const Sample& sample, const char* indent) {
    for (int i = 0; i < sample.count; i++) {
        char where[MAX_PATH + 32];
        ModuleOffset(sample.frames[i], where, sizeof(where));
        Writef("%s#%02d %s\n", indent, i, where);
    }
}

// ------------------------------------------------------------------ the hook, on the main thread

void LuaHook(lua_State* L, lua_Debug*) {
    const int action = s_hookAction.exchange(0);
    lua_sethook(L, nullptr, 0, 0);

    if (!action) {
        return;
    }

    char text[kLuaText];
    int frames = 0;
    LuaStack(L, text, sizeof(text), frames);
    Writef("STALL Lua stack, taken on the main thread%s:\n%s", action == 2 ? " (stopping the script)" : "", text);

    if (action == 2) {
        lua_Debug ar;
        char where[128] = "";

        if (lua_getstack(L, 0, &ar) && lua_getinfo(L, "Sl", &ar) && ar.currentline > 0) {
            _snprintf_s(where, sizeof(where), _TRUNCATE, "%s:%d: ", ar.short_src, ar.currentline);
        }

        lua_pushfstring(L, "%sstopped by the Esteria stall watch after %d s without progress", where,
                        static_cast<int>(s_hookStall.load()));
        lua_error(L);
    }
}

// ------------------------------------------------------------------ reports

void WriteLabel(const char* what, Esteria::LoadWatch::Label& label, uint32_t now) {
    if (!label.active.load(std::memory_order_acquire)) {
        return;
    }

    char text[sizeof(label.text)];
    std::memcpy(text, label.text, sizeof(text));
    text[sizeof(text) - 1] = '\0';
    Writef("  %s: %s (%.1f s)\n", what, text, (now - label.since.load()) / 1000.0);
}

uint64_t ThreadCpu(HANDLE thread) {
    FILETIME created, exited, kernel, user;

    if (!GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
        return UINT64_MAX;
    }

    return (static_cast<uint64_t>(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) +
           (static_cast<uint64_t>(user.dwHighDateTime) << 32 | user.dwLowDateTime);
}

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);

void ThreadName(HANDLE thread, char* out, size_t size) {
    out[0] = '\0';
    static const auto get = reinterpret_cast<GetThreadDescriptionFn>(
        GetProcAddress(GetModuleHandleA("kernelbase.dll"), "GetThreadDescription"));
    PWSTR name = nullptr;

    if (get && SUCCEEDED(get(thread, &name)) && name) {
        WideCharToMultiByte(CP_UTF8, 0, name, -1, out, static_cast<int>(size), nullptr, nullptr);
        LocalFree(name);
    }
}

void DumpOtherThreads() {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);

    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }

    THREADENTRY32 entry = {};
    entry.dwSize = sizeof(entry);
    const DWORD self = GetCurrentThreadId();
    int dumped = 0;

    for (BOOL more = Thread32First(snapshot, &entry); more && dumped < 48; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == self || entry.th32ThreadID == s_mainThreadId) {
            continue;
        }

        const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);

        if (!thread) {
            continue;
        }

        Sample sample;

        if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
            CONTEXT context = {};
            context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;

            if (GetThreadContext(thread, &context)) {
                Walk(context, 0, 8, sample);
            }

            ResumeThread(thread);
        }

        char name[96];
        ThreadName(thread, name, sizeof(name));
        const uint64_t cpu = ThreadCpu(thread);
        CloseHandle(thread);
        Writef("  thread %lu%s%s, CPU %.1f s:\n", entry.th32ThreadID, name[0] ? " " : "", name,
               cpu == UINT64_MAX ? -1.0 : cpu / 1e7);
        WriteFrames(sample, "    ");
        dumped++;
    }

    CloseHandle(snapshot);
}

void Report(int number, uint32_t stalledMs, uint32_t sessionMs, uint64_t cpuDelta, uint32_t cpuWallMs, bool threads) {
    const uint32_t now = Esteria::LoadWatch::NowMs();
    Writef("STALL %d at %u:%02u into the session: no progress on the main thread for %.1f s\n", number,
           sessionMs / 60000, sessionMs / 1000 % 60, stalledMs / 1000.0);
    WriteLabel("interface stage", Esteria::LoadWatch::uiStage, now);
    WriteLabel("add-on", Esteria::LoadWatch::addOn, now);
    WriteLabel("interface file", Esteria::LoadWatch::uiFile, now);
    WriteLabel("main thread waits for the read of", Esteria::LoadWatch::waitRead, now);

    for (int i = 0; i < 3; i++) {
        char what[32];
        _snprintf_s(what, sizeof(what), _TRUNCATE, "read thread %d reads", i);
        WriteLabel(what, Esteria::LoadWatch::reading[i], now);
    }

    if (cpuDelta != UINT64_MAX && cpuWallMs) {
        Writef("  main thread CPU: %.1f s in the last %.1f s (%u%%)\n", cpuDelta / 1e7, cpuWallMs / 1000.0,
               static_cast<unsigned>(cpuDelta / 100 / cpuWallMs));
    }

    // Samples a second apart show whether it is stuck in one place or looping.
    for (int i = 0; i < 2; i++) {
        Sample sample;
        const int arm = number == 1 && i == 0 ? 1 : 0;

        if (!SampleMain(sample, arm)) {
            Writef("  main thread: no sample (suspend or context failed)\n");
            break;
        }

        Writef("  main thread stack%s (sample %d):\n", sample.scanned ? ", scanned for return addresses" : "", i + 1);
        WriteFrames(sample, "    ");

        if (sample.luaGuardFailed) {
            Writef("  main thread Lua stack: unreadable while suspended\n");
        } else if (sample.luaFrames) {
            Writef("  main thread Lua stack:\n%s", sample.lua);
        } else {
            Writef("  main thread Lua stack: empty\n");
        }

        if (i == 0) {
            Sleep(1000);
        }
    }

    if (threads) {
        Writef("  other threads:\n");
        DumpOtherThreads();
    }
}

DWORD WINAPI WatchThread(void*) {
    const uint32_t started = Esteria::LoadWatch::NowMs();
    uint32_t lastProgress = Esteria::LoadWatch::progress.load();
    uint32_t progressAt = started;
    uint32_t nextReport = s_stallSeconds * 1000;
    int episodeReports = 0;
    int reports = 0;
    int threadDumps = 0;
    bool abortRequested = false;
    uint64_t cpuAtReport = ThreadCpu(s_mainThread);
    uint32_t cpuReportAt = started;
    uint64_t cpuAtCheck = cpuAtReport;
    uint32_t cpuCheckAt = started;

    while (true) {
        Sleep(1000);
        const uint32_t now = Esteria::LoadWatch::NowMs();
        const uint32_t progress = Esteria::LoadWatch::progress.load();
        const uint64_t cpu = ThreadCpu(s_mainThread);

        if (progress != lastProgress) {
            if (episodeReports) {
                Writef("STALL over after %.1f s: the main thread moves again\n", (now - progressAt) / 1000.0);
            }

            lastProgress = progress;
            progressAt = now;
            nextReport = s_stallSeconds * 1000;
            episodeReports = 0;
            abortRequested = false;
            cpuAtReport = cpu;
            cpuReportAt = now;
            cpuAtCheck = cpu;
            cpuCheckAt = now;
            continue;
        }

        const uint32_t stalled = now - progressAt;

        // A Lua script that keeps the main thread busy this long is stopped (the hook raises the error).
        if (s_abortSeconds && !abortRequested && stalled >= s_abortSeconds * 1000 && cpu != UINT64_MAX && cpuAtCheck != UINT64_MAX) {
            const uint32_t wall = now - cpuCheckAt;
            const bool busy = wall && (cpu - cpuAtCheck) / 100 / wall >= 50;

            if (busy) {
                Sample sample;
                s_hookStall.store(stalled / 1000);

                if (SampleMain(sample, 2) && sample.luaFrames) {
                    abortRequested = true;
                    Writef("STALL: the main thread has been busy for %.1f s without progress; its Lua script will be stopped at its next line\n",
                           stalled / 1000.0);
                }
            }
        }

        cpuAtCheck = cpu;
        cpuCheckAt = now;

        if (stalled < nextReport || reports >= kMaxReports) {
            continue;
        }

        reports++;
        episodeReports++;
        const bool threads = episodeReports == 1 && threadDumps < kMaxThreadDumps;
        threadDumps += threads;
        Report(reports, stalled, now - started, cpu == UINT64_MAX || cpuAtReport == UINT64_MAX ? UINT64_MAX : cpu - cpuAtReport,
               now - cpuReportAt, threads);
        cpuAtReport = ThreadCpu(s_mainThread);
        cpuReportAt = Esteria::LoadWatch::NowMs();
        nextReport = stalled + (stalled < 120000 + s_stallSeconds * 1000 ? 30000 : 300000);
    }
}

void LogsPath(const char* file, char* out, size_t size) {
    char directory[MAX_PATH];
    GetModuleFileNameA(nullptr, directory, sizeof(directory));
    char* slash = std::strrchr(directory, '\\');

    if (slash) {
        slash[1] = '\0';
    }

    _snprintf_s(out, size, _TRUNCATE, "%sLogs\\%s", directory, file);
}

struct StallWatchInit {
    StallWatchInit() {
        if (Esteria::LoadWatch::TraceEnabled()) {
            char path[MAX_PATH];
            LogsPath("UILoad.log", path, sizeof(path));
            DeleteFileA(path);
            Esteria::LoadWatch::traceWriter = TraceLine;
        }

        s_stallSeconds = EnvSeconds("WOWCLIENT_STALL_WATCH", 5, 600);

        if (!s_stallSeconds) {
            return;
        }

        s_abortSeconds = EnvSeconds("WOWCLIENT_STALL_ABORT", s_stallSeconds, 3600);
        InitializeCriticalSection(&s_writeLock);
        FindExeCode();
        s_mainThreadId = GetCurrentThreadId();
        s_mainStackBase = reinterpret_cast<ULONG_PTR>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);

        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_mainThread,
                             THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0)) {
            return;
        }

        char path[MAX_PATH];
        LogsPath("WowClient_stall.log", path, sizeof(path));
        s_log = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
        Writef("stall watch: reports after %u s without progress on the main thread%s; WowClient64.exe at 0x%llX\n",
               s_stallSeconds, s_abortSeconds ? "" : ", Lua scripts are not stopped",
               static_cast<unsigned long long>(s_exeBase));

        if (s_abortSeconds) {
            Writef("stall watch: a Lua script busy for %u s without progress is stopped\n", s_abortSeconds);
        }

        DWORD id = 0;
        const HANDLE thread = CreateThread(nullptr, 256 << 10, WatchThread, nullptr, 0, &id);

        if (thread) {
            g_stallWatchProbeThread.store(id);
            CloseHandle(thread);
        }
    }
} s_stallWatchInit;

}
