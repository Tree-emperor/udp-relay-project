using System;
using System.IO;
using System.Diagnostics;
using System.Reflection;

class Launcher {
    static int Main() {
        int rc = 1;
        string dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                                  "OMNeT-Duplex", Guid.NewGuid().ToString("N"));
        string[] files = {"probe.ps1", "udp_test.exe"};
        try {
            Directory.CreateDirectory(dir);
            foreach (string name in files)
                using (Stream src = Assembly.GetExecutingAssembly().GetManifestResourceStream(name))
                using (Stream dst = File.Create(Path.Combine(dir,name)))
                    src.CopyTo(dst);
            var info = new ProcessStartInfo(Path.Combine(Environment.SystemDirectory,
                @"WindowsPowerShell\v1.0\powershell.exe"),
                "-NoProfile -ExecutionPolicy RemoteSigned -File .\\probe.ps1");
            info.WorkingDirectory = dir;
            info.UseShellExecute = false;
            Console.CancelKeyPress += (s,e) => { e.Cancel = true; };
            using (var child = Process.Start(info)) {
                child.WaitForExit();
                rc = child.ExitCode;
            }
        } catch (Exception e) { Console.WriteLine(e.Message); }
        finally {
            foreach (string name in files)
                try { File.Delete(Path.Combine(dir,name)); } catch (IOException) {}
        }
        Console.WriteLine("Press Enter to close.");
        Console.ReadLine();
        return rc;
    }
}
