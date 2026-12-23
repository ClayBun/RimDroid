/*
 * diag_log.h — Public API for RimDroid's unified native diagnostic logger.
 *
 * Implemented once in libdiaglog.so (diag_log.c) and shared by every RimDroid
 * native library in a process, so all modules use one async queue, one
 * rotation state and one writer thread per process.
 *
 * Canonical line shared with Java (DiagLog.java) and .NET (StartupHook.cs):
 *   YYYY-MM-DDTHH:MM:SS.SSSZ | LVL | sid=<SESSION_ID> | MODULE | pid=P tid=T | MESSAGE
 *
 * Configured through environment variables set by Java (DiagLog.applyEnv):
 *   RIMDROID_DIAG_LOG       path to <filesDir>/diagnostics/rimdroid_diag.log
 *   RIMDROID_DIAG_CRASH_LOG path to <filesDir>/diagnostics/native_crash.log
 *   RIMDROID_DIAG_SESSION   shared session identifier
 *   RIMDROID_DIAG_VERBOSE   "1" enables D/V lines; default "0" (normal mode)
 *
 * Logging never aborts on I/O failure and allocates no heap memory on the
 * caller's thread. Formatting uses stack buffers; writing is handed to a
 * low-priority background thread through a bounded lock-free queue. If the
 * queue is full, lines are dropped (counted in the next warning) rather than
 * blocking a render/game thread.
 */
#ifndef RIMDROID_DIAG_LOG_H
#define RIMDROID_DIAG_LOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Re-read diagnostic environment variables (call after the launcher sets them). */
void rd_diag_reload_config(void);

/* True when verbose mode (D/V records) is enabled. */
int rd_diag_is_verbose(void);

/* Async log one line; fmt follows printf rules. Never throws or aborts. */
void rd_diag_log(char level, const char* module, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

/*
 * Async-signal-safe native crash record. Writes a canonical F record to both
 * the active diagnostic log and native_crash.log. `module` must be a stable
 * string (literal); pass 0 for unknown registers.
 */
void rd_diag_record_crash(const char* module, int sig, int code,
                          uint64_t addr, uint64_t pc, uint64_t lr, uint64_t sp);

/*
 * Install the signal-safe crash handler for SIGABRT/SIGBUS/SIGFPE/SIGILL.
 * Pass include_segv=0 in runtimes that use SIGSEGV for normal control flow
 * (CoreCLR, box64/Unity/Mono).
 */
void rd_diag_install_crash_handler(const char* module, int include_segv);

#ifdef __cplusplus
}
#endif

#endif /* RIMDROID_DIAG_LOG_H */
