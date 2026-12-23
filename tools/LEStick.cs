using System;
using System.Runtime.InteropServices;
using System.Text;

public class LEStick
{
    public delegate bool EnumProc(IntPtr h, IntPtr l);

    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, IntPtr extra);
    [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, uint d, IntPtr e);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);

    public struct RECT { public int L, T, R, B; }

    public static void Down(byte vk) { keybd_event(vk, 0, 0, IntPtr.Zero); }
    public static void Up(byte vk) { keybd_event(vk, 0, 2, IntPtr.Zero); }

    public static void Tap(byte vk)
    {
        Down(vk);
        System.Threading.Thread.Sleep(60);
        Up(vk);
        System.Threading.Thread.Sleep(120);
    }

    public static object FindWindow(int pid, string titleLike)
    {
        var found = new System.Collections.Generic.List<object>();
        EnumProc cb = delegate(IntPtr h, IntPtr l)
        {
            uint owner;
            GetWindowThreadProcessId(h, out owner);
            if (owner == (uint)pid && IsWindowVisible(h))
            {
                var sb = new StringBuilder(256);
                GetWindowTextW(h, sb, 256);
                RECT r, c;
                GetWindowRect(h, out r);
                GetClientRect(h, out c);
                found.Add(new WinInfo
                {
                    H = h,
                    L = r.L,
                    T = r.T,
                    W = r.R - r.L,
                    Ht = r.B - r.T,
                    CW = c.R,
                    CH = c.B,
                    Title = sb.ToString()
                });
            }
            return true;
        };
        EnumWindows(cb, IntPtr.Zero);

        foreach (WinInfo w in found)
        {
            if (w.Title.IndexOf(titleLike, StringComparison.OrdinalIgnoreCase) >= 0)
                return w;
        }
        return null;
    }

    public class WinInfo
    {
        public IntPtr H;
        public int L, T, W, Ht, CW, CH;
        public string Title;
    }
}
