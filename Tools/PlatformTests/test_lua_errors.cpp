// Lua errors must come back to their protected call. The reconstructed Lua raises them with setjmp/longjmp
// (luaconf.h), which the MSVC x64/ARM64 runtime turns into an unwinding longjmp: RtlUnwindEx from the error up to
// the setjmp frame. On the Thor, under the device's Wine, the Esteria client's first Lua error (a syntax error in an
// add-on) never came back: its main thread spent minutes at full CPU in ntdll under luaX_lexerror. This raises Lua
// errors the way the client does (the client's Lua sources compiled as C++, on the thread and on a fiber like the
// client's main fiber) and fails when one does not return within 20 s.
#include <windows.h>
#include <dbghelp.h>
#include <atomic>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "Engine/Source/Base/ConvertUTF.h"
#include "Engine/Source/Os/System.h"
#include "Engine/Source/Os/TimeManager.h"
#include "Engine/Source/lua-5.1/src/lauxlib.h"
#include "Engine/Source/lua-5.1/src/lua.h"
#include "Engine/Source/lua-5.1/src/lualib.h"

// What the engine provides to Lua in the client.
uint64_t OsGetAsyncTimeClocks() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return static_cast<uint64_t>(value.QuadPart);
}

int64_t OsGetAsyncClocksPerSecond() {
    LARGE_INTEGER value;
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
}

void OsValidateFunctionPointer(const void*) {
}

uint32_t sgetu8(const uint8_t* text, int32_t* chars) {
    *chars = 1;
    return *text;
}

char* sputu8(uint32_t c, char* text) {
    *text++ = static_cast<char>(c);
    return text;
}

namespace {

// Stack walks with the functions the unwinder uses (RtlLookupFunctionEntry, RtlVirtualUnwind), from every Lua
// allocation while a syntax error case parses: the last walk before an error has the frames its longjmp unwinds.
// A frame the walk cannot get past (no progress, or the stack pointer going down) is the one an unwind fails on:
// native Windows raises STATUS_BAD_FUNCTION_TABLE there, the device's Wine loops on it.
#if defined(_M_ARM64)
DWORD64 ContextPc(const CONTEXT& context) { return context.Pc; }
DWORD64 ContextSp(const CONTEXT& context) { return context.Sp; }
constexpr DWORD64 kCallSize = 4;
#else
DWORD64 ContextPc(const CONTEXT& context) { return context.Rip; }
DWORD64 ContextSp(const CONTEXT& context) { return context.Rsp; }
constexpr DWORD64 kCallSize = 1;
#endif

struct WalkFrame {
    DWORD64 pc;
    DWORD64 sp;
    DWORD64 imageBase;
    DWORD begin;
    DWORD unwind;
    bool entry;
};

constexpr int kMaxFrames = 160;
WalkFrame s_walk[kMaxFrames];
int s_walkCount = 0;
int s_walkProblemFrame = -1;
const char* s_walkProblem = nullptr;
int s_walks = 0;
bool s_walkArmed = false;
bool s_anomalyReported = false;
bool s_symbols = false;

void Describe(DWORD64 address, char* text, size_t size) {
    if (!s_symbols) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        s_symbols = SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
    }

    if (!text) {
        return;
    }

    alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256] = {};
    SYMBOL_INFO* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
    symbol->MaxNameLen = 255;
    DWORD64 displacement = 0;
    IMAGEHLP_LINE64 line = {};
    line.SizeOfStruct = sizeof(line);
    DWORD column = 0;

    if (s_symbols && SymFromAddr(GetCurrentProcess(), address, &displacement, symbol)) {
        if (SymGetLineFromAddr64(GetCurrentProcess(), address, &column, &line)) {
            const char* file = std::strrchr(line.FileName, '\\');
            std::snprintf(text, size, "%s+0x%llX (%s:%lu)", symbol->Name, displacement, file ? file + 1 : line.FileName,
                          line.LineNumber);
        } else {
            std::snprintf(text, size, "%s+0x%llX", symbol->Name, displacement);
        }
    } else {
        std::snprintf(text, size, "?");
    }
}

// Decodes one .pdata entry's unwind data (ARM64) and returns the function (fragment) length in bytes.
DWORD DumpUnwind(DWORD64 imageBase, DWORD begin, DWORD unwind) {
    const BYTE* base = reinterpret_cast<const BYTE*>(imageBase);
    DWORD length = 0;
#if defined(_M_ARM64)
    const DWORD flag = unwind & 3;

    if (flag) {
        length = ((unwind >> 2) & 0x7FF) * 4;
        std::printf("  .pdata %08lX packed 0x%08lX: flag %lu, length %lu bytes, RegF %lu, RegI %lu, H %lu, CR %lu, "
                    "frame %lu bytes\n", begin, unwind, flag, length, (unwind >> 13) & 7, (unwind >> 16) & 0xF,
                    (unwind >> 20) & 1, (unwind >> 21) & 3, ((unwind >> 23) & 0x1FF) * 16);
    } else {
        const DWORD* xdata = reinterpret_cast<const DWORD*>(base + unwind);
        length = (xdata[0] & 0x3FFFF) * 4;
        const bool extended = ((xdata[0] >> 22) & 0x1F) == 0 && ((xdata[0] >> 27) & 0x1F) == 0;
        const DWORD epilogs = extended ? (xdata[1] & 0xFFFF) : ((xdata[0] >> 22) & 0x1F);
        const DWORD codeWords = extended ? ((xdata[1] >> 16) & 0xFF) : ((xdata[0] >> 27) & 0x1F);
        const bool single = (xdata[0] >> 21) & 1;
        const bool handler = (xdata[0] >> 20) & 1;
        const DWORD words = 1 + (extended ? 1 : 0) + (single ? 0 : epilogs) + codeWords + (handler ? 2 : 0);
        std::printf("  .pdata %08lX xdata %08lX: length %lu bytes, %s %lu, %lu code words, handler %d:", begin, unwind,
                    length, single ? "E, epilog code index" : "epilog scopes", epilogs, codeWords, handler ? 1 : 0);

        for (DWORD i = 0; i < words && i < 96; i++) {
            std::printf(" %08lX", xdata[i]);
        }

        std::printf("\n");
    }
#else
    (void)base;
    (void)unwind;
    (void)begin;
#endif
    return length;
}

void DumpCode(DWORD64 imageBase, DWORD begin, DWORD length) {
    const DWORD* code = reinterpret_cast<const DWORD*>(imageBase + begin);

    for (DWORD i = 0; i < length / 4 && i < 768; i++) {
        if (i % 8 == 0) {
            std::printf("%s  code %08lX:", i ? "\n" : "", begin + i * 4);
        }

        std::printf(" %08lX", code[i]);
    }

    if (length) {
        std::printf("\n");
    }
}

// Every .pdata entry (function or fragment) that starts in [first, last].
void DumpPdata(DWORD64 imageBase, DWORD first, DWORD last) {
    const BYTE* base = reinterpret_cast<const BYTE*>(imageBase);
    const IMAGE_NT_HEADERS* nt =
        reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const RUNTIME_FUNCTION* entries = reinterpret_cast<const RUNTIME_FUNCTION*>(base + directory.VirtualAddress);

    for (DWORD i = 0; i < directory.Size / sizeof(RUNTIME_FUNCTION); i++) {
        if (entries[i].BeginAddress >= first && entries[i].BeginAddress <= last) {
            DumpUnwind(imageBase, entries[i].BeginAddress, entries[i].UnwindData);
        }
    }
}

void DumpFunction(const WalkFrame& frame) {
    const DWORD length = DumpUnwind(frame.imageBase, frame.begin, frame.unwind);
    // RVAs: the in-memory header's ImageBase is where the image loaded, not its preferred base.
    char module[MAX_PATH] = {};
    GetModuleFileNameA(reinterpret_cast<HMODULE>(frame.imageBase), module, sizeof(module));
    const char* name = std::strrchr(module, '\\');
    std::printf("CULPRIT_RVA: 0x%lX 0x%lX in %s\n", frame.begin, frame.begin + (length ? length : 4) - 1,
                name ? name + 1 : module);
    DumpCode(frame.imageBase, frame.begin, length);
}

void PrintWalk(const char* why) {
    std::printf("stack walk (%s; walk %d): %d frame(s)%s%s\n", why, s_walks, s_walkCount, s_walkProblem ? ", " : "",
                s_walkProblem ? s_walkProblem : "");

    for (int i = 0; i < s_walkCount; i++) {
        const WalkFrame& frame = s_walk[i];
        char name[400];
        Describe(frame.pc - (i ? kCallSize : 0), name, sizeof(name));
        char module[MAX_PATH] = {};

        if (frame.imageBase) {
            GetModuleFileNameA(reinterpret_cast<HMODULE>(frame.imageBase), module, sizeof(module));
        }

        const char* file = std::strrchr(module, '\\');
        std::printf("  %s#%d %s+0x%llX sp 0x%llX fn 0x%lX unwind 0x%08lX%s %s\n", i == s_walkProblemFrame ? "*" : " ",
                    i, file ? file + 1 : module, frame.imageBase ? frame.pc - frame.imageBase : frame.pc, frame.sp,
                    frame.begin, frame.unwind, frame.entry ? "" : " (no entry)", name);
    }

    if (s_walkProblemFrame >= 0) {
        DumpFunction(s_walk[s_walkProblemFrame]);
    }

    std::fflush(stdout);
}

// Walks from a context: the first frame's pc is where it stopped, every later one a return address.
void WalkFrom(CONTEXT context, ULONG_PTR low, ULONG_PTR high) {
    s_walkCount = 0;
    s_walkProblem = nullptr;
    s_walkProblemFrame = -1;

    for (int i = 0; i < kMaxFrames; i++) {
        const DWORD64 pc = ContextPc(context);
        const DWORD64 sp = ContextSp(context);

        if (!pc) {
            break;
        }

        DWORD64 imageBase = 0;
#if defined(_M_ARM64)
        // As Windows and Wine (virtual_unwind) do: a frame unwound to a call is looked up and unwound at the call
        // instruction, so an epilog description that covers the call applies to it.
        const DWORD64 controlPc = (i || (context.ContextFlags & CONTEXT_UNWOUND_TO_CALL)) ? pc - kCallSize : pc;
        PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(controlPc, &imageBase, nullptr);
#else
        const DWORD64 controlPc = pc;
        PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(i ? pc - kCallSize : pc, &imageBase, nullptr);
#endif
        s_walk[s_walkCount++] = { pc, sp, imageBase, entry ? entry->BeginAddress : 0, entry ? entry->UnwindData : 0,
                                  entry != nullptr };

        if (entry) {
            PVOID handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, controlPc, entry, &context, &handlerData, &establisher,
                             nullptr);
        } else {
#if defined(_M_ARM64)
            context.Pc = context.Lr;
#else
            context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
            context.Rsp += 8;
#endif
        }

        const DWORD64 nextSp = ContextSp(context);

        if (ContextPc(context) == pc && nextSp == sp) {
            s_walkProblem = "no progress";
        } else if (nextSp < sp) {
            s_walkProblem = "stack pointer moved down";
        } else if (nextSp >= high || nextSp < low) {
            break;
        }

        if (s_walkProblem) {
            s_walkProblemFrame = s_walkCount - 1;
            break;
        }
    }

    s_walks++;
}

__declspec(noinline) void Walk() {
    CONTEXT context = {};
    RtlCaptureContext(&context);
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    WalkFrom(context, low, high);

    if (s_walkProblem && !s_anomalyReported) {
        s_anomalyReported = true;
        PrintWalk("anomaly");
    }
}

void* WalkingAlloc(void*, void* block, size_t, size_t size) {
    if (s_walkArmed) {
        Walk();
    }

    if (size == 0) {
        std::free(block);
        return nullptr;
    }

    return std::realloc(block, size);
}

// Where a failure ends: an exception (first chance and unhandled), a Lua panic, or exit().
LONG CALLBACK FirstChance(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    std::printf("exception 0x%08lX flags 0x%lX at %p (%lu parameters)\n", record->ExceptionCode, record->ExceptionFlags,
                record->ExceptionAddress, record->NumberParameters);
    std::fflush(stdout);

    // STATUS_BAD_FUNCTION_TABLE, STATUS_BAD_STACK, STATUS_INVALID_UNWIND_TARGET: raised inside RtlUnwindEx, whose
    // context still has the whole stack the unwind works on (from longjmp up), untouched.
    if (record->ExceptionCode == 0xC00000FF || record->ExceptionCode == 0xC0000028 ||
        record->ExceptionCode == 0xC0000029) {
        PrintWalk("the last walk before the unwind failed");
        ULONG_PTR low = 0;
        ULONG_PTR high = 0;
        GetCurrentThreadStackLimits(&low, &high);
        WalkFrom(*info->ContextRecord, low, high);
        PrintWalk("from where the unwind failed");
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI Unhandled(EXCEPTION_POINTERS* info) {
    std::printf("UNHANDLED exception 0x%08lX at %p\n", info->ExceptionRecord->ExceptionCode,
                info->ExceptionRecord->ExceptionAddress);
    std::fflush(stdout);
    ExitProcess(4);
}

int Panic(lua_State* L) {
    std::printf("PANIC: unprotected Lua error (%s)\n", lua_tostring(L, -1) ? lua_tostring(L, -1) : "?");
    std::fflush(stdout);
    return 0;
}

void AtExit() {
    std::printf("exit() called\n");
    std::fflush(stdout);
}

std::atomic<const char*> s_current{nullptr};
std::atomic<DWORD> s_since{0};
std::atomic<ULONG_PTR> s_stackLow{0};
std::atomic<ULONG_PTR> s_stackHigh{0};
HANDLE s_mainThread = nullptr;
int s_failures = 0;

// The hung thread's own stack, where it is now: under the device's Wine that is inside RtlUnwindEx.
void WalkHungThread() {
    if (!s_mainThread || SuspendThread(s_mainThread) == static_cast<DWORD>(-1)) {
        std::printf("could not suspend the hung thread (%lu)\n", GetLastError());
        return;
    }

    CONTEXT context = {};
    context.ContextFlags = CONTEXT_FULL;

    if (GetThreadContext(s_mainThread, &context)) {
        WalkFrom(context, s_stackLow.load(), s_stackHigh.load());
        PrintWalk("the hung thread now");
    } else {
        std::printf("could not read the hung thread's context (%lu)\n", GetLastError());
    }
}

DWORD WINAPI Watchdog(void*) {
    while (true) {
        Sleep(250);
        const char* current = s_current.load();

        if (current && GetTickCount() - s_since.load() > 20000) {
            std::printf("HANG: %s did not return within 20 s\n", current);
            std::fflush(stdout);
            PrintWalk("the last walk before the hang");
            WalkHungThread();
            ExitProcess(3);
        }
    }
}

void Begin(const char* name) {
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    s_stackLow.store(low);
    s_stackHigh.store(high);
    s_since.store(GetTickCount());
    s_current.store(name);
    std::printf("begin: %s\n", name);
    std::fflush(stdout);
}

void End(bool ok, const char* name, const char* detail) {
    s_current.store(nullptr);
    std::printf("%s: %s%s%s\n", ok ? "ok" : "FAIL", name, detail ? " -> " : "", detail ? detail : "");
    std::fflush(stdout);

    if (!ok) {
        s_failures++;
    }
}

// setjmp/longjmp through a few frames, without Lua.
jmp_buf s_jump;

__declspec(noinline) void Deep(int depth) {
    volatile char pad[64];
    pad[0] = static_cast<char>(depth);

    if (depth == 0) {
        longjmp(s_jump, 7);
    }

    Deep(depth - 1);
    pad[1] = pad[0];
}

char s_plainName[128];

__declspec(noinline) void PlainLongjmp(const char* where) {
    std::snprintf(s_plainName, sizeof(s_plainName), "plain longjmp through 16 frames (%s)", where);
    Begin(s_plainName);

    if (setjmp(s_jump) == 0) {
        Deep(16);
        End(false, s_plainName, "Deep returned");
        return;
    }

    End(true, s_plainName, nullptr);
}

struct Case {
    const char* name;
    const char* chunk;
    bool syntax;
};

const Case kCases[] = {
    { "syntax error: method call without arguments", "local t = { a = { f:g } }", true },
    { "syntax error: function arguments in nested functions",
      "x = function() return function() return { y = function() f( end } end end", true },
    // Deeper, like an add-on file: statements in nested function bodies, a method call without arguments.
    { "syntax error: deep in an add-on style file",
      "local addon = {}\n"
      "function addon:Init()\n"
      "  local frames = { main = { title = 'x', buttons = { { text = 'a', onClick = function(self)\n"
      "    if self then\n"
      "      for i = 1, 3 do\n"
      "        local value = (i * 2) + self.offset:Get\n"
      "      end\n"
      "    end\n"
      "  end } } } }\n"
      "  return frames\n"
      "end\n", true },
    { "runtime error: error() under pcall", "error('boom')", false },
    { "runtime error: indexing nil under pcall", "local t = nil; return t.x", false },
};

char s_luaNames[8][160];

__declspec(noinline) void LuaErrors(const char* where) {
    lua_State* L = lua_newstate(WalkingAlloc, nullptr, 0);
    lua_atpanic(L, Panic);
    luaL_openlibs(L);
    int index = 0;

    for (const Case& test : kCases) {
        char* name = s_luaNames[index++];
        std::snprintf(name, sizeof(s_luaNames[0]), "%s (%s)", test.name, where);
        Begin(name);
        s_walkArmed = test.syntax;
        s_anomalyReported = false;
        int status = luaL_loadstring(L, test.chunk);
        s_walkArmed = false;

        if (!test.syntax && status == 0) {
            status = lua_pcall(L, 0, 0, 0);
        }

        const char* message = lua_tostring(L, -1);
        End(test.syntax ? status == LUA_ERRSYNTAX : status == LUA_ERRRUN, name, message);
        lua_settop(L, 0);
    }

    lua_close(L);
}

LPVOID s_threadFiber = nullptr;

VOID CALLBACK ClientStyleFiber(LPVOID) {
    PlainLongjmp("client-style fiber");
    LuaErrors("client-style fiber");
    SwitchToFiber(s_threadFiber);
}

}

// The functions on a Lua syntax error's path, for the disassembly next to the run.
void DescribeErrorPath() {
    static const char* const kNames[] = { "luaD_throw", "luaX_lexerror", "luaX_syntaxerror", "prefixexp", "funcargs",
                                          "primaryexp", "statement", "luaD_rawrunprotected", "longjmp" };
    Describe(reinterpret_cast<DWORD64>(&DescribeErrorPath), nullptr, 0);

    for (const char* name : kNames) {
        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256] = {};
        SYMBOL_INFO* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;

        if (!s_symbols || !SymFromName(GetCurrentProcess(), name, symbol)) {
            std::printf("FUNCTION %s: no symbol\n", name);
            continue;
        }

        // Only an address inside a loaded module (without a PDB, a name can resolve to something else).
        HMODULE loaded = nullptr;

        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCSTR>(symbol->Address), &loaded) || !loaded) {
            std::printf("FUNCTION %s: not in a loaded module\n", name);
            continue;
        }

        const DWORD64 base = reinterpret_cast<DWORD64>(loaded);
        const DWORD begin = static_cast<DWORD>(symbol->Address - base);
        const DWORD last = begin + (symbol->Size ? symbol->Size : 4) - 1;
        char module[MAX_PATH] = {};
        GetModuleFileNameA(loaded, module, sizeof(module));
        const char* file = std::strrchr(module, '\\');
        std::printf("FUNCTION_RVA: 0x%lX 0x%lX %s in %s\n", begin, last, name, file ? file + 1 : module);
        DumpPdata(base, begin, last);
    }

    std::fflush(stdout);
}

int main() {
    AddVectoredExceptionHandler(1, FirstChance);
    SetUnhandledExceptionFilter(Unhandled);
    std::atexit(AtExit);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_mainThread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    DescribeErrorPath();
    const HANDLE watchdog = CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr);

    if (watchdog) {
        CloseHandle(watchdog);
    }

    PlainLongjmp("thread");
    LuaErrors("thread");

    // The client runs its main loop on a fiber (WoW/Source/Win64/WinMain.cpp): ConvertThreadToFiber, then
    // CreateFiberEx with an 8 MB stack and SwitchToFiber.
    s_threadFiber = ConvertThreadToFiber(nullptr);
    const LPVOID fiber = s_threadFiber ? CreateFiberEx(0, 0x800000, 0, ClientStyleFiber, nullptr) : nullptr;

    if (!fiber) {
        std::printf("FAIL: no fiber (%lu)\n", GetLastError());
        return 1;
    }

    SwitchToFiber(fiber);
    DeleteFiber(fiber);
    std::printf("%d failure(s)\n", s_failures);
    return s_failures ? 1 : 0;
}
