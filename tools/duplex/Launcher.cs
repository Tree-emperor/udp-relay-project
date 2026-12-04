using System;
using System.IO;
using System.Diagnostics;
using System.Reflection;
using System.Runtime.InteropServices;

class Launcher {
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern IntPtr CreateJobObject(IntPtr attributes, IntPtr name);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool SetInformationJobObject(IntPtr job, int kind, byte[] data, int size);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    [DllImport("kernel32.dll")]
    static extern bool QueryInformationJobObject(IntPtr job, int kind, [Out] byte[] data, int size, IntPtr returned);

    // Keep the sole, non-inheritable handle until OS process teardown.
    // Joining before spawning children avoids a launch/assignment race.
    static IntPtr OwnProcessTree() {
        IntPtr job = CreateJobObject(IntPtr.Zero, IntPtr.Zero);
        // JOBOBJECT_EXTENDED_LIMIT_INFORMATION, LimitFlags at offset 16.
        byte[] limits = new byte[IntPtr.Size == 8 ? 144 : 112];
        BitConverter.GetBytes(0x2000 /* KILL_ON_JOB_CLOSE */).CopyTo(limits,16);
        if (job == IntPtr.Zero ||
            !SetInformationJobObject(job,9,limits,limits.Length) ||
            !AssignProcessToJobObject(job,new IntPtr(-1)))
            throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        return job;
    }

    static bool OnlyLauncherRemains(IntPtr job) {
        // BASIC_ACCOUNTING_INFORMATION.ActiveProcesses
        byte[] data = new byte[48];
        return QueryInformationJobObject(job,1,data,data.Length,IntPtr.Zero)
            && BitConverter.ToUInt32(data,40) == 1;
    }


    static int Main() {
        IntPtr job = IntPtr.Zero;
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
            job = OwnProcessTree();
            using (var child = Process.Start(info)) {
                child.WaitForExit();
                rc = child.ExitCode;
            }
        } catch (Exception e) { Console.WriteLine(e.Message); }
        finally {
            foreach (string name in files)
                try { File.Delete(Path.Combine(dir,name)); } catch (IOException) {}
        }
        if (job != IntPtr.Zero && !OnlyLauncherRemains(job)) return rc;
        Console.WriteLine("Press Enter to close.");
        Console.ReadLine();
        return rc;
    }
}

