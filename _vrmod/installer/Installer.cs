// TWFC VR mod installer (Windows Forms, .NET Framework 4 - present on every Windows 10/11).
// Built by build_installer.bat; the mod's files travel inside the exe as resources.
// It only reads the game's own Binaries folder: the VR copy lives in BinariesVR next to it.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;
using Microsoft.Win32;

#if MP_ONLY
[assembly: AssemblyTitle("TWFC VR Multiplayer Companion setup")]
[assembly: AssemblyProduct("Transformers: War for Cybertron Multiplayer Companion")]
#else
[assembly: AssemblyTitle("TWFC VR mod setup")]
[assembly: AssemblyProduct("Transformers: War for Cybertron VR mod")]
#endif
[assembly: AssemblyVersion("1.1.11.0")]
[assembly: AssemblyFileVersion("1.1.11.0")]

static class Setup
{
#if MP_ONLY
    public const string Version = "1.1.11 Multiplayer";
    public const bool SteamBuild = false;
    public const string TargetDirName = "BinariesMP";
    public const string ShortcutFileName = "Transformers WFC Multiplayer.lnk";
    public const string ShortcutArgs = "-flat";
    public const string ShortcutDesc = "Transformers: War for Cybertron Multiplayer (Flatscreen Crossplay)";
#elif STEAM   // TWFC-VR-Setup-Steam.exe: the same installer for the Steam version (always writes steam_appid.txt)
    public const string Version = "1.1.11 Steam";
    public const bool SteamBuild = true;
    public const string TargetDirName = "BinariesVR";
    public const string ShortcutFileName = "Transformers WFC VR.lnk";
    public const string ShortcutArgs = "";
    public const string ShortcutDesc = "Transformers: War for Cybertron VR";
#else
    public const string Version = "1.1.11";
    public const bool SteamBuild = false;
    public const string TargetDirName = "BinariesVR";
    public const string ShortcutFileName = "Transformers WFC VR.lnk";
    public const string ShortcutArgs = "";
    public const string ShortcutDesc = "Transformers: War for Cybertron VR";
#endif
    public const string KnownExeMd5 = "69acde90af160650ee5f60fff2f57d50";

    // Game files the VR copy needs: TWFC.exe and every DLL next to it (the Steam version also has
    // steam_api.dll / Steam.dll ...), except the ones the mod brings (D3D9.dll is dgVoodoo).
    static readonly string[] OwnDlls = { "d3d9.dll", "xinput1_3.dll", "openxr_loader.dll" };
    public const string SteamAppIdTWFC = "42650";

    static List<string> GameFiles(string bin)
    {
        var l = new List<string> { "TWFC.exe" };
        if (Directory.Exists(bin))
            foreach (var f in Directory.GetFiles(bin, "*.dll")) {
                string n = Path.GetFileName(f);
                if (Array.IndexOf(OwnDlls, n.ToLowerInvariant()) < 0) l.Add(n);
            }
        return l;
    }

    // The Steam version: its app id (from the library's appmanifest_<id>.acf for this folder), else null.
    // A copy of a Steam game's exe started from another folder needs steam_appid.txt next to it, or Steam
    // refuses it ("Application load error 3:0000065432").
    public static string SteamAppId(string game)
    {
        string g = game.TrimEnd('\\', '/');
        try {
            string steamapps = Path.GetDirectoryName(Path.GetDirectoryName(g));
            string dir = Path.GetFileName(g);
            if (steamapps != null && Directory.Exists(steamapps))
                foreach (var acf in Directory.GetFiles(steamapps, "appmanifest_*.acf")) {
                    string t = File.ReadAllText(acf);
                    var m = Regex.Match(t, "\"installdir\"\\s+\"([^\"]+)\"");
                    var id = Regex.Match(t, "\"appid\"\\s+\"(\\d+)\"");
                    if (m.Success && id.Success && string.Equals(m.Groups[1].Value, dir, StringComparison.OrdinalIgnoreCase))
                        return id.Groups[1].Value;
                }
        } catch { }
        string bin = Path.Combine(g, "Binaries");
        bool steamDlls = File.Exists(Path.Combine(bin, "steam_api.dll")) || File.Exists(Path.Combine(bin, "Steam.dll"));
        if (SteamBuild || steamDlls || g.IndexOf(@"\steamapps\", StringComparison.OrdinalIgnoreCase) >= 0) return SteamAppIdTWFC;
        return null;
    }

    // PE timestamp, size and section names (for the log: which build this is; ".bind" = Steam's DRM wrapper)
    public static string ExeInfo(string exe, out bool steamStub)
    {
        steamStub = false;
        using (var f = File.OpenRead(exe)) {
            var br = new BinaryReader(f);
            f.Position = 0x3C; int pe = br.ReadInt32();
            f.Position = pe + 6; int nsec = br.ReadUInt16();
            uint stamp = br.ReadUInt32();
            f.Position = pe + 20; int optSize = br.ReadUInt16();
            long secAt = pe + 24 + optSize;
            var names = new List<string>();
            for (int i = 0; i < nsec && i < 32; i++) {
                f.Position = secAt + 40 * i;
                string n = Encoding.ASCII.GetString(br.ReadBytes(8)).TrimEnd('\0');
                names.Add(n);
                if (n == ".bind") steamStub = true;
            }
            return "PE timestamp " + stamp + ", size " + f.Length + ", sections " + string.Join(" ", names.ToArray());
        }
    }
    // Resource name -> path relative to the game folder
    static readonly string[,] Payload = {
#if MP_ONLY
        { "xinput1_3.dll",           @"BinariesMP\xinput1_3.dll" },
        { "twfcvr_steam_bridge.exe", @"BinariesMP\steam_bridge\twfcvr_steam_bridge.exe" },
        { "Steam_api.dll",           @"BinariesMP\steam_bridge\Steam_api.dll" },
        { "openxr_loader.dll",       @"BinariesMP\openxr_loader.dll" },
        { "D3D9.dll",                @"BinariesMP\D3D9.dll" },
        { "dgVoodoo_mp.conf",        @"BinariesMP\dgVoodoo.conf" },
        { "launch_mp.bat",           @"Launch Multiplayer.bat" },
        { "launch_mp.bat",           "\u0417\u0430\u043f\u0443\u0441\u043a \u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430.bat" },
        { "readme_mp_en.txt",        @"Multiplayer - instructions.txt" },
        { "readme_mp_ru.txt",        "\u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440 \u2014 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u044f.txt" },
#else
        { "xinput1_3.dll",           @"BinariesVR\xinput1_3.dll" },
        { "twfcvr_steam_bridge.exe", @"BinariesVR\steam_bridge\twfcvr_steam_bridge.exe" },
        { "Steam_api.dll",           @"BinariesVR\steam_bridge\Steam_api.dll" },
        { "openxr_loader.dll",       @"BinariesVR\openxr_loader.dll" },
        { "D3D9.dll",                @"BinariesVR\D3D9.dll" },
        { "dgVoodoo.conf",           @"BinariesVR\dgVoodoo.conf" },
        { "launch_en.bat",           @"Launch VR.bat" },
        { "launch_ru.bat",           "\u0417\u0430\u043f\u0443\u0441\u043a VR.bat" },
        { "readme_en.txt",           @"VR mod - instructions.txt" },
        { "readme_ru.txt",           "VR-\u043c\u043e\u0434 \u2014 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u044f.txt" },
        { "controls_en.png",         @"VR controls.png" },
        { "controls_ru.png",         "VR \u0443\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435.png" },
        { "wfc_cybertron.jpg",       @"BinariesVR\menu_rooms\wfc_cybertron.jpg" },
#endif
    };
    // Files the mod writes while it runs (removed on uninstall)
    static readonly string[] RunFiles = { "twfcvr.ini", "twfcvr.log", "twfcvr_2.log", "twfcvr_headset.log", "twfcvr_headset.txt", "twfcvr_servers.txt", "TWFC.exe.noLAA" };

    public static bool Ru;
    public static string T(string en, string ru) { return Ru ? ru : en; }

    // Silent mode: TWFC-VR-Setup.exe /install|/uninstall "<game folder>" [/reset] [/shortcut] [/log:<file>]
    // (exit code 0 = done, 1 = failed)
    [STAThread]
    static int Main(string[] args)
    {
        string lang = CultureInfo.CurrentUICulture.TwoLetterISOLanguageName;
        Ru = lang == "ru" || lang == "uk" || lang == "be";
        if (args.Length >= 2 && (args[0] == "/install" || args[0] == "/uninstall")) {
            string logFile = null;
            foreach (var a in args) if (a.StartsWith("/log:")) logFile = a.Substring(5);
            var sb = new StringBuilder();
            Action<string> log = s => sb.AppendLine(s);
            int rc = 0;
            try {
                string game = Path.GetFullPath(args[1]);
                if (!IsGameDir(game)) throw new DirectoryNotFoundException("no Binaries\\TWFC.exe in " + game);
                if (args[0] == "/install") Install(game, Array.IndexOf(args, "/reset") >= 0, Array.IndexOf(args, "/shortcut") >= 0, log);
                else Uninstall(game, log);
            } catch (Exception e) { log("ERROR: " + e.Message); rc = 1; }
            if (logFile != null) File.WriteAllText(logFile, sb.ToString(), Encoding.UTF8);
            return rc;
        }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Application.Run(new SetupForm());
        return 0;
    }

    // ---- finding the game ----
    public static bool IsGameDir(string d)
    {
        try { return !string.IsNullOrEmpty(d) && File.Exists(Path.Combine(d, @"Binaries\TWFC.exe")); } catch { return false; }
    }

    public static string FindGame()
    {
        var c = new List<string>();
        string self = Path.GetDirectoryName(Application.ExecutablePath);
        c.Add(self); c.Add(Path.GetDirectoryName(self) ?? "");
        // Steam libraries
        foreach (var root in new[] { Registry.CurrentUser, Registry.LocalMachine })
            foreach (var key in new[] { @"Software\Valve\Steam", @"Software\WOW6432Node\Valve\Steam" })
                try {
                    using (var k = root.OpenSubKey(key)) {
                        if (k == null) continue;
                        foreach (var v in new[] { "SteamPath", "InstallPath" }) {
                            var p = k.GetValue(v) as string;
                            if (string.IsNullOrEmpty(p)) continue;
                            p = p.Replace('/', '\\');
                            AddSteamLib(c, p);
                            var vdf = Path.Combine(p, @"steamapps\libraryfolders.vdf");
                            if (File.Exists(vdf))
                                foreach (Match m in Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s+\"([^\"]+)\""))
                                    AddSteamLib(c, m.Groups[1].Value.Replace(@"\\", @"\"));
                        }
                    }
                } catch { }
        // Uninstall entries (retail / other stores)
        foreach (var root in new[] { Registry.LocalMachine, Registry.CurrentUser })
            foreach (var key in new[] { @"Software\Microsoft\Windows\CurrentVersion\Uninstall", @"Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall" })
                try {
                    using (var k = root.OpenSubKey(key)) {
                        if (k == null) continue;
                        foreach (var n in k.GetSubKeyNames())
                            using (var s = k.OpenSubKey(n)) {
                                var name = s == null ? null : s.GetValue("DisplayName") as string;
                                if (name == null || name.IndexOf("Cybertron", StringComparison.OrdinalIgnoreCase) < 0) continue;
                                var loc = s.GetValue("InstallLocation") as string;
                                if (!string.IsNullOrEmpty(loc)) c.Add(loc.Trim('"'));
                            }
                    }
                } catch { }
        // Common folders on every drive
        foreach (var drive in Directory.GetLogicalDrives())
            foreach (var sub in new[] { "Games", @"Program Files (x86)", "Program Files", "" })
                foreach (var name in new[] { "Transformers - War for Cybertron", "Transformers War for Cybertron" })
                    c.Add(Path.Combine(Path.Combine(drive, sub), name));
        foreach (var d in c) if (IsGameDir(d)) return Path.GetFullPath(d);
        return "";
    }

    static void AddSteamLib(List<string> c, string lib)
    {
        try {
            var common = Path.Combine(lib, @"steamapps\common");
            if (!Directory.Exists(common)) return;
            foreach (var d in Directory.GetDirectories(common))
                if (d.IndexOf("Cybertron", StringComparison.OrdinalIgnoreCase) >= 0) c.Add(d);
        } catch { }
    }

    // ---- install / uninstall ----
    static byte[] Res(string name)
    {
        using (var s = Assembly.GetExecutingAssembly().GetManifestResourceStream(name)) {
            if (s == null) return null;
            var b = new byte[s.Length]; int o = 0;
            while (o < b.Length) { int r = s.Read(b, o, b.Length - o); if (r <= 0) break; o += r; }
            return b;
        }
    }

    public static string Md5(string path)
    {
        using (var md5 = MD5.Create()) using (var f = File.OpenRead(path))
            return BitConverter.ToString(md5.ComputeHash(f)).Replace("-", "").ToLowerInvariant();
    }

    // Sets IMAGE_FILE_LARGE_ADDRESS_AWARE: the 32-bit game may use 4 GB instead of 2 (VR needs it)
    static bool SetLargeAddressAware(string exe)
    {
        using (var f = new FileStream(exe, FileMode.Open, FileAccess.ReadWrite)) {
            var br = new BinaryReader(f);
            f.Position = 0x3C; int pe = br.ReadInt32();
            f.Position = pe; if (br.ReadUInt32() != 0x00004550) throw new InvalidDataException("TWFC.exe: not a PE file");
            f.Position = pe + 4 + 18; ushort ch = br.ReadUInt16();
            if ((ch & 0x20) != 0) return false;
            var bw = new BinaryWriter(f);
            f.Position = pe + 4 + 18; bw.Write((ushort)(ch | 0x20)); bw.Flush();
            // the header checksum (as CheckSumMappedFile computes it), so the file is a valid image
            int sumAt = pe + 24 + 64;
            f.Position = 0;
            var data = new byte[f.Length]; int o = 0;
            while (o < data.Length) { int r = f.Read(data, o, data.Length - o); if (r <= 0) break; o += r; }
            data[sumAt] = data[sumAt + 1] = data[sumAt + 2] = data[sumAt + 3] = 0;
            ulong sum = 0;
            for (int i = 0; i + 1 < data.Length; i += 2) { sum += (uint)(data[i] | data[i + 1] << 8); sum = (sum & 0xFFFF) + (sum >> 16); }
            if ((data.Length & 1) != 0) { sum += data[data.Length - 1]; sum = (sum & 0xFFFF) + (sum >> 16); }
            sum = (sum & 0xFFFF) + (sum >> 16);
            f.Position = sumAt; bw.Write((uint)(sum + (ulong)data.Length)); bw.Flush();
            return true;
        }
    }

    public static void Install(string game, bool resetSettings, bool shortcut, Action<string> log)
    {
        string bin = Path.Combine(game, "Binaries"), dstDir = Path.Combine(game, TargetDirName);
        Directory.CreateDirectory(dstDir);
        string srcExe = Path.Combine(bin, "TWFC.exe");
        bool stub = false;
        try { log("Binaries\\TWFC.exe: md5 " + Md5(srcExe) + ", " + ExeInfo(srcExe, out stub)); } catch { }
        foreach (var f in GameFiles(bin)) {
            string src = Path.Combine(bin, f);
            if (!File.Exists(src)) throw new FileNotFoundException(T("Game file not found: ", "\u041d\u0435 \u043d\u0430\u0439\u0434\u0435\u043d \u0444\u0430\u0439\u043b \u0438\u0433\u0440\u044b: ") + src);
            File.Copy(src, Path.Combine(dstDir, f), true);
            log("Binaries\\" + f + " -> " + TargetDirName);
        }
        string exe = Path.Combine(dstDir, "TWFC.exe");
        string appId = SteamAppId(game);
        if (appId != null) {
            File.WriteAllText(Path.Combine(dstDir, "steam_appid.txt"), appId);
            log(T("Steam version (app " + appId + "): " + TargetDirName + "\\steam_appid.txt written - keep Steam running when you play",
                  "\u0412\u0435\u0440\u0441\u0438\u044f Steam (app " + appId + "): \u0437\u0430\u043f\u0438\u0441\u0430\u043d " + TargetDirName + "\\steam_appid.txt - Steam \u0434\u043e\u043b\u0436\u0435\u043d \u0431\u044b\u0442\u044c \u0437\u0430\u043f\u0443\u0449\u0435\u043d \u0432\u043e \u0432\u0440\u0435\u043c\u044f \u0438\u0433\u0440\u044b"));
        }
        if (stub) {   // Steam's DRM wrapper checks the exe: it stays exactly as Steam installed it
            log(T("TWFC.exe has Steam's DRM wrapper: left unchanged (no 4 GB memory flag)",
                  "TWFC.exe \u0432 DRM-\u043e\u0431\u0451\u0440\u0442\u043a\u0435 Steam: \u043e\u0441\u0442\u0430\u0432\u043b\u0435\u043d \u043a\u0430\u043a \u0435\u0441\u0442\u044c (\u0431\u0435\u0437 \u0444\u043b\u0430\u0433\u0430 \u043f\u0430\u043c\u044f\u0442\u0438 4 \u0413\u0411)"));
        } else {
            File.Copy(exe, exe + ".noLAA", true);
            log(SetLargeAddressAware(exe) ? T("TWFC.exe (" + TargetDirName + "): 4 GB memory flag set", "TWFC.exe (" + TargetDirName + "): \u0432\u043a\u043b\u044e\u0447\u0451\u043d \u0444\u043b\u0430\u0433 \u043f\u0430\u043c\u044f\u0442\u0438 4 \u0413\u0411")
                                          : T("TWFC.exe: 4 GB memory flag already set", "TWFC.exe: \u0444\u043b\u0430\u0433 \u043f\u0430\u043c\u044f\u0442\u0438 4 \u0413\u0411 \u0443\u0436\u0435 \u0441\u0442\u043e\u0438\u0442"));
        }
        for (int i = 0; i < Payload.GetLength(0); i++) {
            var data = Res(Payload[i, 0]);
            if (data == null) continue;
            string dst = Path.Combine(game, Payload[i, 1]);
            Directory.CreateDirectory(Path.GetDirectoryName(dst));
            File.WriteAllBytes(dst, data);
            log(Payload[i, 1]);
        }
        // Multiplayer Steam Spacewar P2P bridge helper folder
        string bridgeDir = Path.Combine(dstDir, "steam_bridge");
        Directory.CreateDirectory(bridgeDir);
        File.WriteAllText(Path.Combine(bridgeDir, "steam_appid.txt"), "480");
        string steamApiSrc = Path.Combine(bin, "Steam_api.dll");
        if (!File.Exists(steamApiSrc)) steamApiSrc = Path.Combine(bin, "steam_api.dll");
        // the setup carries Valve's Steam_api.dll (retail copies have none); the game's own is only a fallback
        if (!File.Exists(Path.Combine(bridgeDir, "Steam_api.dll")) && File.Exists(steamApiSrc)) {
            File.Copy(steamApiSrc, Path.Combine(bridgeDir, "Steam_api.dll"), true);
            log(TargetDirName + @"\steam_bridge\Steam_api.dll");
        }
        string ini = Path.Combine(dstDir, "twfcvr.ini");
        if (File.Exists(ini)) {
            if (resetSettings) {
                File.Copy(ini, ini + ".bak", true); File.Delete(ini);
                log(T("Settings reset (old ones: " + TargetDirName + "\\twfcvr.ini.bak)", "\u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 \u0441\u0431\u0440\u043e\u0448\u0435\u043d\u044b (\u0441\u0442\u0430\u0440\u044b\u0435: " + TargetDirName + "\\twfcvr.ini.bak)"));
            } else log(T("Your settings (twfcvr.ini) kept", "\u0412\u0430\u0448\u0438 \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 (twfcvr.ini) \u0441\u043e\u0445\u0440\u0430\u043d\u0435\u043d\u044b"));
        }
#if MP_ONLY
        if (!File.Exists(ini)) {
            var mpIni = Res("twfcvr_mp.ini");
            if (mpIni != null) {
                File.WriteAllBytes(ini, mpIni);
                log(TargetDirName + @"\twfcvr.ini (Flatscreen Multiplayer defaults)");
            }
        }
#endif
        if (shortcut) { CreateShortcut(ShortcutPath(), exe, dstDir, ShortcutArgs, ShortcutDesc); log(T("Desktop shortcut created", "\u042f\u0440\u043b\u044b\u043a \u043d\u0430 \u0440\u0430\u0431\u043e\u0447\u0435\u043c \u0441\u0442\u043e\u043b\u0435 \u0441\u043e\u0437\u0434\u0430\u043d")); }
    }

    public static void Uninstall(string game, Action<string> log)
    {
        string dstDir = Path.Combine(game, TargetDirName);
        var names = new List<string>();
        foreach (var f in GameFiles(Path.Combine(game, "Binaries"))) names.Add(Path.Combine(dstDir, f));
        names.Add(Path.Combine(dstDir, "steam_appid.txt"));
        foreach (var f in RunFiles) names.Add(Path.Combine(dstDir, f));
        names.Add(Path.Combine(dstDir, "twfcvr.ini.bak"));
        for (int i = 0; i < Payload.GetLength(0); i++) names.Add(Path.Combine(game, Payload[i, 1]));
        string bridgeDir = Path.Combine(dstDir, "steam_bridge");
        names.Add(Path.Combine(bridgeDir, "steam_appid.txt"));
        names.Add(Path.Combine(bridgeDir, "Steam_api.dll"));
        names.Add(Path.Combine(bridgeDir, "steam_bridge.log"));
        foreach (var n in names)
            if (File.Exists(n)) { File.Delete(n); log(T("deleted ", "\u0443\u0434\u0430\u043b\u0451\u043d ") + n.Substring(game.Length).TrimStart('\\')); }
        string roomsDir = Path.Combine(dstDir, "menu_rooms");
        try { if (Directory.Exists(roomsDir) && Directory.GetFileSystemEntries(roomsDir).Length == 0) Directory.Delete(roomsDir); } catch { }
        try { if (Directory.Exists(bridgeDir) && Directory.GetFileSystemEntries(bridgeDir).Length == 0) Directory.Delete(bridgeDir); } catch { }
        try { if (Directory.Exists(dstDir) && Directory.GetFileSystemEntries(dstDir).Length == 0) Directory.Delete(dstDir); } catch { }
        if (File.Exists(ShortcutPath())) { File.Delete(ShortcutPath()); log(T("Desktop shortcut deleted", "\u042f\u0440\u043b\u044b\u043a \u0443\u0434\u0430\u043b\u0451\u043d")); }
    }

    static string ShortcutPath()
    {
        return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), ShortcutFileName);
    }

    static void CreateShortcut(string lnk, string target, string workDir, string arguments, string description)
    {
        var t = Type.GetTypeFromProgID("WScript.Shell");
        object sh = Activator.CreateInstance(t);
        object sc = t.InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, sh, new object[] { lnk });
        var st = sc.GetType();
        st.InvokeMember("TargetPath", BindingFlags.SetProperty, null, sc, new object[] { target });
        if (!string.IsNullOrEmpty(arguments)) st.InvokeMember("Arguments", BindingFlags.SetProperty, null, sc, new object[] { arguments });
        st.InvokeMember("WorkingDirectory", BindingFlags.SetProperty, null, sc, new object[] { workDir });
        st.InvokeMember("Description", BindingFlags.SetProperty, null, sc, new object[] { description });
        st.InvokeMember("Save", BindingFlags.InvokeMethod, null, sc, null);
    }

    public static bool GameRunning()
    {
        try { return Process.GetProcessesByName("TWFC").Length > 0; } catch { return false; }
    }

    public static bool BridgeRunning()
    {
        try { return Process.GetProcessesByName("twfcvr_steam_bridge").Length > 0; } catch { return false; }
    }
}

class SetupForm : Form
{
    TextBox path = new TextBox(), logBox = new TextBox();
    CheckBox reset = new CheckBox(), shortcut = new CheckBox();
    Button install = new Button(), remove = new Button(), browse = new Button();

    static string T(string en, string ru) { return Setup.T(en, ru); }

    public SetupForm()
    {
#if MP_ONLY
        Text = T("TWFC VR Multiplayer Companion setup ", "\u0423\u0441\u0442\u0430\u043d\u043e\u0432\u043a\u0430 \u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430 TWFC (\u0434\u043b\u044f \u041f\u041a \u0431\u0435\u0437 VR) ") + Setup.Version;
        string headerText = "Transformers: War for Cybertron \u2014 " + T("Multiplayer Companion", "\u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440 (\u0431\u0435\u0437 VR)") + " " + Setup.Version;
        string infoText = T(
            "For NON-VR PC players: installs into BinariesMP without touching Binaries or BinariesVR.\n" +
            "Lets you join/host across all 10 WFC modes (Spacewar 480 / LAN / IP) right from the in-game Multiplayer menu and see VR players' IK.\n" +
            "No VR headset or OpenXR needed. [NOTE: Multiplayer is experimental and has NOT been tested yet.]",
            "\u0414\u043b\u044f \u0438\u0433\u0440\u043e\u043a\u043e\u0432 \u0411\u0415\u0417 VR-\u0448\u043b\u0435\u043c\u0430: \u0441\u0442\u0430\u0432\u0438\u0442\u0441\u044f \u0432 BinariesMP, \u043d\u0435 \u0442\u0440\u043e\u0433\u0430\u044f Binaries \u0438 BinariesVR.\n" +
            "\u041f\u043e\u0437\u0432\u043e\u043b\u044f\u0435\u0442 \u0437\u0430\u0445\u043e\u0434\u0438\u0442\u044c \u043d\u0430 VR-\u0441\u0435\u0440\u0432\u0435\u0440\u044b \u0438 \u0441\u043e\u0437\u0434\u0430\u0432\u0430\u0442\u044c \u043c\u0430\u0442\u0447\u0438 \u043f\u0440\u044f\u043c\u043e \u0438\u0437 \u043c\u0435\u043d\u044e \u0438\u0433\u0440\u044b, \u0430 \u0442\u0430\u043a\u0436\u0435 \u0432\u0438\u0434\u0435\u0442\u044c \u0434\u0432\u0438\u0436\u0435\u043d\u0438\u044f VR-\u0438\u0433\u0440\u043e\u043a\u043e\u0432. VR-\u0448\u043b\u0435\u043c \u043d\u0435 \u043d\u0443\u0436\u0435\u043d.\n" +
            "[\u0412\u041d\u0418\u041c\u0410\u041d\u0418\u0415: \u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440 \u044d\u043a\u0441\u043f\u0435\u0440\u0438\u043c\u0435\u043d\u0442\u0430\u043b\u044c\u043d\u044b\u0439 \u0438 \u0435\u0449\u0451 \u041d\u0415 \u0442\u0435\u0441\u0442\u0438\u0440\u043e\u0432\u0430\u043b\u0441\u044f.]");
        string resetText = T("Reset multiplayer settings to defaults (yours stay as twfcvr.ini.bak)",
            "\u0421\u0431\u0440\u043e\u0441\u0438\u0442\u044c \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 \u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430 (\u0432\u0430\u0448\u0438 \u043e\u0441\u0442\u0430\u043d\u0443\u0442\u0441\u044f \u043a\u0430\u043a twfcvr.ini.bak)");
        string shortcutText = T("Desktop shortcut \"Transformers WFC Multiplayer\"", "\u042f\u0440\u043b\u044b\u043a \u00abTransformers WFC Multiplayer\u00bb \u043d\u0430 \u0440\u0430\u0431\u043e\u0447\u0435\u043c \u0441\u0442\u043e\u043b\u0435");
        string removeText = T("Uninstall", "\u0423\u0434\u0430\u043b\u0438\u0442\u044c");
#else
        Text = T("TWFC VR mod setup ", "\u0423\u0441\u0442\u0430\u043d\u043e\u0432\u043a\u0430 VR-\u043c\u043e\u0434\u0430 TWFC ") + Setup.Version;
        string headerText = "Transformers: War for Cybertron \u2014 VR " + T("mod", "\u043c\u043e\u0434") + " " + Setup.Version;
        string infoText = T(
            "Installs the mod into a BinariesVR folder next to the game's Binaries. The game's own files are not changed:\n" +
            "the normal game still starts as before. You need a PC VR headset with an OpenXR runtime\n" +
            "(SteamVR, Virtual Desktop, Oculus/Meta Link...).",
            "\u041c\u043e\u0434 \u0441\u0442\u0430\u0432\u0438\u0442\u0441\u044f \u0432 \u043f\u0430\u043f\u043a\u0443 BinariesVR \u0440\u044f\u0434\u043e\u043c \u0441 Binaries \u0438\u0433\u0440\u044b. \u0424\u0430\u0439\u043b\u044b \u0441\u0430\u043c\u043e\u0439 \u0438\u0433\u0440\u044b \u043d\u0435 \u043c\u0435\u043d\u044f\u044e\u0442\u0441\u044f:\n" +
            "\u043e\u0431\u044b\u0447\u043d\u0430\u044f \u0438\u0433\u0440\u0430 \u0437\u0430\u043f\u0443\u0441\u043a\u0430\u0435\u0442\u0441\u044f \u043a\u0430\u043a \u0440\u0430\u043d\u044c\u0448\u0435. \u041d\u0443\u0436\u0435\u043d \u041f\u041a VR-\u0448\u043b\u0435\u043c \u0441 OpenXR\n" +
            "(SteamVR, Virtual Desktop, Oculus/Meta Link...).");
        string resetText = T("Reset VR settings to the defaults (yours are kept as twfcvr.ini.bak)",
            "\u0421\u0431\u0440\u043e\u0441\u0438\u0442\u044c \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 VR \u043a \u0441\u0442\u0430\u043d\u0434\u0430\u0440\u0442\u043d\u044b\u043c (\u0432\u0430\u0448\u0438 \u043e\u0441\u0442\u0430\u043d\u0443\u0442\u0441\u044f \u043a\u0430\u043a twfcvr.ini.bak)");
        string shortcutText = T("Desktop shortcut \"Transformers WFC VR\"", "\u042f\u0440\u043b\u044b\u043a \u00abTransformers WFC VR\u00bb \u043d\u0430 \u0440\u0430\u0431\u043e\u0447\u0435\u043c \u0441\u0442\u043e\u043b\u0435");
        string removeText = T("Uninstall mod", "\u0423\u0434\u0430\u043b\u0438\u0442\u044c \u043c\u043e\u0434");
#endif
        Font = new Font("Segoe UI", 9f);
        ClientSize = new Size(640, 444);
        FormBorderStyle = FormBorderStyle.FixedDialog; MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch { }

        var title = new Label { Left = 12, Top = 10, Width = 616, Height = 24, Font = new Font("Segoe UI", 11f, FontStyle.Bold), Text = headerText };
        var info = new Label { Left = 12, Top = 38, Width = 616, Height = 52, Text = infoText };
        var pl = new Label { Left = 12, Top = 96, Width = 616, Text = T("Game folder (the one with Binaries\\TWFC.exe):", "\u041f\u0430\u043f\u043a\u0430 \u0438\u0433\u0440\u044b (\u0442\u0430, \u0433\u0434\u0435 Binaries\\TWFC.exe):") };
        path.SetBounds(12, 118, 520, 24);
        browse.SetBounds(538, 117, 90, 26); browse.Text = T("Browse...", "\u041e\u0431\u0437\u043e\u0440...");
        reset.SetBounds(12, 150, 616, 22); reset.Text = resetText;
        shortcut.SetBounds(12, 174, 616, 22); shortcut.Text = shortcutText;
        shortcut.Checked = true;
        install.SetBounds(12, 204, 150, 32); install.Text = T("Install", "\u0423\u0441\u0442\u0430\u043d\u043e\u0432\u0438\u0442\u044c");
        remove.SetBounds(170, 204, 150, 32); remove.Text = removeText;
        logBox.SetBounds(12, 246, 616, 186); logBox.Multiline = true; logBox.ReadOnly = true; logBox.ScrollBars = ScrollBars.Vertical;
        Controls.AddRange(new Control[] { title, info, pl, path, browse, reset, shortcut, install, remove, logBox });

        browse.Click += delegate {
            using (var d = new FolderBrowserDialog { Description = pl.Text, SelectedPath = path.Text })
                if (d.ShowDialog(this) == DialogResult.OK) { path.Text = d.SelectedPath; Refresh2(); }
        };
        path.TextChanged += delegate { Refresh2(); };
        install.Click += delegate { Run(true); };
        remove.Click += delegate { Run(false); };

        path.Text = Setup.FindGame();
        if (path.Text == "") Log(T("The game was not found automatically: choose its folder.", "\u0418\u0433\u0440\u0430 \u043d\u0435 \u043d\u0430\u0439\u0434\u0435\u043d\u0430 \u0430\u0432\u0442\u043e\u043c\u0430\u0442\u0438\u0447\u0435\u0441\u043a\u0438: \u0443\u043a\u0430\u0436\u0438\u0442\u0435 \u0435\u0451 \u043f\u0430\u043f\u043a\u0443."));
        Refresh2();
    }

    void Refresh2()
    {
        bool ok = Setup.IsGameDir(path.Text);
        install.Enabled = ok;
        remove.Enabled = ok && File.Exists(Path.Combine(path.Text, Setup.TargetDirName + @"\xinput1_3.dll"));
        reset.Enabled = ok && File.Exists(Path.Combine(path.Text, Setup.TargetDirName + @"\twfcvr.ini"));
        if (!reset.Enabled) reset.Checked = false;
    }

    void Log(string s) { logBox.AppendText(s + "\r\n"); }

    void Run(bool doInstall)
    {
        string game = Path.GetFullPath(path.Text.Trim());
        if (Setup.GameRunning() || Setup.BridgeRunning()) {
            MessageBox.Show(this, T("Close the game (and Steam bridge) first.", "\u0421\u043d\u0430\u0447\u0430\u043b\u0430 \u0437\u0430\u043a\u0440\u043e\u0439\u0442\u0435 \u0438\u0433\u0440\u0443 \u0438 Steam-\u043c\u043e\u0441\u0442."), Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return;
        }
        if (doInstall) {
            string md5 = "";
            bool stub = false;
            try {
                string srcExe = Path.Combine(game, @"Binaries\TWFC.exe");
                md5 = Setup.Md5(srcExe);
                Setup.ExeInfo(srcExe, out stub);
            } catch { }
            bool isSteam = Setup.SteamBuild || stub || Setup.SteamAppId(game) != null;
            if (md5 != Setup.KnownExeMd5 && !isSteam &&
                MessageBox.Show(this, T("Binaries\\TWFC.exe is not the version the mod was made for (PC, patch with the 2016 exe).\n" +
                    "The mod finds the game's code by its addresses: with another build (Steam...) it starts, but some of it may not work.\n" +
                    "If so, please send " + Setup.TargetDirName + "\\twfcvr.log and the install log. Install anyway?",
                    "Binaries\\TWFC.exe \u2014 \u043d\u0435 \u0442\u0430 \u0432\u0435\u0440\u0441\u0438\u044f, \u043f\u043e\u0434 \u043a\u043e\u0442\u043e\u0440\u0443\u044e \u0441\u0434\u0435\u043b\u0430\u043d \u043c\u043e\u0434 (PC, exe 2016 \u0433\u043e\u0434\u0430).\n" +
                    "\u041c\u043e\u0434 \u0438\u0449\u0435\u0442 \u043a\u043e\u0434 \u0438\u0433\u0440\u044b \u043f\u043e \u0430\u0434\u0440\u0435\u0441\u0430\u043c: \u0441 \u0434\u0440\u0443\u0433\u043e\u0439 \u0441\u0431\u043e\u0440\u043a\u043e\u0439 (Steam...) \u043e\u043d \u0437\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u0441\u044f, \u043d\u043e \u0447\u0430\u0441\u0442\u044c \u043c\u043e\u0436\u0435\u0442 \u043d\u0435 \u0440\u0430\u0431\u043e\u0442\u0430\u0442\u044c.\n" +
                    "\u0422\u043e\u0433\u0434\u0430 \u043f\u0440\u0438\u0448\u043b\u0438\u0442\u0435 " + Setup.TargetDirName + "\\twfcvr.log \u0438 \u043b\u043e\u0433 \u0443\u0441\u0442\u0430\u043d\u043e\u0432\u043a\u0438. \u0412\u0441\u0451 \u0440\u0430\u0432\u043d\u043e \u0443\u0441\u0442\u0430\u043d\u043e\u0432\u0438\u0442\u044c?"),
                    Text, MessageBoxButtons.YesNo, MessageBoxIcon.Warning) != DialogResult.Yes) return;
        } else if (MessageBox.Show(this, T("Remove files from " + Setup.TargetDirName + " and its launchers/instructions?\nThe game itself stays.",
                    "\u0423\u0434\u0430\u043b\u0438\u0442\u044c \u0444\u0430\u0439\u043b\u044b \u0438\u0437 " + Setup.TargetDirName + ", \u0437\u0430\u043f\u0443\u0441\u043a \u0438 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u0438?\n\u0421\u0430\u043c\u0430 \u0438\u0433\u0440\u0430 \u043e\u0441\u0442\u0430\u043d\u0435\u0442\u0441\u044f."),
                    Text, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;

        logBox.Clear();
        Cursor = Cursors.WaitCursor;
        try {
            if (doInstall) {
                Setup.Install(game, reset.Checked, shortcut.Checked, Log);
                Log("");
#if MP_ONLY
                Log(T("Done. Keep Steam open (for Spacewar P2P) and start \"Launch Multiplayer.bat\" (or Desktop shortcut).",
                      "\u0413\u043e\u0442\u043e\u0432\u043e. \u0414\u043b\u044f Spacewar P2P \u0437\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u0435 Steam \u0438 \u043e\u0442\u043a\u0440\u043e\u0439\u0442\u0435 \u00ab\u0417\u0430\u043f\u0443\u0441\u043a \u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430.bat\u00bb (\u0438\u043b\u0438 \u044f\u0440\u043b\u044b\u043a)."));
                Log(T("Use the game's native Multiplayer, Co-op Campaign, Escalation, and Settings menus.",
                      "\u0418\u0441\u043f\u043e\u043b\u044c\u0437\u0443\u0439\u0442\u0435 \u0448\u0442\u0430\u0442\u043d\u043e\u0435 \u043c\u0435\u043d\u044e \u0438\u0433\u0440\u044b: \u0421\u0435\u0442\u0435\u0432\u0430\u044f \u0438\u0433\u0440\u0430, \u041a\u043e\u043e\u043f-\u043a\u0430\u043c\u043f\u0430\u043d\u0438\u044f, \u042d\u0441\u043a\u0430\u043b\u0430\u0446\u0438\u044f \u0438 \u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438."));
#else
                Log(T("Done. Start your OpenXR runtime (SteamVR / Virtual Desktop / Link), then \"Launch VR.bat\"",
                      "\u0413\u043e\u0442\u043e\u0432\u043e. \u0417\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u0435 OpenXR (SteamVR / Virtual Desktop / Link), \u0437\u0430\u0442\u0435\u043c \u00ab\u0417\u0430\u043f\u0443\u0441\u043a VR.bat\u00bb"));
                Log(T("or the desktop shortcut. Controls: \"VR controls.png\" and the instructions in the game folder.",
                      "\u0438\u043b\u0438 \u044f\u0440\u043b\u044b\u043a. \u0423\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435: \u00abVR \u0443\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435.png\u00bb \u0438 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u044f \u0432 \u043f\u0430\u043f\u043a\u0435 \u0438\u0433\u0440\u044b."));
#endif
            } else {
                Setup.Uninstall(game, Log);
                Log(T("Removed cleanly.", "\u0423\u0434\u0430\u043b\u0435\u043d\u043e."));
            }
        } catch (UnauthorizedAccessException) {
            Log(T("No permission to write to the game folder.", "\u041d\u0435\u0442 \u043f\u0440\u0430\u0432 \u043d\u0430 \u0437\u0430\u043f\u0438\u0441\u044c \u0432 \u043f\u0430\u043f\u043a\u0443 \u0438\u0433\u0440\u044b."));
            if (MessageBox.Show(this, T("No permission to write to the game folder. Restart the setup as administrator?",
                    "\u041d\u0435\u0442 \u043f\u0440\u0430\u0432 \u043d\u0430 \u0437\u0430\u043f\u0438\u0441\u044c \u0432 \u043f\u0430\u043f\u043a\u0443 \u0438\u0433\u0440\u044b. \u041f\u0435\u0440\u0435\u0437\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u044c \u0443\u0441\u0442\u0430\u043d\u043e\u0432\u043a\u0443 \u043e\u0442 \u0438\u043c\u0435\u043d\u0438 \u0430\u0434\u043c\u0438\u043d\u0438\u0441\u0442\u0440\u0430\u0442\u043e\u0440\u0430?"),
                    Text, MessageBoxButtons.YesNo, MessageBoxIcon.Warning) == DialogResult.Yes) {
                try { Process.Start(new ProcessStartInfo(Application.ExecutablePath) { Verb = "runas", UseShellExecute = true }); Close(); } catch { }
            }
        } catch (Exception e) {
            Log(T("ERROR: ", "\u041e\u0428\u0418\u0411\u041a\u0410: ") + e.Message);
        } finally {
            Cursor = Cursors.Default;
            Refresh2();
        }
    }
}
