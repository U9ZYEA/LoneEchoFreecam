using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Windows.Graphics;
using Windows.Storage.Pickers;
using WinRT.Interop;

namespace LEFreecamGUI;

public sealed partial class MainWindow : Window
{
    private const string VdStreamer =
        @"C:\Program Files\Virtual Desktop Streamer\VirtualDesktop.Streamer.exe";

    private const string DefaultGameExe =
        @"C:\Games\Lone Echo\bin\win7\loneecho.exe";

    // Runtime dropdown. No headset is first and the default: LENullOvr.dll is a full
    // Oculus runtime with the freecam built in, LEOvrRedirect.dll swaps it in before the
    // engine's first instruction, LEEarlyLaunch.exe owns the suspended start.
    private const int kRuntimeNullHmd = 0;
    private const int kRuntimeVirtualDesktop = 1;
    private const int kRuntimeDirect = 2;

    private const string EarlyLaunchExe = "LEEarlyLaunch.exe";
    private const string RedirectDll = "LEOvrRedirect.dll";
    private const string NullOvrDll = "LENullOvr.dll";

    private static readonly string[] FailTerms =
    {
        "Failed to initialize OVR library",
        "No HMD attached",
        "ovrError_NoHmd",
        "Failed to create OVR session",
        "Failed to initialize OVR",
    };

    private bool _busy;

    public MainWindow()
    {
        InitializeComponent();
        Title = "LEFreecam";

        var hwnd = WindowNative.GetWindowHandle(this);
        var appWindow = AppWindow.GetFromWindowId(
            Microsoft.UI.Win32Interop.GetWindowIdFromWindow(hwnd));
        appWindow.Resize(new SizeInt32(720, 620));

        RuntimeBox.Items.Add("No headset (null HMD mirror)");
        RuntimeBox.Items.Add("Virtual Desktop (streamer)");
        RuntimeBox.Items.Add("Direct (Meta / Oculus default)");
        RuntimeBox.SelectedIndex = kRuntimeNullHmd;

        GameExeBox.Text = File.Exists(DefaultGameExe) ? DefaultGameExe : "";
        DllBox.Text = Path.Combine(AppContext.BaseDirectory, "LEFreecam.dll");
    }

    // ------------------------------------------------------------- UI events

    private async void OnBrowseGame(object sender, RoutedEventArgs e)
    {
        try
        {
            var picker = new FileOpenPicker();
            InitializeWithWindow.Initialize(picker, WindowNative.GetWindowHandle(this));
            picker.SuggestedStartLocation = PickerLocationId.ComputerFolder;
            picker.FileTypeFilter.Add(".exe");
            picker.FileTypeFilter.Add("*");
            var file = await picker.PickSingleFileAsync();
            if (file != null)
            {
                GameExeBox.Text = file.Path;
            }
        }
        catch (Exception ex)
        {
            AppendLog("file dialog failed: " + ex.Message);
        }
    }

    private async void OnLaunchClick(object sender, RoutedEventArgs e)
    {
        await StartJobAsync(launch: true);
    }

    private async void OnInjectClick(object sender, RoutedEventArgs e)
    {
        await StartJobAsync(launch: false);
    }

    private async Task StartJobAsync(bool launch)
    {
        if (_busy)
        {
            return;
        }

        var gameExe = GameExeBox.Text.Trim().Trim('"');
        var dll = DllBox.Text.Trim().Trim('"');

        var selection = RuntimeBox.SelectedIndex;
        var runtime = selection is kRuntimeNullHmd or kRuntimeVirtualDesktop or kRuntimeDirect
            ? selection
            : kRuntimeNullHmd;

        if (!File.Exists(gameExe))
        {
            AppendLog("game exe not found: " + gameExe);
            StatusText.Text = "Game exe not found";
            return;
        }
        if (runtime == kRuntimeNullHmd)
        {
            if (!launch)
            {
                AppendLog("no-headset mode needs Launch + Inject: the freecam is inside "
                          + NullOvrDll + ", so the game must start through the redirect");
                StatusText.Text = "Press Launch + Inject";
                return;
            }
        }
        else if (!File.Exists(dll))
        {
            AppendLog("mod DLL not found: " + dll);
            StatusText.Text = "Mod DLL not found";
            return;
        }

        SetBusy(true);
        try
        {
            await Task.Run(() => Worker(gameExe, dll, launch, runtime));
        }
        finally
        {
            SetBusy(false);
        }
    }

    private void SetBusy(bool busy)
    {
        _busy = busy;
        LaunchButton.IsEnabled = !busy;
        InjectButton.IsEnabled = !busy;
        BrowseGameButton.IsEnabled = !busy;
        RuntimeBox.IsEnabled = !busy;
    }

    private void AppendLog(string line)
    {
        LogBox.Text += line + "\r\n";
        LogBox.SelectionStart = LogBox.Text.Length;
    }

    private void PostLog(string line) => DispatcherQueue.TryEnqueue(() => AppendLog(line));

    private void PostStatus(string text) => DispatcherQueue.TryEnqueue(() => StatusText.Text = text);

    // ---------------------------------------------------------------- worker

    private void Worker(string gameExe, string dll, bool launch, int runtime)
    {
        const string exeName = "loneecho";

        if (runtime == kRuntimeNullHmd)
        {
            WorkerNullHmd(gameExe);
            return;
        }

        if (launch)
        {
            var logDir = Path.Combine(GameRootOf(gameExe), "_local", "r14logs");
            var pid = FindProcess(exeName);
            var baseline = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

            if (pid == 0)
            {
                baseline = ListLogs(logDir);
                PostStatus("Launching Lone Echo...");
                if (!StartGame(gameExe, runtime, out var detail))
                {
                    PostLog(detail);
                    PostStatus("Launch failed");
                    return;
                }
                PostLog(detail);

                var spawn = Stopwatch.StartNew();
                while (pid == 0 && spawn.Elapsed.TotalSeconds < 90)
                {
                    Thread.Sleep(500);
                    pid = FindProcess(exeName);
                }
                if (pid == 0)
                {
                    PostLog("loneecho.exe never appeared -- is the VR runtime streaming?");
                    PostStatus("Game did not start");
                    return;
                }
            }
            else
            {
                PostLog($"Lone Echo already running (pid {pid})");
            }

            PostStatus("Waiting for VR session...");
            var live = false;
            var failed = false;
            var verdict = Stopwatch.StartNew();
            while (verdict.Elapsed.TotalSeconds < 60)
            {
                var logFile = NewestNewLog(logDir, baseline);
                if (logFile != null)
                {
                    var text = ReadText(logFile);
                    if (text.Contains("Successfully initialized OVR session"))
                    {
                        live = true;
                        break;
                    }
                    if (FailTerms.Any(t => text.Contains(t)))
                    {
                        failed = true;
                        break;
                    }
                }
                Thread.Sleep(400);
            }

            if (!live)
            {
                PostLog(failed
                    ? "engine log: the runtime did not hand over a headset"
                    : "engine log: no VR session verdict within 60 s");
                PostStatus("VR session not live");
                return;
            }
            PostLog("VR session live");
        }

        var proc = FindProcess(exeName);
        var wait = Stopwatch.StartNew();
        var waitLimit = launch ? 5 : 60;
        while (proc == 0 && wait.Elapsed.TotalSeconds < waitLimit)
        {
            Thread.Sleep(500);
            proc = FindProcess(exeName);
        }
        if (proc == 0)
        {
            PostLog("loneecho.exe is not running");
            PostStatus("Game not running");
            return;
        }

        PostStatus("Injecting...");
        PostLog($"injecting into pid {proc}");
        if (!Inject(proc, dll, out var error))
        {
            PostLog("injection failed: " + error);
            PostStatus("Injection failed");
            return;
        }
        PostLog("injected");

        Thread.Sleep(1200);
        var modLog = Path.Combine(Path.GetDirectoryName(dll) ?? "", "LEFreecam.log");
        PostLog(File.Exists(modLog)
            ? "LEFreecam.log written beside LEFreecam.dll"
            : "injected, but no LEFreecam.log yet (give it a second)");

        PostStatus("Injected -- Insert toggles the freecam");
    }

    // Starts the game suspended, injects the runtime redirect before the engine's first
    // instruction, and lets LENullOvr.dll -- a full Oculus runtime with the freecam
    // inside it -- stand in for a headset. The null runtime mirrors the left eye to a
    // desktop window, so the game runs flat on the monitor with no VR hardware at all.
    private void WorkerNullHmd(string gameExe)
    {
        const string exeName = "loneecho";
        var toolDir = AppContext.BaseDirectory;
        var early = Path.Combine(toolDir, EarlyLaunchExe);
        var redirect = Path.Combine(toolDir, RedirectDll);
        var nullOvr = Path.Combine(toolDir, NullOvrDll);

        var missing = new List<string>();
        foreach (var (label, path) in new[]
                 {
                     (EarlyLaunchExe, early),
                     (RedirectDll, redirect),
                     (NullOvrDll, nullOvr),
                 })
        {
            if (!File.Exists(path))
            {
                missing.Add(label);
                PostLog($"missing next to LEFreecamGUI.exe: {label}");
            }
        }
        if (missing.Count > 0)
        {
            PostStatus("Null HMD files missing");
            return;
        }

        var running = FindProcess(exeName);
        if (running != 0)
        {
            PostLog($"Lone Echo already running (pid {running}) -- close it first; the "
                    + "redirect has to be in place before the engine starts");
            PostStatus("Game already running");
            return;
        }

        var logDir = Path.Combine(GameRootOf(gameExe), "_local", "r14logs");
        var baseline = ListLogs(logDir);

        PostStatus("Launching headless (null HMD)...");
        if (!StartEarlyLaunch(early, redirect, gameExe, toolDir, out var detail))
        {
            PostLog(detail);
            PostStatus("Launch failed");
            return;
        }
        PostLog(detail);

        var proc = 0;
        var spawn = Stopwatch.StartNew();
        while (proc == 0 && spawn.Elapsed.TotalSeconds < 90)
        {
            Thread.Sleep(500);
            proc = FindProcess(exeName);
        }
        if (proc == 0)
        {
            PostLog("loneecho.exe never appeared");
            PostStatus("Game did not start");
            return;
        }
        PostLog($"Lone Echo running (pid {proc})");

        PostStatus("Waiting for OVR session...");
        var live = false;
        var failed = false;
        var verdict = Stopwatch.StartNew();
        while (verdict.Elapsed.TotalSeconds < 60)
        {
            var logFile = NewestNewLog(logDir, baseline);
            if (logFile != null)
            {
                var text = ReadText(logFile);
                if (text.Contains("Successfully initialized OVR session"))
                {
                    live = true;
                    break;
                }
                if (FailTerms.Any(t => text.Contains(t)))
                {
                    failed = true;
                    break;
                }
            }
            Thread.Sleep(400);
        }

        if (!live)
        {
            PostLog(failed
                ? "engine log: the null runtime did not come up"
                : "engine log: no OVR session verdict within 60 s");
            PostStatus("OVR session not live");
            return;
        }
        PostLog("OVR session live (null HMD -- freecam is built into LENullOvr.dll)");
        PostLog("desktop mirror window: Lone Echo - null HMD");

        Thread.Sleep(1200);
        var modLog = Path.Combine(toolDir, "LENullOvr.log");
        PostLog(File.Exists(modLog)
            ? "LENullOvr.log written beside LENullOvr.dll"
            : "session live, but no LENullOvr.log yet (give it a second)");

        PostStatus("Headless freecam live -- Insert toggles the freecam");
    }

    private static bool StartEarlyLaunch(string earlyLaunch, string redirect, string gameExe,
                                         string toolDir, out string detail)
    {
        try
        {
            Process.Start(new ProcessStartInfo
            {
                FileName = earlyLaunch,
                Arguments = $"\"{redirect}\" \"{gameExe}\"",
                WorkingDirectory = toolDir,
                UseShellExecute = false,
                CreateNoWindow = true,
            });
        }
        catch (Exception ex)
        {
            detail = "null HMD launcher failed: " + ex.Message;
            return false;
        }
        detail = $"null HMD launcher started ({EarlyLaunchExe} -> {RedirectDll} -> {NullOvrDll})";
        return true;
    }

    private static string GameRootOf(string exePath)
    {
        // <root>\bin\win7\loneecho.exe -> <root>
        var dir = Path.GetDirectoryName(exePath) ?? "";
        dir = Path.GetDirectoryName(dir) ?? "";
        dir = Path.GetDirectoryName(dir) ?? "";
        return dir;
    }

    private static bool StartGame(string gameExe, int runtime, out string detail)
    {
        var gameDir = Path.GetDirectoryName(gameExe) ?? "";
        try
        {
            if (runtime == kRuntimeVirtualDesktop)
            {
                if (!File.Exists(VdStreamer))
                {
                    detail = "Virtual Desktop Streamer not found at " + VdStreamer;
                    return false;
                }
                Process.Start(new ProcessStartInfo
                {
                    FileName = VdStreamer,
                    Arguments = $"\"{gameExe}\"",
                    WorkingDirectory = gameDir,
                    UseShellExecute = true,
                });
                detail = "launched through Virtual Desktop";
                return true;
            }

            Process.Start(new ProcessStartInfo
            {
                FileName = gameExe,
                WorkingDirectory = gameDir,
                UseShellExecute = false,
            });
            detail = "launched directly";
            return true;
        }
        catch (Exception ex)
        {
            detail = "launch failed: " + ex.Message;
            return false;
        }
    }

    private static int FindProcess(string exeName)
    {
        try
        {
            var processes = Process.GetProcessesByName(exeName);
            if (processes.Length == 0)
            {
                return 0;
            }
            var pid = processes[0].Id;
            foreach (var p in processes)
            {
                p.Dispose();
            }
            return pid;
        }
        catch
        {
            return 0;
        }
    }

    // -------------------------------------------------------------- engine log

    private static HashSet<string> ListLogs(string logDir)
    {
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        if (!Directory.Exists(logDir))
        {
            return names;
        }
        try
        {
            foreach (var file in Directory.EnumerateFiles(logDir, "*.log"))
            {
                names.Add(Path.GetFileName(file));
            }
        }
        catch
        {
            // directory vanished mid-scan: treat as empty
        }
        return names;
    }

    private static string? NewestNewLog(string logDir, HashSet<string> baseline)
    {
        if (!Directory.Exists(logDir))
        {
            return null;
        }
        string? best = null;
        var bestTime = DateTime.MinValue;
        try
        {
            foreach (var file in Directory.EnumerateFiles(logDir, "*.log"))
            {
                if (baseline.Contains(Path.GetFileName(file)))
                {
                    continue;
                }
                var time = File.GetLastWriteTimeUtc(file);
                if (best == null || time > bestTime)
                {
                    best = file;
                    bestTime = time;
                }
            }
        }
        catch
        {
            // engine may rotate logs; just retry on the next tick
        }
        return best;
    }

    private static string ReadText(string path)
    {
        try
        {
            using var stream = new FileStream(path, FileMode.Open, FileAccess.Read,
                                              FileShare.ReadWrite | FileShare.Delete);
            using var reader = new StreamReader(stream);
            return reader.ReadToEnd();
        }
        catch
        {
            return "";
        }
    }

    // ---------------------------------------------------------------- inject

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr OpenProcess(uint access, bool inheritHandle, int processId);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr VirtualAllocEx(IntPtr process, IntPtr address, IntPtr size,
                                                uint allocationType, uint protect);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool WriteProcessMemory(IntPtr process, IntPtr address,
                                                  byte[] buffer, IntPtr size, out IntPtr written);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr CreateRemoteThread(IntPtr process, IntPtr attributes,
                                                    IntPtr stackSize, IntPtr start,
                                                    IntPtr parameter, uint flags, out int threadId);

    [DllImport("kernel32.dll")]
    private static extern uint WaitForSingleObject(IntPtr handle, uint milliseconds);

    [DllImport("kernel32.dll")]
    private static extern bool GetExitCodeThread(IntPtr thread, out uint exitCode);

    [DllImport("kernel32.dll")]
    private static extern bool VirtualFreeEx(IntPtr process, IntPtr address, IntPtr size, uint freeType);

    [DllImport("kernel32.dll")]
    private static extern bool CloseHandle(IntPtr handle);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr GetModuleHandleW(string moduleName);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi)]
    private static extern IntPtr GetProcAddress(IntPtr module, string procName);

    private static bool Inject(int pid, string dllPath, out string error)
    {
        const uint access = 0x0002 | 0x0008 | 0x0010 | 0x0020 | 0x0400;
        const uint memCommitReserve = 0x3000;
        const uint pageReadWrite = 0x04;
        const uint memRelease = 0x8000;

        error = "";
        var process = OpenProcess(access, false, pid);
        if (process == IntPtr.Zero)
        {
            error = $"OpenProcess failed: {Marshal.GetLastWin32Error()}";
            return false;
        }

        var remote = IntPtr.Zero;
        try
        {
            var bytes = Encoding.Unicode.GetBytes(dllPath + "\0");
            remote = VirtualAllocEx(process, IntPtr.Zero, (IntPtr)bytes.Length, memCommitReserve, pageReadWrite);
            if (remote == IntPtr.Zero)
            {
                error = $"VirtualAllocEx failed: {Marshal.GetLastWin32Error()}";
                return false;
            }

            if (!WriteProcessMemory(process, remote, bytes, (IntPtr)bytes.Length, out _))
            {
                error = $"WriteProcessMemory failed: {Marshal.GetLastWin32Error()}";
                return false;
            }

            var kernel = GetModuleHandleW("kernel32.dll");
            var loadLibrary = GetProcAddress(kernel, "LoadLibraryW");
            if (loadLibrary == IntPtr.Zero)
            {
                error = "LoadLibraryW not found";
                return false;
            }

            var thread = CreateRemoteThread(process, IntPtr.Zero, IntPtr.Zero, loadLibrary, remote, 0, out _);
            if (thread == IntPtr.Zero)
            {
                error = $"CreateRemoteThread failed: {Marshal.GetLastWin32Error()}";
                return false;
            }

            WaitForSingleObject(thread, 10000);
            GetExitCodeThread(thread, out var exitCode);
            CloseHandle(thread);

            if (exitCode == 0)
            {
                error = "LoadLibraryW returned NULL inside the game";
                return false;
            }
            return true;
        }
        finally
        {
            if (remote != IntPtr.Zero)
            {
                VirtualFreeEx(process, remote, IntPtr.Zero, memRelease);
            }
            CloseHandle(process);
        }
    }
}
