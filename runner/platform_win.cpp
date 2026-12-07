// Windows-only pieces of the runner, kept out of the other files so <windows.h> (and its macros) stays here.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <csignal>
#include <cstdint>

namespace platform {
// cb(kind, hostAddr): kind is a short description; hostAddr is the faulting data address for access violations, else the code address.
static void (*g_cb)(const char*, uintptr_t) = nullptr;
static LONG WINAPI on_exception(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* r = ep->ExceptionRecord; const char* kind = "exception"; uintptr_t a = (uintptr_t)r->ExceptionAddress;
    switch (r->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION: kind = "access violation"; if (r->NumberParameters >= 2) a = (uintptr_t)r->ExceptionInformation[1]; break;
    case EXCEPTION_ILLEGAL_INSTRUCTION: kind = "illegal instruction (a trap in lifted code: unreachable path or unsupported function)"; break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO: kind = "integer divide by zero"; break;
    case EXCEPTION_STACK_OVERFLOW: kind = "stack overflow"; break;
    default: break;
    }
    if (g_cb) g_cb(kind, a);
    return EXCEPTION_EXECUTE_HANDLER;
}
static void on_signal(int sig) { if (g_cb) g_cb(sig == SIGABRT ? "abort" : sig == SIGFPE ? "floating-point signal" : "signal", 0); }
void install_fault_handlers(void (*cb)(const char*, uintptr_t)) {
    g_cb = cb;
    SetUnhandledExceptionFilter(on_exception);
    std::signal(SIGABRT, on_signal); std::signal(SIGFPE, on_signal); std::signal(SIGILL, on_signal); std::signal(SIGSEGV, on_signal);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);   // report on stderr instead of a "has stopped working" dialog
}
}
#endif
