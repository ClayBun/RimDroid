// RimDroidClrHooks — the startup hook of RimWorld 1.7 on the stock .NET 10 runtime for Android
// (STARTUP_HOOKS, set by DotnetEngine; built by tools/rimworld17/build_clrhooks.sh).
//
// The game ships a modified runtime ("WaylithClr") whose switches in RimWorld.runtimeconfig.json keep
// mods written for the Unity/Mono era working. Stock .NET has none of them; this hook stands in for
// the ones mods meet first:
//  - WaylithClr.AssemblyNameRedirects: mods compiled against Unity reference UnityEngine.CoreModule,
//    UnityEngine.IMGUIModule and the like, whose types the game keeps in UnityStubs. A missing
//    assembly matching a rule is answered with a facade of that name forwarding every type of the
//    rule's target. The rules are read from the game's runtimeconfig.
//  - WaylithClr.IsolatedLoadsResolveByName / LaxAssemblyBinding: a mod assembly loaded from bytes
//    sits in a load context of its own and does not see other mods' assemblies; a reference is
//    answered with an already loaded assembly of the same simple name, whatever its version.
//  - WaylithClr.LaxPrivateFieldNames: see LaxFieldNames.cs (Harmony's field lookups).
//  - DynamicMethods made with Mono-era attributes (Private | Static): see LaxDynamicMethods.cs.
//  - WaylithClr.LaxCallvirt: callvirt to static methods in Harmony transpilers, see LaxCallvirt.cs.
//  - WaylithClr.FieldInjection: see WaylithClrStubs.cs (reported as unsupported).
//  - Steamworks.NET's "steam_api" / "steam_api64" go to our 1.7 Steam stub (RouteSteam).
//  - MonoMod inside Harmony P/Invokes glibc's "libc" (and "libdl.so.2"); Android's libc is bionic.
//    Those go to librdglibc.so, which translates the few calls whose ABI differs.
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using System.Reflection.Metadata;
using System.Reflection.Metadata.Ecma335;
using System.Reflection.PortableExecutable;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

internal static class StartupHook
{
    const string Tag = "RimDroid/clrhooks";
    // RimWorld 1.7.4977's rules, used when the runtimeconfig cannot be read.
    const string DefaultRedirects =
        "UnityEngine*=UnityStubs;Unity.Newtonsoft.Json=;Unity.*=UnityStubs;Assembly-CSharp-firstpass=UnityStubs";

    static readonly object gate = new object();
    static readonly Dictionary<string, Assembly> facades = new Dictionary<string, Assembly>(StringComparer.OrdinalIgnoreCase);
    static List<KeyValuePair<string, string>> redirects;
    static IntPtr glibc;

    public static void Initialize()
    {
        try
        {
            AppDomain.CurrentDomain.UnhandledException += OnUnhandledException;
            System.Threading.Tasks.TaskScheduler.UnobservedTaskException += OnUnobservedTaskException;
        }
        catch { }
        redirects = ParseRedirects(ReadRedirects());
        AppDomain.CurrentDomain.AssemblyLoad += OnAssemblyLoad;
        AppDomain.CurrentDomain.AssemblyResolve += OnAssemblyResolve;
        foreach (Assembly a in AppDomain.CurrentDomain.GetAssemblies()) TryBindPlacing(a);
        try { rd_set_placing_query(pollPlacingRef); } catch { }
        // Say, not Log: dotnet.log is what a bug report carries, and a report whose dotnet.log held
        // only "coreclr_initialize -> 0x00000000" could not even show the hook had run (2026-12-21).
        Say(4, "ready: " + redirects.Count + " assembly redirects");
        StartAndroidHost();   // 1.7.5013+ only; returns at once on older builds
    }

    // ---- RimWorld 1.7.5013+: Waylith's own Android windowing ------------------------------------
    //
    // From 1.7.5013 the engine opens its window through its own windowing library instead of GLFW.
    // Its Android backend must be set up by the app (AndroidHost.Initialize, "from Application.onCreate")
    // and then runs the game's Main itself, on a thread of its own, once the activity reports it is
    // created (nativeCreate). So here, before Main: Initialize with the JNIEnv of the thread that
    // started the runtime (libclrhost, rd_clr_jni_env: it sees the app's classes) and a delegate that
    // runs the real Main; tell ClrActivity (rd_clr_waylith_ready), which then sends nativeCreate; and
    // park this thread for good: the game lives on AndroidHost's thread and exits the process from there.

    [DllImport("clrhost")]
    static extern IntPtr rd_clr_jni_env();

    [DllImport("clrhost")]
    static extern void rd_clr_waylith_ready();

    static void StartAndroidHost()
    {
        bool windowingPresent;
        string problem;
        Type host = FindAndroidHost(out windowingPresent, out problem);
        if (host == null)
        {
            // 1.7.5005 and older ship no Waylith.Windowing and open their window through GLFW
            // (libglfw.so): nothing to set up, and nothing to say. But a game folder that DOES
            // carry the windowing library and still yields no AndroidHost is a 5013+ build this
            // RimDroid cannot start (the type moved, the assembly will not load, or the instance
            // mixes files from two game builds). That used to return silently too, so the game
            // ran Main uninitialised and died with "AndroidHost.Initialize has not been called"
            // and a dotnet.log with no clue in it (report, 2026-12-21, RimWorld 1.7.5021).
            if (windowingPresent)
                Say(6, "AndroidHost not found (" + problem + "); the game will not get a window. "
                    + "The instance's game files may mix two RimWorld builds, or this build is newer than RimDroid knows: "
                    + "update RimDroid, or update/repair the game in the instance.");
            return;
        }
        string signatures;
        MethodInfo init = FindInitialize(host, out signatures);
        MethodInfo main = Assembly.GetEntryAssembly()?.EntryPoint;
        if (init == null || main == null)
        {
            Say(6, "AndroidHost (" + host.AssemblyQualifiedName + "): "
                + (init == null ? "no usable Initialize; found: " + signatures : "no entry point")
                + "; the game will not get a window");
            return;
        }
        string[] all = Environment.GetCommandLineArgs();
        string[] args = all.Length > 1 ? all[1..] : Array.Empty<string>();
        try
        {
            init.Invoke(null, InitializeArgs(init, () => RunMain(main, args)));
        }
        catch (Exception e)
        {
            Say(6, "AndroidHost.Initialize failed: " + (e.InnerException ?? e));
            return;
        }
        Say(4, "AndroidHost initialised (" + host.FullName + "); the game starts on its thread once the activity is created");
        StartPlacingPump(host);
        rd_clr_waylith_ready();
        System.Threading.Thread.Sleep(System.Threading.Timeout.Infinite);
    }

    // The AndroidHost type, wherever this game build keeps it. The known name first (5013-5028);
    // if that misses, the windowing assemblies in the game folder are loaded by path and searched
    // for a type called AndroidHost, so a namespace or assembly rename in a newer build still
    // starts, and a load failure is reported instead of swallowed by Type.GetType(..., false).
    // The search only runs when the known name misses, so a normal start pays nothing for it.
    // windowingPresent says the game folder carries the windowing library at all (5013+), which
    // is what separates "old build, GLFW" from "new build we cannot start".
    static Type FindAndroidHost(out bool windowingPresent, out string problem)
    {
        windowingPresent = false;
        problem = null;
        try
        {
            Type known = Type.GetType("Waylith.Windowing.Backends.Android.AndroidHost, Waylith.Windowing", true);
            if (known != null) { windowingPresent = true; return known; }
        }
        catch (Exception e) { problem = e.GetType().Name + ": " + e.Message; }

        var candidates = new List<Assembly>();
        foreach (Assembly a in AppDomain.CurrentDomain.GetAssemblies())
            if (!a.IsDynamic && a.GetName().Name != null
                    && a.GetName().Name.StartsWith("Waylith", StringComparison.OrdinalIgnoreCase))
                candidates.Add(a);
        string dir = AppContext.BaseDirectory;
        foreach (string file in new[] { "Waylith.Windowing.dll", "Waylith.dll" })
        {
            string path = Path.Combine(dir, file);
            if (!File.Exists(path)) continue;
            if (file == "Waylith.Windowing.dll") windowingPresent = true;
            bool already = false;
            foreach (Assembly a in candidates)
                if (string.Equals(a.Location, path, StringComparison.OrdinalIgnoreCase)) already = true;
            if (already) continue;
            try { candidates.Add(AssemblyLoadContext.Default.LoadFromAssemblyPath(path)); }
            catch (Exception e) { problem = file + " will not load: " + e.GetType().Name + ": " + e.Message; }
        }

        Type fallback = null;
        foreach (Assembly a in candidates)
        {
            foreach (Type t in TypesOf(a, ref problem))
            {
                if (t.Name == "AndroidBackend") windowingPresent = true;
                if (t.Name != "AndroidHost") continue;
                string ignored;
                if (FindInitialize(t, out ignored) != null) return t;
                if (fallback == null) fallback = t;
            }
        }
        if (fallback != null) { windowingPresent = true; return fallback; }
        if (problem == null) problem = "no AndroidHost type in the windowing assemblies";
        return null;
    }

    // An assembly's types, keeping the ones that load when some do not (a mixed instance can
    // leave a type's base class or interface in a file that is no longer there).
    static Type[] TypesOf(Assembly a, ref string problem)
    {
        try { return a.GetTypes(); }
        catch (ReflectionTypeLoadException e)
        {
            if (problem == null && e.LoaderExceptions != null)
                foreach (Exception le in e.LoaderExceptions)
                    if (le != null) { problem = a.GetName().Name + ": " + le.GetType().Name + ": " + le.Message; break; }
            var types = new List<Type>();
            foreach (Type t in e.Types) if (t != null) types.Add(t);
            return types.ToArray();
        }
        catch (Exception e)
        {
            if (problem == null) problem = a.GetName().Name + ": " + e.GetType().Name + ": " + e.Message;
            return Array.Empty<Type>();
        }
    }

    // AndroidHost.Initialize: the known signature first, then any static Initialize taking the
    // JNIEnv and a delegate that runs Main and returns its exit code (a newer build may make it
    // internal, rename the delegate type, or add a parameter with a default). signatures lists
    // what was found, for the log when none of them is usable.
    static MethodInfo FindInitialize(Type host, out string signatures)
    {
        MethodInfo exact = host.GetMethod("Initialize", BindingFlags.Public | BindingFlags.Static, null,
            new[] { typeof(IntPtr), typeof(Func<int>) }, null);
        var found = new List<string>();
        MethodInfo usable = exact;
        foreach (MethodInfo m in host.GetMethods(BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static))
        {
            if (m.Name != "Initialize") continue;
            ParameterInfo[] ps = m.GetParameters();
            var names = new List<string>();
            foreach (ParameterInfo p in ps) names.Add(p.ParameterType.Name);
            found.Add("Initialize(" + string.Join(", ", names) + ")");
            if (usable == null && ps.Length >= 2 && ps[0].ParameterType == typeof(IntPtr)
                    && IsMainDelegate(ps[1].ParameterType))
                usable = m;
        }
        signatures = found.Count > 0 ? string.Join("; ", found) : "no Initialize method at all";
        return usable;
    }

    static bool IsMainDelegate(Type t)
    {
        if (!typeof(Delegate).IsAssignableFrom(t)) return false;
        MethodInfo invoke = t.GetMethod("Invoke");
        return invoke != null && invoke.ReturnType == typeof(int) && invoke.GetParameters().Length == 0;
    }

    static object[] InitializeArgs(MethodInfo init, Func<int> main)
    {
        ParameterInfo[] ps = init.GetParameters();
        var args = new object[ps.Length];
        args[0] = rd_clr_jni_env();
        args[1] = ps[1].ParameterType == typeof(Func<int>)
            ? (object)main
            : Delegate.CreateDelegate(ps[1].ParameterType, main.Target, main.Method);
        for (int i = 2; i < ps.Length; i++)
            args[i] = ps[i].HasDefaultValue ? ps[i].DefaultValue
                : ps[i].ParameterType.IsValueType ? Activator.CreateInstance(ps[i].ParameterType) : null;
        return args;
    }

    // ClrActivity's one-finger building reads what is being placed (PollPlacing, below). Up to 1.7.5005
    // libglfw.so asked on every glfwPollEvents, on the game's thread; 5013+ has no GLFW, so a timer asks
    // the engine to run the same query on its thread (AndroidHost.Post, drained by the game loop) about
    // 60 times a second, never more than one at a time (a long load must not pile them up).

    [DllImport("glfw")]
    static extern void rd_poll_placing();

    static int placingPending;

    static void StartPlacingPump(Type host)
    {
        Type platform = host.Assembly.GetType("Waylith.Windowing.Backends.Android.AndroidPlatform");
        if (platform == null)
        {
            string ignored = null;
            foreach (Type pt in TypesOf(host.Assembly, ref ignored))
                if (pt.Name == "AndroidPlatform") { platform = pt; break; }
        }
        Type action = platform != null ? typeof(Action<>).MakeGenericType(platform) : null;
        MethodInfo post = action != null
            ? host.GetMethod("Post", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static, null, new[] { action }, null)
            : null;
        if (post == null) { Say(5, "AndroidHost.Post not found: one-finger building stays off"); return; }
        Delegate poll = Delegate.CreateDelegate(action,
            typeof(StartupHook).GetMethod(nameof(PollPlacingOnGameThread), BindingFlags.NonPublic | BindingFlags.Static));
        object[] postArgs = { poll };
        var t = new System.Threading.Thread(() =>
        {
            for (;;)
            {
                System.Threading.Thread.Sleep(16);
                if (System.Threading.Interlocked.CompareExchange(ref placingPending, 1, 0) != 0) continue;
                try { post.Invoke(null, postArgs); }
                catch { placingPending = 0; }
            }
        }) { IsBackground = true, Name = "rd-placing" };
        t.Start();
    }

    static void PollPlacingOnGameThread(object platform)
    {
        try { rd_poll_placing(); }
        catch { }
        finally { placingPending = 0; }
    }

    static int RunMain(MethodInfo main, string[] args)
    {
        int code = 0;
        try
        {
            object r = main.Invoke(null, main.GetParameters().Length == 1 ? new object[] { args } : null);
            if (r is int i) code = i;
            else if (r is System.Threading.Tasks.Task<int> ti) code = ti.GetAwaiter().GetResult();
            else if (r is System.Threading.Tasks.Task t) t.GetAwaiter().GetResult();
        }
        catch (Exception e)
        {
            Say(6, "Main failed: " + (e is TargetInvocationException && e.InnerException != null ? e.InnerException : e));
            code = 1;
        }
        Say(4, "Main returned " + code);
        Environment.Exit(code);   // libclrhost's atexit handler ends the process at once
        return code;
    }

    // Where Say's lines also land as a file: RIMDROID_HOOK_LOG (ClrActivity sets it to the
    // instance's dotnet.log). Console.WriteLine was supposed to reach dotnet.log through
    // libclrhost's stdout pipe, but on Android .NET routes Console to logcat instead, so reports
    // carried a dotnet.log with no [RimDroid] line at all (2026-12-21/22). The hook therefore
    // appends to the file itself. Fallback: dotnet.log beside the game assembly (the working
    // directory is the game folder), for a launch that did not set the variable.
    static readonly object sayGate = new object();
    static string hookLogPath;
    static bool hookLogResolved;
    static string diagLogPath;
    static string diagSessionId = "unknown";
    static volatile bool diagVerbose;
    static volatile bool diagResolved;
    const long DiagMaxBytes = 4L * 1024 * 1024;
    const int DiagMaxFiles = 5;
    const int DiagMaxQueue = 4096;
    static readonly ConcurrentQueue<string> diagQueue = new ConcurrentQueue<string>();
    static readonly Encoding DiagUtf8 = new UTF8Encoding(false);
    static readonly object diagFileGate = new object();
    static readonly object diagWorkerGate = new object();
    static bool diagWorkerStarted;
    static int diagQueued;
    static int diagDropped;
    static readonly Regex DiagKvSecret = new Regex(
        @"\b((?:[a-z0-9_.-]*?(?:password|passwd|pwd|secret|token|apikey|api_key|auth|bearer|cookie|session_?key|sentry_?key|private_?key|access_?key))[a-z0-9_.-]*)(\s*[=:]\s*)(?:""[^""]*""|'[^']*'|[^\s,;""&]+)",
        RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
    static readonly Regex DiagBearer = new Regex(
        @"\b(Bearer|Basic)\s+[A-Za-z0-9._~+/=-]+",
        RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
    static readonly Regex DiagEmail = new Regex(
        @"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b",
        RegexOptions.CultureInvariant);

    static void ResolveDiagEnv()
    {
        if (diagResolved) return;
        try
        {
            string dl = Environment.GetEnvironmentVariable("RIMDROID_DIAG_LOG");
            if (!string.IsNullOrEmpty(dl)) diagLogPath = dl;
            string sid = Environment.GetEnvironmentVariable("RIMDROID_DIAG_SESSION");
            if (!string.IsNullOrEmpty(sid)) diagSessionId = sid;
            string v = Environment.GetEnvironmentVariable("RIMDROID_DIAG_VERBOSE");
            diagVerbose = v == "1" || string.Equals(v, "true", StringComparison.OrdinalIgnoreCase);
            // Only latch once the path is known: the hook can run before Java
            // exports the diag env, and latching then would silence the .NET
            // sink for the whole process.
            if (diagLogPath != null) diagResolved = true;
        }
        catch { }
    }

    // Cross-writer rotation lock: rimdroid_diag.lock beside the log, held
    // around size-check + rotate + append. FileShare.None is an exclusive
    // flock on Unix/Android, the same lock the native writer takes with
    // flock() and Java takes via JNI into libdiaglog (FileChannel locks are
    // fcntl/POSIX and per-process, so they cannot exclude same-process
    // writers). Bounded retries; null means append without rotating.
    static FileStream TryDiagRotationLock()
    {
        try
        {
            string dir = Path.GetDirectoryName(diagLogPath);
            string baseName = Path.GetFileNameWithoutExtension(diagLogPath);
            if (string.IsNullOrEmpty(dir) || string.IsNullOrEmpty(baseName)) return null;
            string lockPath = Path.Combine(dir, baseName + ".lock");
            for (int i = 0; i < 50; i++)
            {
                try
                {
                    return new FileStream(lockPath, FileMode.OpenOrCreate,
                        FileAccess.ReadWrite, FileShare.None);
                }
                catch (IOException)
                {
                    System.Threading.Thread.Sleep(2);   /* at most ~100 ms */
                }
            }
        }
        catch { }
        return null;
    }

    static string Redact(string input)
    {
        if (string.IsNullOrEmpty(input)) return input ?? "";
        try
        {
            // Bearer/Basic first: KV matching would otherwise mask only the word and leave the token.
            string s = DiagBearer.Replace(input, "$1 [REDACTED]");
            s = DiagKvSecret.Replace(s, "$1$2[REDACTED]");
            s = DiagEmail.Replace(s, "[REDACTED_EMAIL]");
            return s;
        }
        catch { return "[REDACTED: redaction error]"; }
    }

    static char PriorityLevel(int priority)
    {
        if (priority >= 7) return 'F';
        if (priority >= 6) return 'E';
        if (priority >= 5) return 'W';
        if (priority >= 4) return 'I';
        if (priority >= 3) return 'D';
        return 'V';
    }

    static string BuildDiagLine(char lvl, string module, string text)
    {
        string ts = DateTime.UtcNow.ToString("yyyy-MM-dd'T'HH:mm:ss.fff'Z'", System.Globalization.CultureInfo.InvariantCulture);
        string body = Redact((text ?? "").Replace("\r", ""));
        int pid = Environment.ProcessId;
        int tid = System.Threading.Thread.CurrentThread.ManagedThreadId;
        return ts + " | " + lvl + " | sid=" + diagSessionId + " | " + module
            + " | pid=" + pid + " tid=" + tid + " | " + body + "\n";
    }

    static void AppendDiagLine(string line)
    {
        if (string.IsNullOrEmpty(line) || diagLogPath == null) return;
        lock (diagFileGate)
        {
            FileStream rotationLock = null;
            try
            {
                string dir = Path.GetDirectoryName(diagLogPath);
                if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
                rotationLock = TryDiagRotationLock();
                long size = File.Exists(diagLogPath) ? new FileInfo(diagLogPath).Length : 0;
                if (rotationLock != null && size + DiagUtf8.GetByteCount(line) > DiagMaxBytes)
                    RotateDiagLocked();
                File.AppendAllText(diagLogPath, line, DiagUtf8);
            }
            catch { }
            finally
            {
                try { rotationLock?.Dispose(); } catch { }
            }
        }
    }

    static void RotateDiagLocked()
    {
        try
        {
            string dir = Path.GetDirectoryName(diagLogPath);
            string baseName = Path.GetFileNameWithoutExtension(diagLogPath);
            if (string.IsNullOrEmpty(dir) || string.IsNullOrEmpty(baseName)) return;
            for (int i = DiagMaxFiles - 1; i >= 1; i--)
            {
                string src = i == 1 ? diagLogPath : Path.Combine(dir, baseName + "." + (i - 1) + ".log");
                string dst = Path.Combine(dir, baseName + "." + i + ".log");
                try { if (File.Exists(dst)) File.Delete(dst); } catch { }
                try { if (File.Exists(src)) File.Move(src, dst); } catch { }
            }
        }
        catch { }
    }

    static bool EnsureDiagWorker()
    {
        lock (diagWorkerGate)
        {
            if (diagWorkerStarted) return true;
            try
            {
                var t = new System.Threading.Thread(DiagWorkerLoop)
                {
                    IsBackground = true,
                    Name = "rd-diag-log",
                };
                try { t.Priority = System.Threading.ThreadPriority.BelowNormal; } catch { }
                t.Start();
                diagWorkerStarted = true;
                return true;
            }
            catch
            {
                diagWorkerStarted = false;
                return false;
            }
        }
    }

    static void DiagWorkerLoop()
    {
        var batch = new StringBuilder(8192);
        while (true)
        {
            try
            {
                string line;
                if (!diagQueue.TryDequeue(out line))
                {
                    System.Threading.Thread.Sleep(10);
                    continue;
                }
                System.Threading.Interlocked.Decrement(ref diagQueued);
                batch.Clear();
                int dropped = System.Threading.Interlocked.Exchange(ref diagDropped, 0);
                if (dropped > 0)
                    batch.Append(BuildDiagLine('W', "DIAG", "dropped " + dropped + " queued diagnostic line(s) (backpressure)"));
                batch.Append(line);
                int n = 0;
                while (n++ < 31 && diagQueue.TryDequeue(out line))
                {
                    System.Threading.Interlocked.Decrement(ref diagQueued);
                    batch.Append(line);
                }
                AppendDiagLine(batch.ToString());
            }
            catch
            {
                try { System.Threading.Thread.Sleep(50); } catch { }
            }
        }
    }

    static void WriteDiag(int priority, string module, string text)
    {
        bool counted = false;
        try
        {
            ResolveDiagEnv();
            if (diagLogPath == null) return;
            char lvl = PriorityLevel(priority);
            if ((lvl == 'D' || lvl == 'V') && !diagVerbose) return;
            if (!EnsureDiagWorker())
            {
                System.Threading.Interlocked.Increment(ref diagDropped);
                return;
            }
            string line = BuildDiagLine(lvl, module, text);
            if (System.Threading.Interlocked.Increment(ref diagQueued) > DiagMaxQueue)
            {
                System.Threading.Interlocked.Decrement(ref diagQueued);
                System.Threading.Interlocked.Increment(ref diagDropped);
                return;
            }
            counted = true;
            diagQueue.Enqueue(line);
        }
        catch
        {
            if (counted) System.Threading.Interlocked.Decrement(ref diagQueued);
            System.Threading.Interlocked.Increment(ref diagDropped);
        }
    }

    static void WriteDiagSync(int priority, string module, string text)
    {
        try
        {
            ResolveDiagEnv();
            if (diagLogPath == null) return;
            char lvl = PriorityLevel(priority);
            if ((lvl == 'D' || lvl == 'V') && !diagVerbose) return;
            AppendDiagLine(BuildDiagLine(lvl, module, text));
        }
        catch { }
    }

    static void SaySync(int priority, string text)
    {
        text = Redact(text);
        // Write the diagnostic sink before logcat/hook log so an immediate exit cannot lose it.
        WriteDiagSync(priority, "HOOK", text);
        try { AndroidLog(priority, Tag, text); } catch { }
        string line = "[RimDroid] " + text;
        try { Console.WriteLine(line); Console.Out.Flush(); } catch { }
        try
        {
            string path = HookLogPath();
            if (path == null) return;
            lock (sayGate) File.AppendAllText(path, line + "\n");
        }
        catch { }
    }

    static void OnUnhandledException(object sender, UnhandledExceptionEventArgs e)
    {
        string msg = "UnhandledException (terminating=" + e.IsTerminating + "): " + e.ExceptionObject;
        // Synchronous so the full exception/stack survives an immediate process exit.
        SaySync(e.IsTerminating ? 7 : 6, msg);
    }

    static void OnUnobservedTaskException(object sender, System.Threading.Tasks.UnobservedTaskExceptionEventArgs e)
    {
        Say(6, "UnobservedTaskException: " + e.Exception);
    }

    static string HookLogPath()
    {
        if (!hookLogResolved)
        {
            hookLogResolved = true;
            try
            {
                string env = Environment.GetEnvironmentVariable("RIMDROID_HOOK_LOG");
                hookLogPath = !string.IsNullOrEmpty(env) ? env
                    : Path.Combine(AppContext.BaseDirectory, "dotnet.log");
            }
            catch { hookLogPath = null; }
        }
        return hookLogPath;
    }

    /** To logcat, to the console, and appended to dotnet.log (see HookLogPath). Never throws:
     *  a log that cannot be written must not take the game's startup down with it. */
    static void Say(int priority, string text)
    {
        text = Redact(text);
        Log(priority, text);
        string line = "[RimDroid] " + text;
        try { Console.WriteLine(line); Console.Out.Flush(); } catch { }
        try
        {
            string path = HookLogPath();
            if (path == null) return;
            lock (sayGate) File.AppendAllText(path, line + "\n");
        }
        catch { }
    }

    // ---- assemblies -----------------------------------------------------------------------------

    static Assembly OnAssemblyResolve(object sender, ResolveEventArgs args)
    {
        AssemblyName want;
        try { want = new AssemblyName(args.Name); }
        catch { return null; }
        string name = want.Name;
        if (string.IsNullOrEmpty(name) || name.EndsWith(".resources", StringComparison.OrdinalIgnoreCase)) return null;

        // Another mod's assembly (or a facade made earlier), whatever version was asked for.
        foreach (Assembly loaded in AppDomain.CurrentDomain.GetAssemblies())
        {
            if (!loaded.IsDynamic && string.Equals(loaded.GetName().Name, name, StringComparison.OrdinalIgnoreCase))
                return loaded;
        }

        string target = RedirectTarget(name);
        if (string.IsNullOrEmpty(target)) return null;
        lock (gate)
        {
            Assembly facade;
            if (facades.TryGetValue(name, out facade)) return facade;
            try
            {
                int count;
                byte[] image = BuildFacade(name, want.Version, target, out count);
                facade = AssemblyLoadContext.Default.LoadFromStream(new MemoryStream(image));
                facades[name] = facade;
                Log(4, "assembly " + name + " -> " + target + " (" + count + " types)");
                return facade;
            }
            catch (Exception e)
            {
                Log(6, "assembly " + name + " -> " + target + " failed: " + e);
                return null;
            }
        }
    }

    // First matching rule wins; "Name*" matches by prefix; an empty target means "no redirect".
    static string RedirectTarget(string name)
    {
        foreach (KeyValuePair<string, string> rule in redirects)
        {
            string pattern = rule.Key;
            bool match = pattern.EndsWith("*", StringComparison.Ordinal)
                ? name.StartsWith(pattern.Substring(0, pattern.Length - 1), StringComparison.OrdinalIgnoreCase)
                : string.Equals(name, pattern, StringComparison.OrdinalIgnoreCase);
            if (match) return string.Equals(name, rule.Value, StringComparison.OrdinalIgnoreCase) ? null : rule.Value;
        }
        return null;
    }

    // An assembly called `name` holding nothing but type forwarders to every top-level type of
    // `targetName` (nested types travel with their parent). Loaded under the requested name, it
    // passes the runtime's name check that a plain redirect to UnityStubs would fail.
    static byte[] BuildFacade(string name, Version version, string targetName, out int count)
    {
        Assembly target = Assembly.Load(new AssemblyName(targetName));
        using (PEReader pe = new PEReader(File.OpenRead(target.Location)))
        {
            MetadataReader md = pe.GetMetadataReader();
            MetadataBuilder b = new MetadataBuilder();
            b.AddModule(0, b.GetOrAddString(name + ".dll"), b.GetOrAddGuid(Guid.NewGuid()), default(GuidHandle), default(GuidHandle));
            b.AddAssembly(b.GetOrAddString(name), version ?? new Version(0, 0, 0, 0), default(StringHandle),
                default(BlobHandle), 0, AssemblyHashAlgorithm.None);
            AssemblyDefinition def = md.GetAssemblyDefinition();
            AssemblyReferenceHandle targetRef = b.AddAssemblyReference(b.GetOrAddString(md.GetString(def.Name)),
                def.Version, default(StringHandle), default(BlobHandle), 0, default(BlobHandle));
            b.AddTypeDefinition(0, default(StringHandle), b.GetOrAddString("<Module>"), default(EntityHandle),
                MetadataTokens.FieldDefinitionHandle(1), MetadataTokens.MethodDefinitionHandle(1));
            const TypeAttributes Forwarder = (TypeAttributes)0x00200000;
            HashSet<string> seen = new HashSet<string>(StringComparer.Ordinal);
            count = 0;
            foreach (TypeDefinitionHandle h in md.TypeDefinitions)
            {
                TypeDefinition t = md.GetTypeDefinition(h);
                if (!t.GetDeclaringType().IsNil) continue;
                string ns = md.GetString(t.Namespace), n = md.GetString(t.Name);
                if (n == "<Module>" || !seen.Add(ns + "." + n)) continue;
                b.AddExportedType(Forwarder, b.GetOrAddString(ns), b.GetOrAddString(n), targetRef, 0);
                count++;
            }
            foreach (ExportedTypeHandle h in md.ExportedTypes)
            {
                ExportedType t = md.GetExportedType(h);
                if (t.Implementation.Kind == HandleKind.ExportedType) continue;
                string ns = md.GetString(t.Namespace), n = md.GetString(t.Name);
                if (!seen.Add(ns + "." + n)) continue;
                b.AddExportedType(Forwarder, b.GetOrAddString(ns), b.GetOrAddString(n), targetRef, 0);
                count++;
            }
            ManagedPEBuilder image = new ManagedPEBuilder(PEHeaderBuilder.CreateLibraryHeader(),
                new MetadataRootBuilder(b), new BlobBuilder());
            BlobBuilder blob = new BlobBuilder();
            image.Serialize(blob);
            return blob.ToArray();
        }
    }

    static string ReadRedirects()
    {
        try
        {
            string dir = AppContext.BaseDirectory;
            string config = Path.Combine(dir, "RimWorld.runtimeconfig.json");
            using (JsonDocument doc = JsonDocument.Parse(File.ReadAllText(config)))
            {
                JsonElement props;
                JsonElement value;
                if (doc.RootElement.GetProperty("runtimeOptions").TryGetProperty("configProperties", out props)
                    && props.TryGetProperty("WaylithClr.AssemblyNameRedirects", out value)
                    && value.ValueKind == JsonValueKind.String)
                    return value.GetString();
            }
        }
        catch (Exception e)
        {
            Log(5, "runtimeconfig not read, using the built-in redirects: " + e.Message);
        }
        return DefaultRedirects;
    }

    static List<KeyValuePair<string, string>> ParseRedirects(string text)
    {
        List<KeyValuePair<string, string>> rules = new List<KeyValuePair<string, string>>();
        foreach (string part in text.Split(';'))
        {
            int eq = part.IndexOf('=');
            if (eq <= 0) continue;
            rules.Add(new KeyValuePair<string, string>(part.Substring(0, eq).Trim(), part.Substring(eq + 1).Trim()));
        }
        return rules;
    }

    // ---- native libraries -----------------------------------------------------------------------

    static void OnAssemblyLoad(object sender, AssemblyLoadEventArgs args)
    {
        Assembly a = args.LoadedAssembly;
        if (a.IsDynamic) return;
        string name = a.GetName().Name;
        if (!placingBound && (name == "RimWorld" || name == "Assembly-CSharp")) TryBindPlacing(a);
        if (name == "CameraPlus") { SkipCameraPlusRendering(a); return; }
        if (name == "com.rlabrecque.steamworks.net") { RouteSteam(a); return; }
        if (name != "0Harmony" && !name.StartsWith("MonoMod", StringComparison.Ordinal)) return;
        try
        {
            NativeLibrary.SetDllImportResolver(a, ResolveNative);
            Log(4, name + " " + a.GetName().Version + ": libc -> librdglibc.so");
        }
        catch (Exception e)
        {
            Log(5, name + ": cannot route libc: " + e.Message);
        }
        // WaylithClr.LaxPrivateFieldNames: Harmony finds framework fields by their Mono names too.
        if (name == "0Harmony")
        {
            RimDroidLaxFieldNames.Install(a, Log);
            RimDroidLaxDynamicMethods.Install(a, Log);
            RimDroidLaxCallvirt.Install(a, Log);
            RimDroidSkipRuntimeIL.Install(a, Log);
        }
    }

    // Camera+ draws its colonist markers with shaders from its own Unity asset bundle, generated on the
    // GPU on the first frame of a loaded game; on this engine that frame loses the Vulkan device
    // (Adreno, 2026-10-14: 25 shader pipelines the game never uses otherwise, then VK_ERROR_DEVICE_LOST).
    // Camera+ offers other mods a flag to skip its drawing (markers, label and floating-text filters);
    // its zoom range and camera handling stay. Set once the assembly is in.
    static void SkipCameraPlusRendering(Assembly a)
    {
        try
        {
            Type main = a.GetType("CameraPlus.CameraPlusMain", false);
            FieldInfo flag = main == null ? null : main.GetField("skipCustomRendering", BindingFlags.Public | BindingFlags.Static);
            if (flag == null || flag.FieldType != typeof(bool)) { Log(5, "CameraPlus: no skipCustomRendering flag in this version"); return; }
            flag.SetValue(null, true);
            Log(4, "CameraPlus " + a.GetName().Version + ": custom rendering (markers) skipped");
        }
        catch (Exception e)
        {
            Log(5, "CameraPlus: cannot skip its rendering: " + e.Message);
        }
    }

    // Steamworks.NET P/Invokes "steam_api64" (Windows name, up to 1.7.4995) or "steam_api" (newer
    // builds, 2026-11-11). Our 1.7 stub is libsteam_api64.so; libsteam_api.so in the app is the 1.6
    // native engine's stub, without the newer SteamInternal_SteamAPI_Init, and the game aborted at
    // start with EntryPointNotFoundException. Both names go to the 1.7 stub.
    static IntPtr steam;

    static void RouteSteam(Assembly a)
    {
        try
        {
            NativeLibrary.SetDllImportResolver(a, ResolveSteam);
            Log(4, a.GetName().Name + ": steam_api -> libsteam_api64.so");
        }
        catch (Exception e)
        {
            Log(5, "cannot route steam_api: " + e.Message);
        }
    }

    static IntPtr ResolveSteam(string library, Assembly assembly, DllImportSearchPath? searchPath)
    {
        if (library != "steam_api" && library != "steam_api64") return IntPtr.Zero;
        lock (gate)
        {
            if (steam == IntPtr.Zero && !NativeLibrary.TryLoad("libsteam_api64.so", out steam))
                Log(6, "libsteam_api64.so not found");
            return steam;
        }
    }

    static IntPtr ResolveNative(string library, Assembly assembly, DllImportSearchPath? searchPath)
    {
        if (library != "libc" && library != "libc.so.6" && library != "libdl.so.2") return IntPtr.Zero;
        lock (gate)
        {
            if (glibc != IntPtr.Zero) return glibc;
            string dirs = AppContext.GetData("NATIVE_DLL_SEARCH_DIRECTORIES") as string ?? "";
            foreach (string dir in dirs.Split(Path.PathSeparator))
            {
                string path = Path.Combine(dir, "librdglibc.so");
                if (dir.Length > 0 && File.Exists(path) && NativeLibrary.TryLoad(path, out glibc)) return glibc;
            }
            Log(6, "librdglibc.so not found in " + dirs);
            return IntPtr.Zero;
        }
    }

    // ---- designator placement state (for ClrActivity's touch preview) ---------------------------
    // From the Wishing-Qi fork (2026-11-19), on test.
    //
    // In RimWorld, placing a single building or installing an item (Designator_Place with
    // DraggableDimensions == 0) commits immediately on MouseDown, while previewing its ghost
    // requires moving the cursor with no button pressed (hover). Line/box designators
    // (DraggableDimensions > 0: walls, conduits, floors, zones) instead use DesignationDragger
    // from MouseDown to MouseUp.
    // PollPlacing() runs on the game thread in glfwPollEvents() and returns:
    //   0 = no placement/drag designator active
    //   1 = single-tile Designator_Place (DraggableDimensions == 0): slide hovers ghost, tap places
    //   2 = draggable Designator (DraggableDimensions > 0): slide holds Left Mouse Button to drag line/box
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    delegate int PollPlacingFn();

    [DllImport("glfw", EntryPoint = "rd_set_placing_query")]
    static extern void rd_set_placing_query(PollPlacingFn cb);

    static readonly PollPlacingFn pollPlacingRef = PollPlacing;
    static bool placingBound;
    static Func<object> getCurrentMap;
    static Func<object> getDesignatorManager;
    static MethodInfo selectedDesignatorGetter;
    static MethodInfo selectedStyleGetter;
    static MethodInfo drawStyleGetter;
    static MethodInfo draggableDimsGetter;
    static FieldInfo defNameField;
    static FieldInfo stylesField;
    static FieldInfo dropdownActiveField;
    static Type designatorPlaceType;
    static Type dropdownType;
    static object cachedDm;
    static Func<object> getSelectedDesignator;
    static object cachedDes;
    static int cachedMode;
    static Func<float> getCurUICellSize;
    static FieldInfo lastUIScaleField;
    static MethodInfo mouseCellMethod;
    static FieldInfo intVecXField;
    static FieldInfo intVecZField;

    static void TryBindPlacing(Assembly a)
    {
        if (placingBound || a == null || a.IsDynamic) return;
        string name = a.GetName().Name;
        if (name != "RimWorld" && name != "Assembly-CSharp") return;
        try
        {
            Type find = a.GetType("Verse.Find", false);
            Type dm = a.GetType("Verse.DesignatorManager", false);
            Type desType = a.GetType("Verse.Designator", false);
            Type defType = a.GetType("Verse.Def", false);
            Type catType = a.GetType("Verse.DrawStyleCategoryDef", false);
            Type place = a.GetType("RimWorld.Designator_Place", false);
            Type dropdown = a.GetType("RimWorld.Designator_Dropdown", false);
            if (find == null || dm == null || desType == null || place == null) return;
            MethodInfo mapGet = find.GetProperty("CurrentMap", BindingFlags.Public | BindingFlags.Static)?.GetGetMethod();
            MethodInfo dmGet = find.GetProperty("DesignatorManager", BindingFlags.Public | BindingFlags.Static)?.GetGetMethod();
            MethodInfo selGet = dm.GetProperty("SelectedDesignator", BindingFlags.Public | BindingFlags.Instance)?.GetGetMethod();
            MethodInfo selStyleGet = dm.GetProperty("SelectedStyle", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance)?.GetGetMethod(true);
            // RimWorld 1.6+ uses DrawStyleCategory ("Default" for single-cell buildings, "Walls" /
            // "Conduits" / "Floors" / "Zones" / "Orders" for draggable ones); older builds used DraggableDimensions.
            MethodInfo styleGet = desType.GetProperty("DrawStyleCategory", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance)?.GetGetMethod(true);
            MethodInfo dragGet = desType.GetProperty("DraggableDimensions", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance)?.GetGetMethod(true)
                ?? desType.GetMethod("DraggableDimensions", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance, null, Type.EmptyTypes, null);
            if (mapGet == null || dmGet == null || selGet == null) return;
            getCurrentMap = (Func<object>)Delegate.CreateDelegate(typeof(Func<object>), mapGet);
            getDesignatorManager = (Func<object>)Delegate.CreateDelegate(typeof(Func<object>), dmGet);
            selectedDesignatorGetter = selGet;
            selectedStyleGetter = selStyleGet;
            drawStyleGetter = styleGet;
            draggableDimsGetter = dragGet;
            defNameField = defType?.GetField("defName", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance);
            stylesField = catType?.GetField("styles", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance);
            dropdownType = dropdown;
            dropdownActiveField = dropdown?.GetField("activeDesignator", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance);
            designatorPlaceType = place;
            try
            {
                Type uiType = a.GetType("Verse.UI", false);
                Type iv3Type = a.GetType("Verse.IntVec3", false);
                MethodInfo cellSz = uiType?.GetMethod("CurUICellSize", BindingFlags.Public | BindingFlags.Static, null, Type.EmptyTypes, null);
                if (cellSz != null && cellSz.ReturnType == typeof(float))
                    getCurUICellSize = (Func<float>)Delegate.CreateDelegate(typeof(Func<float>), cellSz);
                lastUIScaleField = uiType?.GetField("lastUIScale", BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static);
                mouseCellMethod = uiType?.GetMethod("MouseCell", BindingFlags.Public | BindingFlags.Static, null, Type.EmptyTypes, null);
                intVecXField = iv3Type?.GetField("x", BindingFlags.Public | BindingFlags.Instance);
                intVecZField = iv3Type?.GetField("z", BindingFlags.Public | BindingFlags.Instance);
            }
            catch { }
            placingBound = true;
            Log(4, "designator placement query bound (" + name + ", drawStyle=" + (styleGet != null) + ")");
        }
        catch (Exception e)
        {
            Log(5, "cannot bind designator placement query: " + e.Message);
        }
    }

    static bool IsSingleCellName(string name)
    {
        return string.IsNullOrEmpty(name)
            || string.Equals(name, "Default", StringComparison.OrdinalIgnoreCase)
            || string.Equals(name, "SingleCell", StringComparison.OrdinalIgnoreCase)
            || string.Equals(name, "Single", StringComparison.OrdinalIgnoreCase);
    }

    static string GetDefName(object def)
    {
        if (def == null) return null;
        try
        {
            if (defNameField != null)
            {
                string n = defNameField.GetValue(def) as string;
                if (n != null) return n;
            }
            return def.ToString();
        }
        catch
        {
            return null;
        }
    }

    static int ClassifyDesignator(object dm, object des)
    {
        if (des == null) return 0;
        try
        {
            if (dropdownType != null && dropdownActiveField != null && dropdownType.IsInstanceOfType(des))
            {
                object inner = dropdownActiveField.GetValue(des);
                if (inner != null) des = inner;
            }
        }
        catch { }

        string catName = null;
        try
        {
            if (drawStyleGetter != null)
            {
                object cat = drawStyleGetter.Invoke(des, null);
                if (cat != null)
                {
                    catName = GetDefName(cat);
                    if (!IsSingleCellName(catName))
                    {
                        bool onlySingle = false;
                        if (stylesField != null && stylesField.GetValue(cat) is System.Collections.IList list)
                        {
                            if (list.Count == 0) onlySingle = true;
                            else if (list.Count == 1 && IsSingleCellName(GetDefName(list[0]))) onlySingle = true;
                        }
                        if (!onlySingle)
                        {
                            if (selectedStyleGetter != null && dm != null)
                            {
                                object curStyle = selectedStyleGetter.Invoke(dm, null);
                                if (curStyle != null && IsSingleCellName(GetDefName(curStyle)))
                                    return designatorPlaceType.IsInstanceOfType(des) ? 1 : 0;
                            }
                            return 2;
                        }
                    }
                }
            }
        }
        catch { }

        try
        {
            if (draggableDimsGetter != null && Convert.ToInt32(draggableDimsGetter.Invoke(des, null)) > 0)
                return 2;
        }
        catch { }

        return designatorPlaceType.IsInstanceOfType(des) ? 1 : 0;
    }

    static int PollPlacing()
    {
        if (!placingBound) return 0;
        try
        {
            if (getCurrentMap() == null) return 0;
            object dm = getDesignatorManager();
            if (dm == null) return 0;
            if (!object.ReferenceEquals(dm, cachedDm))
            {
                cachedDm = dm;
                getSelectedDesignator = (Func<object>)Delegate.CreateDelegate(typeof(Func<object>), dm, selectedDesignatorGetter);
            }
            object des = getSelectedDesignator();
            if (des == null) { cachedDes = null; cachedMode = 0; return 0; }
            try
            {
                if (dropdownType != null && dropdownActiveField != null && dropdownType.IsInstanceOfType(des))
                {
                    object inner = dropdownActiveField.GetValue(des);
                    if (inner != null) des = inner;
                }
            }
            catch { }
            if (!object.ReferenceEquals(des, cachedDes))
            {
                cachedDes = des;
                cachedMode = ClassifyDesignator(dm, des);
            }
            if (cachedMode == 1)
            {
                int cellPx = 32, cx = 0, cz = 0;
                try
                {
                    if (getCurUICellSize != null)
                    {
                        float uiCell = getCurUICellSize();
                        float scale = lastUIScaleField != null ? Convert.ToSingle(lastUIScaleField.GetValue(null)) : 1f;
                        int px = (int)Math.Round(uiCell * (scale > 0f ? scale : 1f));
                        cellPx = px < 4 ? 4 : (px > 255 ? 255 : px);
                    }
                    if (mouseCellMethod != null && intVecXField != null && intVecZField != null)
                    {
                        object cell = mouseCellMethod.Invoke(null, null);
                        if (cell != null)
                        {
                            cx = Convert.ToInt32(intVecXField.GetValue(cell)) & 0x7FF;
                            cz = Convert.ToInt32(intVecZField.GetValue(cell)) & 0x7FF;
                        }
                    }
                }
                catch { }
                return 1 | (cellPx << 2) | (cx << 10) | (cz << 21);
            }
            return cachedMode;
        }
        catch
        {
            return 0;
        }
    }

    // ---- log ------------------------------------------------------------------------------------

    [DllImport("log", EntryPoint = "__android_log_write")]
    static extern int AndroidLog(int priority, string tag, string text);

    // 4 info, 5 warning, 6 error (android/log.h)
    static void Log(int priority, string text)
    {
        text = Redact(text);
        try { AndroidLog(priority, Tag, text); }
        catch { }
        WriteDiag(priority, "HOOK", text);
    }
}
