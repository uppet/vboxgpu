using System;
using System.IO;
using System.Collections.Generic;
using System.Threading;
using System.Windows.Forms;
using System.Diagnostics;

namespace VBoxGPU {
    // Runs from a temporary copy so an upgrade never has to overwrite a running image.
    static class Installer {
#if HOST
        const string Folder="Manager",Program="VBoxGPU.Host.exe",Title="VBoxGPU Host",Role="Host";
#else
        const string Folder="Tools",Program="VBoxGPU.exe",Title="VBoxGPU Guest Tools",Role="Guest";
#endif
        static readonly string Dest=Path.Combine(Shared.Local,Folder);
        static readonly string Target=Path.Combine(Dest,Program);
        static readonly string Previous=Dest+".previous", Marker=Dest+".switch";
        const string Index="files.sha256";
        static Dictionary<string,string> Inventory(string root) {
            var result=new Dictionary<string,string>(StringComparer.OrdinalIgnoreCase);
            foreach(string line in File.ReadAllLines(Path.Combine(root,Index))) {
                Shared.Require(line.Length>65 && line[64]==' ',"安装清单损坏。");
                string file=line.Substring(65).Replace('/','\\');
                Shared.Require(!Path.IsPathRooted(file) && !file.Contains(":") && !file.Contains("..") &&
                    !file.Contains("\\\\") && file!=Index,"安装清单路径错误。");
                result.Add(file,line.Substring(0,64));
            }
            Shared.Require(result.ContainsKey(Program)&&result.ContainsKey("Uninstall.cmd")&&result.ContainsKey("Maintenance.exe"),"安装包不完整。");
            return result;
        }
        static void Stage(string source,string stage) {
            var files=Inventory(source);
            Directory.CreateDirectory(stage);
            foreach(var entry in files) {
                string dst=Path.Combine(stage,entry.Key);
                Directory.CreateDirectory(Path.GetDirectoryName(dst));
                File.Copy(Path.Combine(source,entry.Key),dst,false);
                Shared.Require(Shared.Hash(dst)==entry.Value,"文件校验失败 "+entry.Key);
            }
            File.Copy(Path.Combine(source,Index),Path.Combine(stage,Index));
        }
        static void CheckTree(string dir) {
            Shared.NoLink(dir);
            foreach(string sub in Directory.GetDirectories(dir))CheckTree(sub);
            foreach(string file in Directory.GetFiles(dir))Shared.NoLink(file);
        }
        static void Retire(string dir) {
            // Keep unknown files and old installations without an inventory for manual review.
            if(!Directory.Exists(dir))return;
            CheckTree(dir);
            bool keep=true;
            try {
                var files=Inventory(dir);
                keep=false;
                foreach(string path in Directory.GetFiles(dir,"*",SearchOption.AllDirectories)) {
                    string relative=path.Substring(dir.Length+1);
                    if(relative==Index)continue;
                    string hash;
                    if(!files.TryGetValue(relative,out hash)||Shared.Hash(path)!=hash){keep=true;break;}
                }
            } catch(Exception){keep=true;}
            if(keep) {
                string archive=dir+"-"+Shared.Token();
                Directory.Move(dir,archive);
                Shared.Log(Shared.Local,"保留旧版或已修改的文件 "+archive);
            } else Directory.Delete(dir,true);
        }
        static void Repair() {
            if(!File.Exists(Marker))return;
            string stage=File.ReadAllText(Marker);
            Shared.Require(stage.StartsWith(Dest+".new-",StringComparison.OrdinalIgnoreCase) &&
                Path.GetDirectoryName(stage)==Shared.Local,"切换记录异常。");
            if(Directory.Exists(Previous)) {
                if(Directory.Exists(Dest))Directory.Move(Dest,stage);
                Directory.Move(Previous,Dest);
            }
            File.Delete(Marker);
            if(Directory.Exists(stage))Retire(stage);
        }
        static void CheckIdle() {
            foreach(Process p in Process.GetProcessesByName(Path.GetFileNameWithoutExtension(Program))) {
                using(p) {
                    try {
                        if(!p.HasExited && String.Equals(p.MainModule.FileName,Target,StringComparison.OrdinalIgnoreCase))
                            throw new IOException("请先退出 "+Title+"。");
                    } catch(InvalidOperationException) {}
                }
            }
#if HOST
            string state=Path.Combine(Shared.Local,"Host");
            if(Directory.Exists(state))foreach(string dir in Directory.GetDirectories(state)) {
                if(!File.Exists(Path.Combine(dir,"mouse.owner")))continue;
                string owner=File.ReadAllText(Path.Combine(dir,"mouse.owner"));
                foreach(Process vm in Process.GetProcessesByName("VirtualBoxVM"))
                    using(vm) Shared.Require(!owner.StartsWith(vm.Id+"-"),"请重新连接原虚拟机并确认鼠标集成已恢复。");
            }
#else
            Directory.CreateDirectory(Deploy.Profiles);
            Deploy.Restore();
#endif
        }
        static void Switch(string source) {
            string stage=Dest+".new-"+Shared.Token();
            try {
                Stage(source,stage);
                Shared.Publish(Marker,stage);
                if(Directory.Exists(Dest))Directory.Move(Dest,Previous);
                try {
                    Directory.Move(stage,Dest);
#if INSTALL_TEST
                    if(File.Exists(Path.Combine(source,"fail-after-swap")))throw new IOException("test");
#else
                    Shared.Shortcut(Title,"",Target,Target);
#if !HOST
                    foreach(string file in Directory.GetFiles(Deploy.Profiles,"*.xml")) {
                        try {
                            Profile p=Shared.Read<Profile>(file);
                            if(file!=Path.Combine(Deploy.Profiles,p.Id+".xml")||!File.Exists(p.Target))continue;
                            Deploy.Record(p.Id);
                            File.Copy(file,file+".bak",true);
                            Shared.Shortcut(Path.GetFileNameWithoutExtension(p.Target)+" - VBoxGPU","launch "+p.Id,p.Target,Target);
                        } catch(Exception e){Shared.Log(Shared.Local,"未重建应用快捷方式 "+e.Message);}
                    }
#endif
#endif
                    File.Delete(Marker);
                } catch {
                    if(Directory.Exists(Dest))Directory.Move(Dest,stage);
                    if(Directory.Exists(Previous))Directory.Move(Previous,Dest);
                    File.Delete(Marker);
                    throw;
                }
                Retire(Previous);
            } finally {
                if(Directory.Exists(stage))Directory.Delete(stage,true);
            }
        }
        static void Change(string source,bool remove) {
            Directory.CreateDirectory(Shared.Local);Shared.NoLink(Shared.Local);
            CheckIdle();
            Repair();
            if(Directory.Exists(Previous))Retire(Previous);
            if(Directory.Exists(Dest)) {
                CheckTree(Dest);
                Shared.Require(File.Exists(Target),"安装位置存在未知文件，请先检查 "+Dest);
            }
            if(remove) {
#if !INSTALL_TEST
                Shared.RemoveLinks(Target,null);
#endif
                if(Directory.Exists(Dest)) {
                    Directory.Move(Dest,Previous);Retire(Previous);
                }
            } else Switch(source);
        }
        [STAThread] static int Main(string[] args) {
            bool quiet=Array.IndexOf(args,"--quiet")>=0;
            try {
                bool remove=args[0]=="remove";
                if(remove&&!quiet&&MessageBox.Show("卸载 "+Title+" 并移除受管快捷方式？保留个人配置、日志和已修改的文件。","VBoxGPU",
                    MessageBoxButtons.YesNo,MessageBoxIcon.Question,MessageBoxDefaultButton.Button2)!=DialogResult.Yes)return 0;
                string mutex=@"Local\VBoxGPU.Desktop."+Role+".v1";
#if INSTALL_TEST
                mutex+=Shared.Token();
#endif
                using(Mutex gate=new Mutex(false,mutex)) {
                    bool held;
                    try { held=gate.WaitOne(100,false); } catch(AbandonedMutexException){held=true;}
                    Shared.Require(held,"请先关闭游戏和 "+Title+"。");
                    try {Change(Path.GetFullPath(args[1]),remove);}finally{gate.ReleaseMutex();}
                }
                if(!quiet) {
                    if(remove)MessageBox.Show("已卸载 "+Title+"。保留的配置与日志位于 "+Shared.Local,"VBoxGPU");
                    else Process.Start(Target);
                }
                return 0;
            } catch(Exception e) {
                Shared.Log(Shared.Local,e.ToString());
                if(!quiet)MessageBox.Show(e.Message,"VBoxGPU",MessageBoxButtons.OK,MessageBoxIcon.Warning);
                return 1;
            }
        }
    }
}
