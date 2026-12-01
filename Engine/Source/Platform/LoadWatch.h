#ifndef ESTERIA_PLATFORM_LOAD_WATCH_H
#define ESTERIA_PLATFORM_LOAD_WATCH_H

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

// Not in the original. What the main thread is busy with, for the stall watch (Tools/WowClient/stall_watch.cpp,
// WOWCLIENT_STALL_WATCH) and the interface load trace (WOWCLIENT_UI_TRACE=1, Logs/UILoad.log). Both are off
// unless the environment asks for them. Header-only, like LocalOffline.h: the engine sources mark what they do,
// the client tool that reports it links the rest.
namespace Esteria::LoadWatch {

inline uint32_t NowMs() {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Any sign of life on the main thread: a painted frame, an interface file or add-on, a finished read.
inline std::atomic<uint32_t> progress{0};
inline void Tick() { progress.fetch_add(1, std::memory_order_relaxed); }

// A label another thread may read at any time: a torn read garbles the text, it never overruns it.
struct Label {
    char text[200] = {};
    std::atomic<uint32_t> since{0};
    std::atomic<uint32_t> active{0};

    void Set(const char* value) {
        size_t i = 0;

        for (; value && value[i] && i < sizeof(text) - 1; i++) {
            text[i] = value[i];
        }

        text[i] = '\0';
        since.store(NowMs(), std::memory_order_relaxed);
        active.store(1, std::memory_order_release);
    }

    void Clear() { active.store(0, std::memory_order_release); }
};

inline Label addOn;       // the add-on the interface is loading
inline Label uiFile;      // the interface file (.xml or .lua) it is loading
inline Label uiStage;     // the step of the interface load (FrameXML, add-ons, saved variables, ...)
inline Label waitRead;    // the read the main thread waits for (AsyncFileReadWait)
inline Label reading[3];  // what each async read thread is reading

inline bool TraceEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("WOWCLIENT_UI_TRACE");
        return value && value[0] == '1';
    }();
    return enabled;
}

// Set by the client tool when it can write Logs/UILoad.log; without it the trace is silent.
inline void (*traceWriter)(const char* line) = nullptr;

inline void Trace(const char* format, ...) {
    if (!traceWriter || !TraceEnabled()) {
        return;
    }

    char line[640];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    traceWriter(line);
}

// One interface file or add-on while it loads: labelled for the stall watch, traced when it begins and,
// when it took a while, when it ends. Nested files (Include) restore the outer label when they finish.
class Scope {
    public:
    Scope(Label& label, const char* kind, const char* name) : m_label(label), m_kind(kind) {
        m_hadOuter = label.active.load(std::memory_order_acquire) != 0;

        if (m_hadOuter) {
            for (size_t i = 0; i < sizeof(m_outer); i++) {
                m_outer[i] = label.text[i];
            }

            m_outerSince = label.since.load(std::memory_order_relaxed);
        }

        label.Set(name);
        m_start = label.since.load(std::memory_order_relaxed);
        Tick();
        Trace("%s %s", kind, label.text);
    }

    ~Scope() {
        const uint32_t elapsed = NowMs() - m_start;

        if (elapsed >= 250) {
            Trace("%s %s took %u ms", m_kind, m_label.text, elapsed);
        }

        Tick();

        if (m_hadOuter) {
            m_outer[sizeof(m_outer) - 1] = '\0';
            m_label.Set(m_outer);
            m_label.since.store(m_outerSince, std::memory_order_relaxed);
        } else {
            m_label.Clear();
        }
    }

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    private:
    Label& m_label;
    const char* m_kind;
    char m_outer[sizeof(Label::text)] = {};
    uint32_t m_outerSince = 0;
    uint32_t m_start = 0;
    bool m_hadOuter = false;
};

}

#endif
