package com.rimdroid;

import com.rimdroid.game.GameInstance;

import java.io.BufferedOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * Collects an instance's diagnostic logs into a single zip for sharing/support.
 *
 * <p>In our in-process setup box64 has no separate file — its output folds into Unity's
 * Player.log — so the most useful artifacts are Player.log + Player-prev.log (the
 * previous run, which often holds the crash). We also include box64.log / rimdroid.log
 * if present and Config/Prefs.xml (handy for resolution / settings issues), plus
 * exit_info.txt — the system's record of WHY our previous processes died (ANR / native
 * crash / LMK / user swipe), with the stored ANR thread dump when one exists. Missing
 * files are skipped silently.
 */
public final class LogExporter {

    /** Ship only this much of the end of a sigsegv_fault log (a fault storm can grow it to tens of MB). */
    private static final long SIGSEGV_TAIL_BYTES = 256 * 1024;
    private static final long NATIVE_LOG_TAIL_BYTES = 2L * 1024 * 1024;
    private static final long GAME17_LOG_TAIL_BYTES = 4L * 1024 * 1024;

    private LogExporter() {}

    public static final class Result {
        public final List<String> items = new ArrayList<>();
        public long bytes;
        public String error;
        public boolean ok() { return error == null && !items.isEmpty(); }
    }

    public static Result export(android.content.Context ctx, GameInstance gi, OutputStream rawOut) {
        Result r = new Result();

        File gamePath = gi != null ? new File(gi.getGamePath()) : null;
        File userDir  = gi != null ? gi.getUserDataDir() : null;
        File configDir = userDir != null ? new File(userDir, "Config") : null;

        // Global (not instance-scoped) uncaught-crash log — e.g. an in-app Steam download that
        // hard-crashed the app. Lives in the app's private files dir.
        File crashLog = new File(AppStorage.requireSingleton().getHomePath(),
                RimDroidApplication.CRASH_LOG);

        File[] candidates = {
                userDir != null ? new File(userDir, "Player.log") : null,
                userDir != null ? new File(userDir, "Player-prev.log") : null,
                gamePath != null ? new File(gamePath, "box64.log") : null,
                gamePath != null ? new File(gamePath, "rimdroid.log") : null,
                // box64 appends one line per SIGSEGV here (raw write(), so it survives a hard crash)
                // with the guest RIP/RSP, the native pc and the tid — often the only crash locator we
                // get, since rimdroid.log can lose its tail and a non-root app cannot read the system
                // tombstone. Written to $HOME = the instance dir. GameLauncher rotates it per launch
                // (.prev = the run before), and the copy below ships only the tail: the GC/dynarec
                // hotpage dance can repeat one fault endlessly (91 MB in a field report), and for a
                // crash locator only the end of the file matters.
                gamePath != null ? new File(gamePath, "sigsegv_fault.log") : null,
                gamePath != null ? new File(gamePath, "sigsegv_fault.prev.log") : null,
                // The native engine's own log (game.NativeLog): the game process's logcat for this run
                // and the one before, with the launch config at the top. Nothing else in this list
                // comes from that engine: rimdroid.log, box64.log and Player.log are the box64 launch's.
                gamePath != null ? new File(gamePath, com.rimdroid.game.NativeLog.FILE) : null,
                gamePath != null ? new File(gamePath, com.rimdroid.game.NativeLog.PREV) : null,
                configDir != null ? new File(configDir, "Prefs.xml") : null,
                configDir != null ? new File(configDir, "ModsConfig.xml") : null,   // active mods + load order — vital for mod/Harmony issues
                crashLog,
        };

        try (ZipOutputStream zos = new ZipOutputStream(new BufferedOutputStream(rawOut))) {
            byte[] buf = new byte[65536];
            // report.txt first: the one-page summary with the diagnosis (ReportSummary).
            if (ctx != null) {
                byte[] report = LogRedactor.redact(ReportSummary.build(ctx, gi)).getBytes(StandardCharsets.UTF_8);
                zos.putNextEntry(new ZipEntry("report.txt"));
                zos.write(report);
                zos.closeEntry();
                r.bytes += report.length;
                r.items.add("report.txt");
            }
            for (File f : candidates) {
                if (f == null || !f.isFile()) continue;
                // Tail cap for the per-fault SIGSEGV logs (see the candidates note above) and for
                // the native engine's logs (a long session is mostly frames; the end has the crash).
                long cap = f.getName().startsWith("sigsegv_fault") ? SIGSEGV_TAIL_BYTES
                        : f.getName().startsWith("native_engine") ? NATIVE_LOG_TAIL_BYTES : Long.MAX_VALUE;
                boolean redact = f.getName().endsWith(".log") || f.getName().endsWith(".txt");
                addFileEntry(zos, buf, r, f.getName(), f, cap, redact);
            }
            if (ctx != null) addUnifiedDiagnostics(zos, buf, r, ctx);
            if (gamePath != null && userDir != null) addGame17Logs(zos, buf, r, gamePath, userDir);
            addLogcat(zos, buf, r);
            if (ctx != null) addExitInfo(ctx, zos, r);
            addManifest(zos, r, ctx);
        } catch (Exception e) {
            r.error = e.getMessage();
            return r;
        }
        if (r.items.isEmpty()) r.error = "No logs found yet (run the game first).";
        return r;
    }

    private static void addFileEntry(ZipOutputStream zos, byte[] buf, Result r, String entryName,
                                     File f, long maxTailBytes, boolean redactText) throws java.io.IOException {
        zos.putNextEntry(new ZipEntry(entryName));
        if (redactText) {
            writeRedactedTail(zos, f, maxTailBytes, r);
        } else {
            try (FileInputStream in = new FileInputStream(f)) {
                if (f.length() > maxTailBytes) {
                    long skip = f.length() - maxTailBytes;
                    while (skip > 0) {
                        long s = in.skip(skip);
                        if (s <= 0) break;
                        skip -= s;
                    }
                }
                int n;
                while ((n = in.read(buf)) > 0) {
                    zos.write(buf, 0, n);
                    r.bytes += n;
                }
            }
        }
        zos.closeEntry();
        r.items.add(entryName);
    }

    private static void writeRedactedTail(ZipOutputStream zos, File f, long maxTailBytes, Result r)
            throws java.io.IOException {
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            long len = raf.length();
            long start = maxTailBytes < Long.MAX_VALUE && len > maxTailBytes ? len - maxTailBytes : 0;
            if (start > 0) raf.seek(start);
            String line;
            while ((line = raf.readLine()) != null) {
                // RandomAccessFile.readLine decodes ISO-8859-1; re-interpret bytes as UTF-8.
                String utf8 = new String(line.getBytes(StandardCharsets.ISO_8859_1), StandardCharsets.UTF_8);
                byte[] out = (LogRedactor.redact(utf8) + "\n").getBytes(StandardCharsets.UTF_8);
                zos.write(out);
                r.bytes += out.length;
            }
        }
    }

    private static void addUnifiedDiagnostics(ZipOutputStream zos, byte[] buf, Result r, android.content.Context ctx)
            throws java.io.IOException {
        for (File f : DiagLog.listLogFiles(ctx)) {
            if (!f.isFile()) continue;
            addFileEntry(zos, buf, r, DiagLog.DIR_NAME + "/" + f.getName(), f, Long.MAX_VALUE, true);
        }
        File nativeCrash = DiagLog.getNativeCrashFile(ctx);
        if (nativeCrash != null && nativeCrash.isFile()) {
            addFileEntry(zos, buf, r, DiagLog.DIR_NAME + "/" + nativeCrash.getName(), nativeCrash,
                    SIGSEGV_TAIL_BYTES, true);
        }
    }

    private static void addManifest(ZipOutputStream zos, Result r, android.content.Context ctx)
            throws java.io.IOException {
        java.text.SimpleDateFormat iso =
                new java.text.SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'", java.util.Locale.US);
        iso.setTimeZone(java.util.TimeZone.getTimeZone("UTC"));
        String diagPath = ctx != null && DiagLog.getDiagDir(ctx) != null
                ? DiagLog.getDiagDir(ctx).getAbsolutePath() : "(unknown)";
        StringBuilder sb = new StringBuilder(512);
        sb.append("RimDroid Unified Diagnostics Export\n")
          .append("Exported UTC : ").append(iso.format(new java.util.Date())).append('\n')
          .append("Session ID   : ").append(DiagLog.getSessionId()).append('\n')
          .append("Verbose mode : ").append(DiagLog.isVerbose() ? "ON" : "off").append('\n')
          .append("Log dir      : ").append(diagPath).append('\n')
          .append("Rotation     : max ").append(DiagLog.MAX_FILES).append(" files x ")
          .append(DiagLog.MAX_FILE_BYTES / (1024 * 1024)).append(" MB\n")
          .append("Redaction    : passwords, tokens, auth headers, and emails masked\n")
          .append("Entries      :\n");
        for (String item : r.items) sb.append("  - ").append(item).append('\n');
        byte[] data = sb.toString().getBytes(StandardCharsets.UTF_8);
        zos.putNextEntry(new ZipEntry(DiagLog.DIR_NAME + "/manifest.txt"));
        zos.write(data);
        zos.closeEntry();
        r.bytes += data.length;
        r.items.add(DiagLog.DIR_NAME + "/manifest.txt");
    }

    /**
     * RimWorld 1.7 (Waylith on .NET) writes its own log to Logs/Player.log under the user data dir,
     * not where the box64 engine's Player.log is, plus dotnet.log (the runtime's) in the instance and
     * one crash-*.txt per crash. None of it was in the report: a Mali tester's broken icons came with
     * nothing from the game (2026-10-17). Entries are prefixed "rw17_" so they cannot clash with the
     * box64 engine's names; logs are tail-capped, and only the newest crash report goes in.
     */
    private static void addGame17Logs(ZipOutputStream zos, byte[] buf, Result r, File gamePath, File userDir)
            throws java.io.IOException {
        File logs = new File(userDir, "Logs");
        java.util.List<File> files = new java.util.ArrayList<>(java.util.Arrays.asList(
                new File(logs, "Player.log"), new File(logs, "Player-prev.log"), new File(gamePath, "dotnet.log"),
                new File(gamePath, "vk_bcdiag.log"),     // libvulkan.so's BC-conversion diagnosis (Mali)
                new File(gamePath, "vk_pipe.log")));     // libvulkan.so's pipeline/draw diagnosis (Mali icons)
        File[] crashes = new File(userDir, "Crashes").listFiles((d, n) -> n.startsWith("crash-") && n.endsWith(".txt"));
        if (crashes != null && crashes.length > 0) {
            File newest = crashes[0];
            for (File c : crashes) if (c.lastModified() > newest.lastModified()) newest = c;
            files.add(newest);
        }
        for (File f : files) {
            if (!f.isFile()) continue;
            addFileEntry(zos, buf, r, "rw17_" + f.getName(), f, GAME17_LOG_TAIL_BYTES, true);
        }
    }

    /**
     * Adds the system's ApplicationExitInfo history (API 30+ == our minSdk): timestamp, process,
     * decoded reason (ANR / CRASH_NATIVE / LOW_MEMORY / USER_REQUESTED / ...), signal, and memory
     * at death for the last dozen deaths of our package's processes. For entries where the system
     * stored a trace (ANR thread dumps, some native tombstones) the trace is appended, capped, so
     * a "game froze then closed" report carries the actual stack of the hang — the missing piece
     * in the map-generation-freeze reports, where Player.log ends mid-flight with no cause at all.
     * Capture failure is recorded inside the entry and never blocks the rest of the export.
     */
    private static void addExitInfo(android.content.Context ctx, ZipOutputStream zos,
                                    Result r) throws java.io.IOException {
        final String name = "exit_info.txt";
        StringBuilder sb = new StringBuilder(1024);
        try {
            android.app.ActivityManager am = (android.app.ActivityManager)
                    ctx.getSystemService(android.content.Context.ACTIVITY_SERVICE);
            List<android.app.ApplicationExitInfo> exits =
                    am.getHistoricalProcessExitReasons(ctx.getPackageName(), 0, 12);
            java.text.SimpleDateFormat fmt =
                    new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", java.util.Locale.US);
            sb.append("Process exit history (newest first) for ").append(ctx.getPackageName())
              .append(" — Android ").append(android.os.Build.VERSION.RELEASE)
              .append(" / API ").append(android.os.Build.VERSION.SDK_INT).append('\n').append('\n');
            if (exits.isEmpty()) sb.append("(none recorded)\n");
            for (android.app.ApplicationExitInfo e : exits) {
                sb.append(fmt.format(new java.util.Date(e.getTimestamp())))
                  .append("  proc=").append(e.getProcessName())
                  .append("  reason=").append(exitReasonName(e.getReason()))
                  .append("  status=").append(e.getStatus()).append(signalName(e))
                  .append("  pss=").append(e.getPss()).append("kB rss=").append(e.getRss())
                  .append("kB\n");
                String d = e.getDescription();
                if (d != null && !d.isEmpty()) sb.append("    desc: ").append(d).append('\n');
            }
            int traces = 0;
            for (android.app.ApplicationExitInfo e : exits) {
                if (traces >= 2) break;   // the two most recent stored traces are plenty
                try (InputStream in = e.getTraceInputStream()) {
                    if (in == null) continue;
                    sb.append("\n===== stored trace: ")
                      .append(fmt.format(new java.util.Date(e.getTimestamp()))).append(' ')
                      .append(exitReasonName(e.getReason())).append(" =====\n");
                    byte[] trace = new byte[256 * 1024];   // keeps the zip mailable
                    int got = 0;
                    while (got < trace.length) {
                        int n = in.read(trace, got, trace.length - got);
                        if (n <= 0) break;
                        got += n;
                    }
                    sb.append(new String(trace, 0, got, StandardCharsets.UTF_8));
                    traces++;
                } catch (Exception ignored) { /* per-entry trace is best-effort */ }
            }
        } catch (Exception e) {
            sb.append("exit-info capture failed: ").append(e).append('\n');
        }
        // The system traces/descriptions are free text: redact them like every other .txt export.
        byte[] out = LogRedactor.redact(sb.toString()).getBytes(StandardCharsets.UTF_8);
        zos.putNextEntry(new ZipEntry(name));
        try {
            zos.write(out);
        } finally {
            zos.closeEntry();
        }
        r.bytes += out.length;
        r.items.add(name);
    }

    private static String exitReasonName(int reason) {
        switch (reason) {
            case android.app.ApplicationExitInfo.REASON_ANR: return "ANR (hang)";
            case android.app.ApplicationExitInfo.REASON_CRASH: return "CRASH (java)";
            case android.app.ApplicationExitInfo.REASON_CRASH_NATIVE: return "CRASH_NATIVE";
            case android.app.ApplicationExitInfo.REASON_DEPENDENCY_DIED: return "DEPENDENCY_DIED";
            case android.app.ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "EXCESSIVE_RESOURCE_USAGE";
            case android.app.ApplicationExitInfo.REASON_EXIT_SELF: return "EXIT_SELF";
            case android.app.ApplicationExitInfo.REASON_FREEZER: return "FREEZER";
            case android.app.ApplicationExitInfo.REASON_INITIALIZATION_FAILURE: return "INITIALIZATION_FAILURE";
            case android.app.ApplicationExitInfo.REASON_LOW_MEMORY: return "LOW_MEMORY (LMK)";
            case android.app.ApplicationExitInfo.REASON_PERMISSION_CHANGE: return "PERMISSION_CHANGE";
            case android.app.ApplicationExitInfo.REASON_SIGNALED: return "SIGNALED";
            case android.app.ApplicationExitInfo.REASON_USER_REQUESTED: return "USER_REQUESTED (swipe/force-stop)";
            case android.app.ApplicationExitInfo.REASON_USER_STOPPED: return "USER_STOPPED";
            case android.app.ApplicationExitInfo.REASON_OTHER: return "OTHER";
            default: return "UNKNOWN(" + reason + ")";
        }
    }

    /** Human name for the kill signal, appended after the raw status where it applies. */
    private static String signalName(android.app.ApplicationExitInfo e) {
        if (e.getReason() != android.app.ApplicationExitInfo.REASON_SIGNALED
                && e.getReason() != android.app.ApplicationExitInfo.REASON_CRASH_NATIVE) return "";
        switch (e.getStatus()) {
            case 3:  return " (SIGQUIT)";
            case 6:  return " (SIGABRT)";
            case 9:  return " (SIGKILL)";
            case 11: return " (SIGSEGV)";
            default: return "";
        }
    }

    /**
     * Adds recent logcat lines visible to this app UID. Android normally hides other apps' logs,
     * but Java, native and box64 output from RimDroid remains available. A capture failure is
     * recorded inside the entry instead of preventing the regular log files from being exported.
     */
    private static void addLogcat(ZipOutputStream zos, byte[] buf, Result r)
            throws java.io.IOException {
        final String name = "logcat.txt";
        Process process = null;
        long written = 0;
        zos.putNextEntry(new ZipEntry(name));
        try {
            process = new ProcessBuilder(
                    "logcat", "-b", "all", "-d", "-v", "threadtime", "-t", "8000")
                    .redirectErrorStream(true)
                    .start();
            try (java.io.BufferedReader reader = new java.io.BufferedReader(
                    new java.io.InputStreamReader(process.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    byte[] out = (LogRedactor.redact(line) + "\n").getBytes(StandardCharsets.UTF_8);
                    zos.write(out);
                    written += out.length;
                }
            }
            int exitCode = process.waitFor();
            if (written == 0) {
                byte[] message = ("logcat returned no accessible entries (exit "
                        + exitCode + ").\n").getBytes(StandardCharsets.UTF_8);
                zos.write(message);
                written += message.length;
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            byte[] message = "logcat capture interrupted.\n".getBytes(StandardCharsets.UTF_8);
            zos.write(message);
            written += message.length;
        } catch (Exception e) {
            byte[] message = ("logcat capture failed: " + e + "\n")
                    .getBytes(StandardCharsets.UTF_8);
            zos.write(message);
            written += message.length;
        } finally {
            if (process != null) process.destroy();
            zos.closeEntry();
        }
        r.bytes += written;
        r.items.add(name);
    }
}
