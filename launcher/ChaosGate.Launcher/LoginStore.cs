using System.Runtime.InteropServices;
using System.Text;

namespace ChaosGate.Launcher;

// The overlay reads the same file; keep the entropy and the "user NUL password" layout in step with overlay/src/login.cpp.
public static class LoginStore
{
    private static readonly byte[] Entropy = Encoding.ASCII.GetBytes("ChaosGate login v1");

    public static string FilePath => Path.Combine(LauncherSettings.HomeDir, "login.dat");
    public static bool Exists => File.Exists(FilePath);

    // The server creates (or recreates) account "name" when "name_C" is typed at login; case unknown, so both.
    public static bool IsCreateName(string? username)
    {
        var u = (username ?? "").TrimEnd();
        return u.Length >= 2 && u[^2] == '_' && (u[^1] == 'C' || u[^1] == 'c');
    }

    public static void Save(string username, string password)
    {
        if (username.Length == 0 || password.Length == 0 || username.Contains('\0') || password.Contains('\0'))
            throw new ArgumentException("Enter a username and a password.");
        var plain = Encoding.UTF8.GetBytes(username + "\0" + password);
        try
        {
            var blob = Protect(plain);
            Directory.CreateDirectory(LauncherSettings.HomeDir);
            var tmp = FilePath + ".tmp";
            File.WriteAllBytes(tmp, blob);
            File.Move(tmp, FilePath, overwrite: true);
        }
        finally
        {
            Array.Clear(plain);
        }
    }

    public static string? LoadUsername()
    {
        try
        {
            if (!Exists)
                return null;
            var plain = Unprotect(File.ReadAllBytes(FilePath));
            try
            {
                var z = Array.IndexOf(plain, (byte)0);
                return z > 0 ? Encoding.UTF8.GetString(plain, 0, z) : null;
            }
            finally
            {
                Array.Clear(plain);
            }
        }
        catch (Exception)
        {
            return null;
        }
    }

    public static void Forget()
    {
        if (Exists)
            File.Delete(FilePath);
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct DataBlob
    {
        public int Size;
        public IntPtr Data;
    }

    private const int UiForbidden = 0x1;

    [DllImport("crypt32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool CryptProtectData(ref DataBlob input, string? description, ref DataBlob entropy, IntPtr reserved,
                                                IntPtr prompt, int flags, out DataBlob output);

    [DllImport("crypt32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool CryptUnprotectData(ref DataBlob input, IntPtr description, ref DataBlob entropy, IntPtr reserved,
                                                  IntPtr prompt, int flags, out DataBlob output);

    private static byte[] Protect(byte[] plain) => Transform(plain, protect: true);
    private static byte[] Unprotect(byte[] blob) => Transform(blob, protect: false);

    private static byte[] Transform(byte[] data, bool protect)
    {
        var hData = GCHandle.Alloc(data, GCHandleType.Pinned);
        var hEnt = GCHandle.Alloc(Entropy, GCHandleType.Pinned);
        try
        {
            var input = new DataBlob { Size = data.Length, Data = hData.AddrOfPinnedObject() };
            var entropy = new DataBlob { Size = Entropy.Length, Data = hEnt.AddrOfPinnedObject() };
            DataBlob output;
            var ok = protect
                ? CryptProtectData(ref input, "ChaosGate", ref entropy, IntPtr.Zero, IntPtr.Zero, UiForbidden, out output)
                : CryptUnprotectData(ref input, IntPtr.Zero, ref entropy, IntPtr.Zero, IntPtr.Zero, UiForbidden, out output);
            if (!ok)
                throw new IOException("Windows could not " + (protect ? "protect" : "read") + " the saved login (error " + Marshal.GetLastWin32Error() + ").");
            try
            {
                var result = new byte[output.Size];
                Marshal.Copy(output.Data, result, 0, output.Size);
                return result;
            }
            finally
            {
                var zero = new byte[output.Size];
                Marshal.Copy(zero, 0, output.Data, output.Size);
                Marshal.FreeHGlobal(output.Data);
            }
        }
        finally
        {
            hData.Free();
            hEnt.Free();
        }
    }
}
