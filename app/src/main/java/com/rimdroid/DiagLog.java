package com.rimdroid;

import android.content.Context;
import android.os.Process;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.TimeZone;
import java.util.UUID;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Unified diagnostic logger for RimDroid (Java side).
 *
 * <p>Writes canonical lines shared with native C/C++ ({@code diag_log.h}) and .NET
 * ({@code StartupHook.cs}):
 * <pre>YYYY-MM-DDTHH:MM:SS.SSSZ | LVL | sid=&lt;SESSION_ID&gt; | MODULE | pid=P tid=T | MESSAGE</pre>
 *
 * <p>Stored inside the app's internal directory ({@code getFilesDir()/diagnostics/}):
 * <ul>
 *   <li>{@code rimdroid_diag.log} (active) + {@code rimdroid_diag.1.log}..{@code .4.log}</li>
 *   <li>{@code native_crash.log} (written by the async-signal-safe native handler)</li>
 * </ul>
 * Rotation keeps at most {@value #MAX_FILES} files of {@value #MAX_FILE_BYTES} bytes each (~20 MB).
 *
 * <p>Normal writes are queued on a bounded non-blocking queue and flushed by a low-priority daemon
 * thread, so callers (including UI/input/render paths) never block on disk I/O or spin. Fatal
 * crash writes bypass the queue and flush synchronously. Every failure is swallowed so logging can
 * never crash the app or game.
 */
public final class DiagLog {
    public static final String DIR_NAME = "diagnostics";
    public static final String LOG_FILE = "rimdroid_diag.log";
    public static final String NATIVE_CRASH_FILE = "native_crash.log";

    public static final long MAX_FILE_BYTES = 4L * 1024 * 1024;   // 4 MB per file
    public static final int MAX_FILES = 5;                        // active + .1..4 (~20 MB total)

    public static final String ENV_LOG_PATH = "RIMDROID_DIAG_LOG";
    public static final String ENV_CRASH_PATH = "RIMDROID_DIAG_CRASH_LOG";
    public static final String ENV_SESSION_ID = "RIMDROID_DIAG_SESSION";
    public static final String ENV_VERBOSE = "RIMDROID_DIAG_VERBOSE";

    public static final char LVL_VERBOSE = 'V';
    public static final char LVL_DEBUG   = 'D';
    public static final char LVL_INFO    = 'I';
    public static final char LVL_WARN    = 'W';
    public static final char LVL_ERROR   = 'E';
    public static final char LVL_FATAL   = 'F';

    private static final int QUEUE_CAPACITY = 4096;
    private static final Object FILE_LOCK = new Object();
    private static final ArrayBlockingQueue<String> QUEUE = new ArrayBlockingQueue<>(QUEUE_CAPACITY);
    private static final AtomicInteger DROPPED = new AtomicInteger();

    private static volatile boolean initialized;
    private static volatile boolean verbose;
    private static volatile File diagDir;
    private static volatile File logFile;
    private static volatile String sessionId = newSessionId();

    private static final ThreadLocal<SimpleDateFormat> ISO_FMT = new ThreadLocal<SimpleDateFormat>() {
        @Override protected SimpleDateFormat initialValue() {
            SimpleDateFormat f = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS'Z'", Locale.US);
            f.setTimeZone(TimeZone.getTimeZone("UTC"));
            return f;
        }
    };

    /* Cross-writer rotation lock: rimdroid_diag.lock, held with flock() around
     * size-check + rotate + append, shared with the native writer (diag_log.c)
     * and the .NET hook (FileShare.None = flock on Unix). FileChannel locks
     * cannot be used here: on Android they are fcntl/POSIX locks, which are
     * per-process (the three writers share one process, so they would not
     * exclude each other) and do not interact with flock at all. The flock
     * therefore goes through JNI into libdiaglog. FILE_LOCK above still
     * serialises Java writers (drain thread vs fatal sync) before the flock
     * is attempted, so there is no same-JVM lock overlap to handle. */
    private static final boolean NATIVE_LOCK_AVAILABLE = loadDiagLogLibrary();

    private static boolean loadDiagLogLibrary() {
        try {
            System.loadLibrary("diaglog");
            return true;
        } catch (Throwable ignored) {
            return false;   /* appends still work; rotation just is not locked */
        }
    }

    private static native int nativeDiagTryLock(String logPath);
    private static native void nativeDiagUnlock(int fd);

    /** Bounded flock attempt (~100 ms); -1 means append without rotating. */
    private static int tryRotationLock(File lf) {
        if (!NATIVE_LOCK_AVAILABLE) return -1;
        for (int i = 0; i < 50; i++) {
            try {
                int fd = nativeDiagTryLock(lf.getAbsolutePath());
                if (fd >= 0) return fd;
            } catch (Throwable ignored) {
                return -1;
            }
            try {
                Thread.sleep(2);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return -1;
            }
        }
        return -1;
    }

    private DiagLog() {}

    /** Initializes the diagnostic directory, session ID, verbose flag, and async writer thread. */
    public static synchronized void init(Context ctx, boolean verboseMode) {
        if (ctx == null) return;
        verbose = verboseMode;
        try {
            android.system.Os.setenv(ENV_VERBOSE, verboseMode ? "1" : "0", true);
        } catch (Throwable ignored) {}
        if (initialized) return;
        try {
            File dir = new File(ctx.getFilesDir(), DIR_NAME);
            if (!dir.isDirectory()) //noinspection ResultOfMethodCallIgnored
                dir.mkdirs();
            diagDir = dir;
            logFile = new File(dir, LOG_FILE);
            initialized = true;
            Thread writer = new Thread(DiagLog::drainLoop, "rd-diag-log");
            writer.setDaemon(true);
            writer.setPriority(Thread.MIN_PRIORITY);
            writer.start();
        } catch (Throwable ignored) {
            return;
        }
        String proc = null;
        try {
            if (android.os.Build.VERSION.SDK_INT >= 28) proc = android.app.Application.getProcessName();
        } catch (Throwable ignored) {}
        i("APP", "diagnostic session started: proc=" + (proc != null ? proc : "unknown")
                + " version=" + BuildConfig.VERSION_NAME + "(" + BuildConfig.VERSION_CODE + ")"
                + " device=" + android.os.Build.MANUFACTURER + " " + android.os.Build.MODEL
                + " android=" + android.os.Build.VERSION.RELEASE + "(api" + android.os.Build.VERSION.SDK_INT + ")"
                + " verbose=" + verbose);
    }

    /** Starts a fresh session ID (e.g., when launching a game instance). */
    public static String startNewSession(String reason) {
        sessionId = newSessionId();
        applyEnv(null, verbose);
        i("SESSION", "new session: " + reason);
        return sessionId;
    }

    public static String getSessionId() { return sessionId; }
    public static boolean isVerbose() { return verbose; }
    public static void setVerbose(boolean v) {
        verbose = v;
        try {
            android.system.Os.setenv(ENV_VERBOSE, v ? "1" : "0", true);
        } catch (Throwable ignored) {}
        i("APP", "diagnostic verbose mode set to " + v);
    }

    public static File getDiagDir(Context ctx) {
        if (diagDir != null) return diagDir;
        if (ctx == null) return null;
        return new File(ctx.getFilesDir(), DIR_NAME);
    }

    public static File getLogFile(Context ctx) {
        if (logFile != null) return logFile;
        File dir = getDiagDir(ctx);
        return dir != null ? new File(dir, LOG_FILE) : null;
    }

    public static File getNativeCrashFile(Context ctx) {
        File dir = getDiagDir(ctx);
        return dir != null ? new File(dir, NATIVE_CRASH_FILE) : null;
    }

    /** Exports session/path/verbose env vars so native libraries and .NET share the same sink. */
    public static void applyEnv(Context ctx, boolean verboseOverride) {
        try {
            verbose = verboseOverride;
            File lf = getLogFile(ctx);
            File cf = getNativeCrashFile(ctx);
            if (lf != null) android.system.Os.setenv(ENV_LOG_PATH, lf.getAbsolutePath(), true);
            if (cf != null) android.system.Os.setenv(ENV_CRASH_PATH, cf.getAbsolutePath(), true);
            android.system.Os.setenv(ENV_SESSION_ID, sessionId, true);
            android.system.Os.setenv(ENV_VERBOSE, verboseOverride ? "1" : "0", true);
        } catch (Throwable ignored) {}
    }

    public static void v(String module, String msg) { if (verbose) log(LVL_VERBOSE, module, msg, null); }
    public static void d(String module, String msg) { if (verbose) log(LVL_DEBUG, module, msg, null); }
    public static void i(String module, String msg) { log(LVL_INFO, module, msg, null); }
    public static void w(String module, String msg) { log(LVL_WARN, module, msg, null); }
    public static void e(String module, String msg) { log(LVL_ERROR, module, msg, null); }
    public static void e(String module, String msg, Throwable t) { log(LVL_ERROR, module, msg, t); }

    /** Synchronous write for fatal exceptions so the full stack trace survives process death. */
    public static void fatal(String module, String msg, Throwable t) {
        try {
            String line = format(LVL_FATAL, module, msg, t);
            String trace = safeMsg(msg);
            if (t != null) {
                StringWriter sw = new StringWriter(512);
                t.printStackTrace(new PrintWriter(sw));
                trace = trace + "\n" + sw.toString().trim();
            }
            Log.e("RimDroid/" + safeModule(module), LogRedactor.redact(trace));
            writeLinesSync(line);
        } catch (Throwable ignored) {}
    }

    private static String safeMsg(String msg) { return msg != null ? msg : ""; }

    private static void log(char level, String module, String msg, Throwable t) {
        try {
            String line = format(level, module, msg, t);
            if (!QUEUE.offer(line)) DROPPED.incrementAndGet();
        } catch (Throwable ignored) {}
    }

    private static String format(char level, String module, String msg, Throwable t) {
        String ts;
        SimpleDateFormat fmt = ISO_FMT.get();
        ts = fmt != null ? fmt.format(new Date()) : Long.toString(System.currentTimeMillis());
        String body = LogRedactor.redact(msg != null ? msg : "");
        if (t != null) {
            StringWriter sw = new StringWriter(512);
            t.printStackTrace(new PrintWriter(sw));
            body = body + "\n" + LogRedactor.redact(sw.toString().trim());
        }
        body = body.replace('\r', ' ');
        int pid = Process.myPid();
        int tid = Process.myTid();
        return ts + " | " + level + " | sid=" + sessionId + " | " + safeModule(module)
                + " | pid=" + pid + " tid=" + tid + " | " + body + "\n";
    }

    private static String safeModule(String m) {
        if (m == null || m.isEmpty()) return "APP";
        return m;
    }

    private static String newSessionId() {
        SimpleDateFormat f = new SimpleDateFormat("yyyyMMdd'T'HHmmss'Z'", Locale.US);
        f.setTimeZone(TimeZone.getTimeZone("UTC"));
        String rand = UUID.randomUUID().toString().replace("-", "").substring(0, 6);
        return f.format(new Date()) + "-" + rand;
    }

    private static void drainLoop() {
        StringBuilder batch = new StringBuilder(8192);
        while (true) {
            try {
                String first = QUEUE.take();
                batch.setLength(0);
                int dropped = DROPPED.getAndSet(0);
                if (dropped > 0) {
                    batch.append(format(LVL_WARN, "DIAG", "dropped " + dropped + " queued log lines (backpressure)", null));
                }
                batch.append(first);
                for (int i = 0; i < 63; i++) {
                    String next = QUEUE.poll();
                    if (next == null) break;
                    batch.append(next);
                }
                writeLinesSync(batch.toString());
            } catch (InterruptedException ignored) {
                // Keep draining daemon alive for process lifetime.
            } catch (Throwable ignored) {}
        }
    }

    private static void writeLinesSync(String text) {
        File lf = logFile;
        if (lf == null || text == null || text.isEmpty()) return;
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        synchronized (FILE_LOCK) {
            int lockFd = -1;
            try {
                File dir = lf.getParentFile();
                if (dir != null && !dir.isDirectory()) //noinspection ResultOfMethodCallIgnored
                    dir.mkdirs();
                lockFd = tryRotationLock(lf);
                if (lockFd >= 0 && lf.length() + bytes.length > MAX_FILE_BYTES) {
                    rotateLocked(lf);
                }
                try (FileOutputStream out = new FileOutputStream(lf, true)) {
                    out.write(bytes);
                }
            } catch (IOException ignored) {
            } finally {
                if (lockFd >= 0) {
                    try {
                        nativeDiagUnlock(lockFd);
                    } catch (Throwable ignored) {}
                }
            }
        }
    }

    private static void rotateLocked(File active) {
        try {
            File dir = active.getParentFile();
            if (dir == null) return;
            for (int i = MAX_FILES - 1; i >= 1; i--) {
                File src = i == 1 ? active : new File(dir, "rimdroid_diag." + (i - 1) + ".log");
                File dst = new File(dir, "rimdroid_diag." + i + ".log");
                if (dst.exists()) //noinspection ResultOfMethodCallIgnored
                    dst.delete();
                if (src.exists()) //noinspection ResultOfMethodCallIgnored
                    src.renameTo(dst);
            }
        } catch (Throwable ignored) {}
    }

    /** Returns active + rotated diagnostic log files, newest first. */
    public static File[] listLogFiles(Context ctx) {
        File dir = getDiagDir(ctx);
        if (dir == null || !dir.isDirectory()) return new File[0];
        File[] all = new File[MAX_FILES];
        int n = 0;
        File active = new File(dir, LOG_FILE);
        if (active.isFile()) all[n++] = active;
        for (int i = 1; i < MAX_FILES; i++) {
            File f = new File(dir, "rimdroid_diag." + i + ".log");
            if (f.isFile()) all[n++] = f;
        }
        File[] out = new File[n];
        System.arraycopy(all, 0, out, 0, n);
        return out;
    }
}
