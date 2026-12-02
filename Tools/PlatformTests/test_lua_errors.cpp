// Lua errors must come back to their protected call. The reconstructed Lua raises them with setjmp/longjmp
// (luaconf.h), which the MSVC x64/ARM64 runtime turns into an unwinding longjmp: RtlUnwindEx from the error up to
// the setjmp frame. On the Thor, under the device's Wine, the Esteria client's first Lua error (a syntax error in an
// add-on) never came back: its main thread spent minutes at full CPU in ntdll under luaX_lexerror. This raises Lua
// errors the way the client does (the client's Lua sources compiled as C++, on the thread and on a fiber like the
// client's main fiber) and fails when one does not return within 20 s.
#include <windows.h>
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

// Where a failure ends: an exception (first chance and unhandled), a Lua panic, or exit().
LONG CALLBACK FirstChance(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    std::printf("exception 0x%08lX flags 0x%lX at %p (%lu parameters)\n", record->ExceptionCode, record->ExceptionFlags,
                record->ExceptionAddress, record->NumberParameters);
    std::fflush(stdout);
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
int s_failures = 0;

DWORD WINAPI Watchdog(void*) {
    while (true) {
        Sleep(250);
        const char* current = s_current.load();

        if (current && GetTickCount() - s_since.load() > 20000) {
            std::printf("HANG: %s did not return within 20 s\n", current);
            std::fflush(stdout);
            ExitProcess(3);
        }
    }
}

void Begin(const char* name) {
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
    lua_State* L = luaL_newstate();
    lua_atpanic(L, Panic);
    luaL_openlibs(L);
    int index = 0;

    for (const Case& test : kCases) {
        char* name = s_luaNames[index++];
        std::snprintf(name, sizeof(s_luaNames[0]), "%s (%s)", test.name, where);
        Begin(name);
        int status = luaL_loadstring(L, test.chunk);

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

int main() {
    AddVectoredExceptionHandler(1, FirstChance);
    SetUnhandledExceptionFilter(Unhandled);
    std::atexit(AtExit);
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
