// 媒体层 C ABI 的第二语言消费者：#144 ABI 稳定性证明。
// 只用 P/Invoke（无 C++/CLI、无包装库），字符串按 UTF-8 手工编组——
// 因为 .NET Framework 默认 P/Invoke 字符串是 ANSI，不能证明 UTF-8 契约。
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

internal static class MediaDemo
{
    private const string Dll = "mnp_media";

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_version")]
    private static extern int Version();

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_create")]
    private static extern IntPtr Create();

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_destroy")]
    private static extern void Destroy(IntPtr list);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_add")]
    private static extern int Add(IntPtr list, IntPtr url);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_count")]
    private static extern int Count(IntPtr list);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_get")]
    private static extern int Get(IntPtr list, int index, byte[] buf, UIntPtr cap);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_current")]
    private static extern int Current(IntPtr list);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_set_current")]
    private static extern int SetCurrent(IntPtr list, int index);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_next")]
    private static extern int Next(IntPtr list);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_prev")]
    private static extern int Prev(IntPtr list);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_set_position")]
    private static extern int SetPosition(IntPtr list, double seconds);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_position")]
    private static extern double Position(IntPtr list);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_save")]
    private static extern int Save(IntPtr list, IntPtr path);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_load")]
    private static extern int Load(IntPtr list, IntPtr path);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int PlayFn(IntPtr user, IntPtr url);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_coordinator_create")]
    private static extern IntPtr CoordinatorCreate(IntPtr list, PlayFn play, IntPtr user);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_coordinator_destroy")]
    private static extern void CoordinatorDestroy(IntPtr coord);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_coordinator_play_current")]
    private static extern int CoordinatorPlayCurrent(IntPtr coord);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_coordinator_next")]
    private static extern int CoordinatorNext(IntPtr coord);

    [DllImport(Dll, CallingConvention = CallingConvention.Cdecl, EntryPoint = "mnp_media_coordinator_on_eof")]
    private static extern int CoordinatorOnEof(IntPtr coord);

    private static int _pass;
    private static int _fail;
    private static string _lastPlayed = "";
    private static readonly PlayFn PlayCallback = OnPlay;  // 委托必须全程保活

    private static int OnPlay(IntPtr user, IntPtr url)
    {
        _lastPlayed = FromUtf8(url);
        return 0;
    }

    private static void Check(string name, bool ok)
    {
        if (ok) { _pass++; Console.WriteLine("PASS " + name); }
        else { _fail++; Console.WriteLine("FAIL " + name); }
    }

    private static IntPtr ToUtf8(string s)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(s);
        IntPtr p = Marshal.AllocHGlobal(bytes.Length + 1);
        Marshal.Copy(bytes, 0, p, bytes.Length);
        Marshal.WriteByte(p, bytes.Length, 0);
        return p;
    }

    private static string FromUtf8(IntPtr p)
    {
        int len = 0;
        while (Marshal.ReadByte(p, len) != 0) len++;
        byte[] bytes = new byte[len];
        Marshal.Copy(p, bytes, 0, len);
        return Encoding.UTF8.GetString(bytes);
    }

    private static string GetUrl(IntPtr list, int index)
    {
        byte[] buf = new byte[4096];
        int n = Get(list, index, buf, new UIntPtr((ulong)buf.Length));
        if (n < 0) return null;
        return Encoding.UTF8.GetString(buf, 0, n);
    }

    private static int AddUtf8(IntPtr list, string url)
    {
        IntPtr p = ToUtf8(url);
        try { return Add(list, p); }
        finally { Marshal.FreeHGlobal(p); }
    }

    private static int SaveUtf8(IntPtr list, string path)
    {
        IntPtr p = ToUtf8(path);
        try { return Save(list, p); }
        finally { Marshal.FreeHGlobal(p); }
    }

    private static int LoadUtf8(IntPtr list, string path)
    {
        IntPtr p = ToUtf8(path);
        try { return Load(list, p); }
        finally { Marshal.FreeHGlobal(p); }
    }

    public static int Main()
    {
        string cn = "C:/\u5A92\u4F53/\u7B2C\u4E00 \u9996.mkv";
        string state = Path.Combine(Path.GetTempPath(), "mnp_media_csharp.state");
        IntPtr list = Create();
        Check("create", list != IntPtr.Zero);
        Check("abi_version", Version() == 1);

        Check("add_utf8", AddUtf8(list, cn) == 0);
        Check("add_b", AddUtf8(list, "C:/media/b.mkv") == 1);
        Check("add_c", AddUtf8(list, "C:/media/c.mkv") == 2);
        Check("count", Count(list) == 3);
        Check("get_utf8", GetUrl(list, 0) == cn);
        Check("current_initial", Current(list) == -1);
        Check("next_first", Next(list) == 0);
        Check("next_second", Next(list) == 1);
        Check("prev_first", Prev(list) == 0);

        IntPtr coord = CoordinatorCreate(list, PlayCallback, IntPtr.Zero);
        Check("coord_create", coord != IntPtr.Zero);
        Check("coord_play_current", CoordinatorPlayCurrent(coord) == 0 && _lastPlayed == cn);
        Check("coord_next", CoordinatorNext(coord) == 1 && _lastPlayed == "C:/media/b.mkv");
        Check("coord_eof", CoordinatorOnEof(coord) == 1 && _lastPlayed == "C:/media/c.mkv");
        Check("coord_eof_end", CoordinatorOnEof(coord) == 0);
        CoordinatorDestroy(coord);
        GC.KeepAlive(PlayCallback);

        Check("set_current", SetCurrent(list, 1) == 0);
        Check("set_position", SetPosition(list, 9.5) == 0);
        Check("save", SaveUtf8(list, state) == 0);
        IntPtr loaded = Create();
        Check("load", LoadUtf8(loaded, state) == 0);
        Check("load_count", Count(loaded) == 3);
        Check("load_current", Current(loaded) == 1);
        Check("load_position", Math.Abs(Position(loaded) - 9.5) < 1e-6);
        Check("load_url", GetUrl(loaded, 1) == "C:/media/b.mkv");

        Destroy(loaded);
        Destroy(list);
        try { File.Delete(state); } catch (IOException) { }

        Console.WriteLine("RESULT pass={0} fail={1} -> {2}",
                          _pass, _fail, _fail == 0 ? "PASS" : "FAIL");
        return _fail == 0 ? 0 : 1;
    }
}
