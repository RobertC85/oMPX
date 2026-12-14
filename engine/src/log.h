// Minimal thread-safe logger: timestamped lines to a file (and stderr in foreground mode).
// SIGHUP -> reopen() so logrotate can move the file away.
// Thread: any. One mutex guards the file; the format step (vsnprintf, 1024-byte cap) is outside it. Not real-time
// safe: it takes the lock and does a write + fflush, so the audio thread may log only the documented rare events
// (xruns, first composite overs, a failover switch). LOGD/I/W/E are the macros to use.
#pragma once
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <sys/time.h>

enum class Lvl { Debug = 0, Info, Warn, Error };

class Log {
public:
    static Log &get() { static Log l; return l; }
    void setup(const std::string &path, bool toStderr, Lvl min) {
        std::lock_guard<std::mutex> g(m_); path_ = path; stderr_ = toStderr; min_ = min; openLocked();
    }
    void reopen() { std::lock_guard<std::mutex> g(m_); if (f_) fclose(f_); f_ = nullptr; openLocked(); }
    void write(Lvl l, const char *fmt, ...) __attribute__((format(printf, 3, 4))) {
        if (l < min_) return;
        char msg[1024]; va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
        timeval tv; gettimeofday(&tv, nullptr); tm t; localtime_r(&tv.tv_sec, &t);
        char ts[40]; strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &t);
        static const char *names[] = {"DEBUG", "INFO ", "WARN ", "ERROR"};
        std::lock_guard<std::mutex> g(m_);
        if (f_) { fprintf(f_, "%s.%03ld %s %s\n", ts, (long)tv.tv_usec / 1000, names[(int)l], msg); fflush(f_); }
        if (stderr_ || !f_) fprintf(stderr, "%s.%03ld %s %s\n", ts, (long)tv.tv_usec / 1000, names[(int)l], msg);
    }
private:
    void openLocked() {
        if (!path_.empty() && !(f_ = fopen(path_.c_str(), "a")))
            fprintf(stderr, "ompxd: cannot open log file %s, logging to stderr\n", path_.c_str());
    }
    std::mutex m_; FILE *f_ = nullptr; std::string path_; bool stderr_ = true; Lvl min_ = Lvl::Info;
};

#define LOGD(...) Log::get().write(Lvl::Debug, __VA_ARGS__)
#define LOGI(...) Log::get().write(Lvl::Info, __VA_ARGS__)
#define LOGW(...) Log::get().write(Lvl::Warn, __VA_ARGS__)
#define LOGE(...) Log::get().write(Lvl::Error, __VA_ARGS__)
