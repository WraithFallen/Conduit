using System.Diagnostics;
using System.IO.Compression;
using System.Runtime.InteropServices;

namespace Conduit.Tools;

// Captures the SkyrimSE window without needing focus: PrintWindow(PW_CLIENTONLY | PW_RENDERFULLCONTENT) into a DIB,
// written as PNG. Lets take_screenshot work while another app is in front (the game needs bAlwaysActive=1 to keep
// rendering unfocused). BEST EFFORT: PrintWindow returns what DWM holds for the window; it cannot prove the pixels are
// from the newest frame, so a hung game can yield its last drawn frame.
internal static class WindowCapture
{
    // 8K is far beyond any real client area; anything larger is treated as a bad window, not captured
    private const long MaxPixels = 7680L * 4320L;

    public static (string path, int w, int h)? TryCapture(string dir, out string error)
    {
        error = "";
        var hwnd = FindSkyrimWindow(out error);
        if (hwnd == IntPtr.Zero) return null;

        // Skyrim is DPI-aware (HIGHDPIAWARE); without matching awareness the rect comes back scaled and cropped
        var oldCtx = SetThreadDpiAwarenessContext(new IntPtr(-4));
        try
        {
            if (!GetClientRect(hwnd, out var rc)) { error = "GetClientRect failed"; return null; }
            int w = rc.Right - rc.Left, h = rc.Bottom - rc.Top;
            if (w <= 0 || h <= 0) { error = $"empty client area {w}x{h}"; return null; }
            if ((long)w * h > MaxPixels) { error = $"client area {w}x{h} exceeds the capture limit"; return null; }

            // allocate before any handle is taken, so an allocation failure leaks nothing
            byte[] bgra = new byte[checked(w * h * 4)];

            IntPtr wdc = IntPtr.Zero, mdc = IntPtr.Zero, bmp = IntPtr.Zero, old = IntPtr.Zero;
            try
            {
                wdc = GetWindowDC(hwnd);
                if (wdc == IntPtr.Zero) { error = "GetWindowDC failed"; return null; }
                mdc = CreateCompatibleDC(wdc);
                if (mdc == IntPtr.Zero) { error = "CreateCompatibleDC failed"; return null; }
                bmp = CreateCompatibleBitmap(wdc, w, h);
                if (bmp == IntPtr.Zero) { error = "CreateCompatibleBitmap failed"; return null; }
                old = SelectObject(mdc, bmp);
                if (!PrintWindow(hwnd, mdc, 3)) { error = "PrintWindow failed"; return null; }
                SelectObject(mdc, old);   // a bitmap must not be selected into a DC while GetDIBits reads it
                old = IntPtr.Zero;
                var bi = new BITMAPINFOHEADER
                {
                    biSize = (uint)Marshal.SizeOf<BITMAPINFOHEADER>(), biWidth = w, biHeight = -h, // top-down
                    biPlanes = 1, biBitCount = 32, biCompression = 0
                };
                if (GetDIBits(mdc, bmp, 0, (uint)h, bgra, ref bi, 0) != h) { error = "GetDIBits failed"; return null; }
            }
            finally
            {
                if (old != IntPtr.Zero && mdc != IntPtr.Zero) SelectObject(mdc, old);
                if (bmp != IntPtr.Zero) DeleteObject(bmp);
                if (mdc != IntPtr.Zero) DeleteDC(mdc);
                if (wdc != IntPtr.Zero) ReleaseDC(hwnd, wdc);
            }

            // a capture that is one flat colour is DWM handing back nothing (e.g. an occluded exclusive-fullscreen
            // surface); a genuinely uniform frame (a black loading screen) is rejected too, which is the safe side
            bool flat = true;
            for (int i = 4; i < bgra.Length && flat; i += 4 * 97)
                if (bgra[i] != bgra[0] || bgra[i + 1] != bgra[1] || bgra[i + 2] != bgra[2]) flat = false;
            if (flat) { error = "capture is a single flat colour (nothing rendered to DWM)"; return null; }

            // unique name, written to a temp sibling and published only after a complete write
            string path;
            int n = 0;
            do path = Path.Combine(dir, $"ConduitShot_{DateTime.Now:yyyyMMdd-HHmmss-fff}{(n == 0 ? "" : "_" + n)}.png");
            while (File.Exists(path) && ++n < 100);
            var tmp = path + ".tmp";
            WritePng(tmp, bgra, w, h);
            File.Move(tmp, path, overwrite: false);
            return (path, w, h);
        }
        catch (Exception ex) { error = ex.GetType().Name + ": " + ex.Message; return null; }
        finally { if (oldCtx != IntPtr.Zero) SetThreadDpiAwarenessContext(oldCtx); }
    }

    // The newest SkyrimSE process (a dying one can linger beside a relaunch) and its largest visible, non-minimized
    // top-level window. More than one candidate window of near-equal size in that process is refused as ambiguous.
    private static IntPtr FindSkyrimWindow(out string error)
    {
        error = "";
        var procs = Process.GetProcessesByName("SkyrimSE");
        if (procs.Length == 0) { error = "SkyrimSE is not running"; return IntPtr.Zero; }
        var newest = procs.OrderByDescending(p => { try { return p.StartTime; } catch { return DateTime.MinValue; } })
                          .First();
        uint pid = (uint)newest.Id;
        var cands = new List<(IntPtr h, long area)>();
        EnumWindows((h, _) =>
        {
            GetWindowThreadProcessId(h, out var wpid);
            if (wpid == pid && IsWindowVisible(h) && !IsIconic(h) && GetClientRect(h, out var r))
            {
                long a = (long)(r.Right - r.Left) * (r.Bottom - r.Top);
                if (a > 0) cands.Add((h, a));
            }
            return true;
        }, IntPtr.Zero);
        if (cands.Count == 0) { error = "no visible, non-minimized SkyrimSE window"; return IntPtr.Zero; }
        cands.Sort((x, y) => y.area.CompareTo(x.area));
        if (cands.Count > 1 && cands[1].area * 10 >= cands[0].area * 9)
        { error = "several SkyrimSE windows of similar size; refusing to guess which one is the game"; return IntPtr.Zero; }
        return cands[0].h;
    }

    private static void WritePng(string path, byte[] bgra, int w, int h)
    {
        using var raw = new MemoryStream();
        using (var z = new ZLibStream(raw, CompressionLevel.Fastest, leaveOpen: true))
        {
            var row = new byte[1 + w * 3];
            for (int y = 0; y < h; y++)
            {
                row[0] = 0; // filter: none
                int s = y * w * 4;
                for (int x = 0, d = 1; x < w; x++, s += 4, d += 3)
                { row[d] = bgra[s + 2]; row[d + 1] = bgra[s + 1]; row[d + 2] = bgra[s]; }
                z.Write(row, 0, row.Length);
            }
        }
        using var f = new FileStream(path, FileMode.CreateNew, FileAccess.Write);
        f.Write(new byte[] { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A });
        var ihdr = new byte[13];
        BE(ihdr, 0, (uint)w); BE(ihdr, 4, (uint)h);
        ihdr[8] = 8; ihdr[9] = 2; // 8-bit RGB
        Chunk(f, "IHDR", ihdr, 0, ihdr.Length);
        // IDAT in bounded chunks, straight from the stream buffer (no full ToArray copy)
        var buf = raw.GetBuffer();
        int len = (int)raw.Length;
        for (int off = 0; off < len; off += 1 << 20)
            Chunk(f, "IDAT", buf, off, Math.Min(1 << 20, len - off));
        Chunk(f, "IEND", Array.Empty<byte>(), 0, 0);
    }

    private static void Chunk(Stream s, string type, byte[] data, int off, int count)
    {
        var len = new byte[4]; BE(len, 0, (uint)count); s.Write(len);
        var t = System.Text.Encoding.ASCII.GetBytes(type); s.Write(t); s.Write(data, off, count);
        uint c = Crc(Crc(0xFFFFFFFF, t, 0, t.Length), data, off, count) ^ 0xFFFFFFFF;
        var cb = new byte[4]; BE(cb, 0, c); s.Write(cb);
    }

    private static readonly uint[] CrcTable = Enumerable.Range(0, 256).Select(n =>
    {
        uint c = (uint)n;
        for (int k = 0; k < 8; k++) c = (c & 1) != 0 ? 0xEDB88320 ^ (c >> 1) : c >> 1;
        return c;
    }).ToArray();

    private static uint Crc(uint c, byte[] b, int off, int count)
    { for (int i = off; i < off + count; i++) c = CrcTable[(c ^ b[i]) & 0xFF] ^ (c >> 8); return c; }
    private static void BE(byte[] b, int o, uint v) { b[o] = (byte)(v >> 24); b[o + 1] = (byte)(v >> 16); b[o + 2] = (byte)(v >> 8); b[o + 3] = (byte)v; }

    [StructLayout(LayoutKind.Sequential)] private struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)]
    private struct BITMAPINFOHEADER
    {
        public uint biSize; public int biWidth, biHeight; public ushort biPlanes, biBitCount;
        public uint biCompression, biSizeImage; public int biXPelsPerMeter, biYPelsPerMeter; public uint biClrUsed, biClrImportant;
    }
    private delegate bool EnumProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] private static extern bool EnumWindows(EnumProc cb, IntPtr l);
    [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] private static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] private static extern bool IsIconic(IntPtr h);
    [DllImport("user32.dll")] private static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] private static extern IntPtr GetWindowDC(IntPtr h);
    [DllImport("user32.dll")] private static extern int ReleaseDC(IntPtr h, IntPtr dc);
    [DllImport("user32.dll")] private static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
    [DllImport("user32.dll")] private static extern IntPtr SetThreadDpiAwarenessContext(IntPtr ctx);
    [DllImport("gdi32.dll")] private static extern IntPtr CreateCompatibleDC(IntPtr dc);
    [DllImport("gdi32.dll")] private static extern IntPtr CreateCompatibleBitmap(IntPtr dc, int w, int h);
    [DllImport("gdi32.dll")] private static extern IntPtr SelectObject(IntPtr dc, IntPtr o);
    [DllImport("gdi32.dll")] private static extern bool DeleteObject(IntPtr o);
    [DllImport("gdi32.dll")] private static extern bool DeleteDC(IntPtr dc);
    [DllImport("gdi32.dll")] private static extern int GetDIBits(IntPtr dc, IntPtr bmp, uint start, uint lines, byte[] bits, ref BITMAPINFOHEADER bi, uint usage);
}
