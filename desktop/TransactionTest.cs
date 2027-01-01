#if TRANSACTION_TEST
using System;
using System.IO;
using VBoxGPU;

class TransactionTest {
    static void Check(bool condition,string name) {
        if(!condition)throw new Exception(name);
        Console.WriteLine("PASS "+name);
    }
    static void Reject(Action action,string name) {
        try {action();} catch(InvalidOperationException) {Check(true,name);return;}
        throw new Exception(name);
    }
    static void Main() {
        string dir=Path.Combine(Shared.Home,"test app");
        Directory.CreateDirectory(dir);
        Directory.CreateDirectory(Deploy.State);
        string exe=Path.Combine(dir,"fake.exe"), dxgi=Path.Combine(dir,"dxgi.dll");
        File.Copy(Path.Combine(Shared.Home,"VBoxGPU.exe"),exe);
        string old="previous contents";
        File.WriteAllText(dxgi,old);
        Profile p=Deploy.Inspect(exe,"",false);
        Check(p.Architecture=="x86","PE detection");
        Reject(delegate{Deploy.Plan(p,Shared.Token(),false);},"unapproved original");
        Journal plan=Deploy.Plan(p,Shared.Token(),true);
        File.WriteAllText(dxgi,"updated");
        Reject(delegate{Deploy.Plan(p,Shared.Token(),false);},"changed since approval");
        File.WriteAllText(dxgi,old);
        Deploy.Install(p,plan);
        string backup=Directory.GetFiles(dir,"*.bak")[0];
        byte[] managed=File.ReadAllBytes(dxgi);
        File.WriteAllText(dxgi,"external update");
        Reject(Deploy.Restore,"do not overwrite external update");
        Check(File.ReadAllText(backup)==old && File.ReadAllText(dxgi)=="external update" &&
              File.Exists(Deploy.JournalFile),"conflict preserves both copies and record");
        File.WriteAllBytes(dxgi,managed);
        File.Delete(dxgi); // interruption between removing the new file and restoring the old one
        Deploy.Restore();
        Deploy.Restore();
        Check(File.ReadAllText(dxgi)==old && Directory.GetFiles(dir).Length==2,"idempotent recovery");
        plan=Deploy.Plan(p,Shared.Token(),false);
        Shared.Save(Deploy.JournalFile,plan);
        string partial=Path.Combine(dir,".vg-"+plan.Id+"-dxgi.dll.bak");
        File.Move(dxgi,partial);
        File.WriteAllText(partial+".new","partial copy");
        Deploy.Restore();
        Check(File.ReadAllText(dxgi)==old && Directory.GetFiles(dir).Length==2,"interrupted install");
        string lib=Path.Combine(Shared.Home,@"x86\dxgi.dll");
        File.AppendAllText(lib,"test");
        Reject(delegate{Deploy.Plan(p,Shared.Token(),true);},"modified package");
        Check(!File.Exists(Deploy.JournalFile),"no pending rollback");
    }
}
#endif
