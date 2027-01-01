// Compile as an x86 console executable. Run in an idle guest with Host connected.
// Only the launcher that this test starts is terminated. Keep any failed test
// directory so a failed rollback can be investigated.
using System;
using System.IO;
using System.Diagnostics;
using System.Threading;

class Smoke {
    static void Check(bool ok,string why) {
        if(!ok)throw new Exception(why);
        Console.WriteLine("PASS "+why);
    }
    static int Main(string[] args) {
        if(args.Length==0) {
            File.WriteAllText("running",Environment.GetEnvironmentVariable("DXVK_FRAME_RATE")+" "+
                Environment.GetEnvironmentVariable("VBOXGPU_OVERLAY")+" "+
                Environment.GetEnvironmentVariable("VBOX_GPU_HOST"));
            Thread.Sleep(3600);
            File.WriteAllText("finished","1");
            return 0;
        }
        string test=Path.Combine(Path.GetTempPath(),"VBoxGPU test "+Guid.NewGuid().ToString("N"));
        try {
            Directory.CreateDirectory(test);
            Console.WriteLine(test);
            string app=Path.Combine(test,"VGTestApp.exe");
            File.Copy(Process.GetCurrentProcess().MainModule.FileName,app);
            string original=Path.Combine(test,"dxgi.dll"), sentinel=Path.Combine(test,"save.dat");
            File.WriteAllText(original,"original");
            File.WriteAllText(sentinel,"do not touch");
            string run="once \""+app+"\"";
            using(Process conflict=Process.Start(args[0],run)) {
                Check(conflict.WaitForExit(5000)&&conflict.ExitCode!=0,"conflict refused");
                Check(File.ReadAllText(original)=="original" && Directory.GetFiles(test).Length==3,"no changes on refusal");
            }
            using(Process p=Process.Start(args[0],run+" --backup --relative")) {
                string running=Path.Combine(test,"running");
                for(int i=0;i<160&&!p.HasExited&&!File.Exists(running);i++)Thread.Sleep(75);
                Check(File.Exists(running)&&File.ReadAllText(running)=="60 1 10.0.2.2","child process Fast settings");
                Check(File.Exists(Path.Combine(test,"d3d11.dll")) && Directory.GetFiles(test,"*.bak").Length==1,"staged payload and backup");
                p.Kill();p.WaitForExit();
                Thread.Sleep(800);
                Check(File.Exists(Path.Combine(test,"d3d11.dll")),"no early rollback");
            }
            // d3d11.dll is removed FIRST. Wait for the entire restore operation.
            string state=Path.Combine(Path.GetDirectoryName(Path.GetDirectoryName(args[0])),"Guest");
            for(int i=0;i<100;i++) {
                if(File.Exists(original) && Directory.GetFiles(test).Length==5 &&
                    Directory.GetFiles(state,"pending*.xml").Length==0)break;
                Thread.Sleep(100);
            }
            Check(File.Exists(Path.Combine(test,"finished")),"child survived launcher exit");
            Check(File.ReadAllText(original)=="original"&&Directory.GetFiles(test).Length==5,"rollback after launcher killed");
            Check(File.ReadAllText(sentinel)=="do not touch","sentinel preserved");
            Directory.Delete(test,true);
            return 0;
        } catch(Exception e){Console.WriteLine(e);return 1;}
    }
}
