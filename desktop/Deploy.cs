using System;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Collections.Generic;
using System.Threading;

namespace VBoxGPU {
    public class Profile {
        public string Id, Target, Arguments, Architecture;
        public bool Enabled=true, Relative, Fast=true;
        public List<string> Allowed=new List<string>();
        public override string ToString() {
            return (Enabled?(Fast?"Fast":"回传"):"已禁用")+"    "+Architecture+"    "+Path.GetFileName(Target);
        }
    }
    public class Item {
        public string Name, Old, Payload;
    }
    public class Journal {
        public string Directory, Id, Target;
        public List<Item> Files=new List<Item>();
    }

    internal static class Deploy {
#if TRANSACTION_TEST
        public static readonly string State=Path.Combine(Shared.Home,"TestState");
#else
        public static readonly string State=Path.Combine(Shared.Local,"Guest");
#endif
        public static string Record(string id) {
            Shared.Require(System.Text.RegularExpressions.Regex.IsMatch(id,"^[a-f0-9]{32}$"),"无效的会话编号。");
            return Path.Combine(State,"pending-"+id+".xml");
        }
        public static string[] Pending() {return Directory.GetFiles(State,"pending*.xml");}
        static bool Matches(Journal j,string target) {
            return target==null || String.Equals(j.Directory,Path.GetDirectoryName(target),StringComparison.OrdinalIgnoreCase);
        }
        public static readonly string Profiles=Path.Combine(State,"Apps");
        static readonly string[] Names={"vbox_vulkan.dll","vbox_icd.json","vulkan-1.dll","d3dcompiler_47.dll","dxgi.dll","d3d11.dll"};
        public static string Machine(string path,bool library) {
            using(BinaryReader f=new BinaryReader(File.OpenRead(path))) {
                if(f.BaseStream.Length>=64 && f.ReadUInt16()==0x5a4d) {
                    f.BaseStream.Position=60;
                    long pe=f.ReadUInt32();
                    if(pe>=64 && pe+26<=f.BaseStream.Length) {
                        f.BaseStream.Position=pe;
                        if(f.ReadUInt32()==0x4550) {
                            int cpu=f.ReadUInt16();
                            f.BaseStream.Position=pe+22;
                            int flags=f.ReadUInt16(), format=f.ReadUInt16();
                            Shared.Require((flags&2)!=0 && ((flags&8192)!=0)==library,"无效的 PE 文件类型 "+path);
                            if(cpu==0x8664 && format==0x20b) return "x64";
                            if(cpu==0x14c && format==0x10b) {
                                if(!library && (IntPtr.Size==8 || !String.IsNullOrEmpty(Environment.GetEnvironmentVariable("PROCESSOR_ARCHITEW6432")))
                                   && AnyCpu(f,pe))return "x64";
                                return "x86";
                            }
                        }
                    }
                }
            }
            throw new InvalidDataException("只支持 x86 和 x64 Windows 程序。");
        }
        // A PE32 image can be managed IL. Read the CLR flags without loading the application.
        static bool AnyCpu(BinaryReader r,long pe) {
            r.BaseStream.Position=pe+6;
            int count=r.ReadUInt16();
            r.BaseStream.Position=pe+20;
            int size=r.ReadUInt16();
            if(size<216)return false;
            long opt=pe+24;
            r.BaseStream.Position=opt+92;
            if(r.ReadUInt32()<15)return false;
            r.BaseStream.Position=opt+96+14*8;
            long clr=r.ReadUInt32();
            if(clr==0)return false;
            for(int i=0;i<count;i++) {
                r.BaseStream.Position=opt+size+i*40+12;
                long va=r.ReadUInt32(),length=r.ReadUInt32(),start=r.ReadUInt32();
                if(clr<va || clr+20>va+length)continue;
                r.BaseStream.Position=start+clr-va+16;
                uint flags=r.ReadUInt32();
                return (flags&0x20003)==1; // ILONLY, neither 32BITREQUIRED nor 32BITPREFERRED
            }
            throw new InvalidDataException("找不到 CLR 程序头。");
        }
        static void CheckDir(string dir) {
            Shared.Require(Path.IsPathRooted(dir) && !dir.StartsWith(@"\\") &&
                new DriveInfo(Path.GetPathRoot(dir)).DriveType==DriveType.Fixed,"请选择本地磁盘上的应用程序。");
            string windows=Path.GetFullPath(Environment.GetEnvironmentVariable("SystemRoot"));
            Shared.Require(!dir.Equals(windows,StringComparison.OrdinalIgnoreCase) &&
                !dir.Equals(Shared.Local,StringComparison.OrdinalIgnoreCase) &&
                !dir.StartsWith(windows+"\\",StringComparison.OrdinalIgnoreCase) &&
                !Shared.Home.StartsWith(dir+"\\",StringComparison.OrdinalIgnoreCase) &&
                !dir.StartsWith(Shared.Local+"\\",StringComparison.OrdinalIgnoreCase),"不能部署到系统或工具目录。");
            DirectoryInfo d=new DirectoryInfo(dir);
            Shared.Require(d.Parent!=null,"不能部署到磁盘根目录。");
            while(d!=null) {Shared.NoLink(d.FullName);d=d.Parent;}
        }
        public static Profile Inspect(string path,string args,bool relative) {
            string exe=Path.GetFullPath(path);
            Shared.Require(exe.EndsWith(".exe",StringComparison.OrdinalIgnoreCase) && File.Exists(exe),"找不到 EXE 文件 "+exe);
            CheckDir(Path.GetDirectoryName(exe)); Shared.NoLink(exe);
            Profile p=new Profile();
            p.Id=Shared.Token();p.Target=exe;p.Architecture=Machine(exe,false);
            p.Arguments=args;p.Relative=relative;
            return p;
        }
        static void NotRunning(string exe) {
            foreach(Process p in Process.GetProcessesByName(Path.GetFileNameWithoutExtension(exe))) {
                using(p) {
                    if(p.HasExited) continue;
                    Shared.Require(!String.Equals(exe,p.MainModule.FileName,StringComparison.OrdinalIgnoreCase),"请先关闭 "+exe);
                }
            }
        }
        static string Component(string arch,string name) {
            return Path.Combine(Path.Combine(Shared.Home,arch),name);
        }
        public static Journal Plan(Profile p,string id,bool authorize) {
            Shared.Require(Machine(p.Target,false)==p.Architecture,"应用位数已更改，请重新添加。");
            Journal j=new Journal();
            j.Id=id; j.Directory=Path.GetDirectoryName(p.Target);j.Target=p.Target;
            CheckDir(j.Directory);Shared.NoLink(j.Target);
            string manifest=Path.Combine(Shared.Home,"runtime.txt");
            string[] hashes=File.ReadAllLines(manifest);
            foreach(string name in Names) {
                string src=Component(p.Architecture,name);
                if(name.EndsWith(".dll")) Shared.Require(Machine(src,true)==p.Architecture,"组件位数不匹配 "+name);
                Item f=new Item();f.Name=name;f.Payload=Shared.Hash(src);
                Shared.Require(Array.IndexOf(hashes,p.Architecture+"/"+name+" "+f.Payload)>=0,"运行库校验失败 "+name);
                string dst=Path.Combine(j.Directory,name);
                Shared.Require(!Directory.Exists(dst),"同名目录冲突 "+dst);
                if(File.Exists(dst)) {
                    Shared.NoLink(dst);
                    f.Old=Shared.Hash(dst);
                    if(f.Old==f.Payload) continue;
                    string token=name+" "+f.Old;
                    if(authorize) p.Allowed.Add(token);
                    Shared.Require(p.Allowed.Contains(token),"检测到原有或更新的文件 "+name+"，尚未替换。请重新添加该程序并确认备份。");
                }
                j.Files.Add(f);
            }
            return j;
        }
        public static string Existing(Profile p) {
            List<string> found=new List<string>();
            foreach(string name in Names) {
                string file=Path.Combine(Path.GetDirectoryName(p.Target),name);
                if(!File.Exists(file))continue;
                string note="";
                if(name.EndsWith(".dll")) {
                    try { string arch=Machine(file,true);note=arch==p.Architecture?" ("+arch+")":" ("+arch+"，位数不同)"; }
                    catch(Exception){note=" (无法识别)";}
                }
                found.Add(name+note);
            }
            return String.Join("、",found.ToArray());
        }
        static string Backup(Journal j,Item f) {
            return Path.Combine(j.Directory,".vg-"+j.Id+"-"+f.Name+".bak");
        }
        static void Exclusive(string file) {
            if(!File.Exists(file)) return;
            Shared.NoLink(file);
            using(File.Open(file,FileMode.Open,FileAccess.Read,FileShare.None)) {}
        }
        public static void Install(Profile p,Journal j) {
            foreach(string file in Pending())
                Shared.Require(!Matches(Shared.Read<Journal>(file),p.Target),"该目录仍有待恢复的会话。");
            NotRunning(p.Target);
            foreach(Item f in j.Files) {
                string file=Path.Combine(j.Directory,f.Name);
                Exclusive(file);
                Shared.Require(!File.Exists(Backup(j,f)) && !File.Exists(Backup(j,f)+".new"),"备份名冲突。");
            }
            Shared.Save(Record(j.Id),j);
            foreach(Item f in j.Files) {
                string dst=Path.Combine(j.Directory,f.Name), old=Backup(j,f), tmp=old+".new";
                File.Copy(Component(p.Architecture,f.Name),tmp,false);
                File.SetAttributes(tmp,FileAttributes.Normal);
                Shared.Require(Shared.Hash(tmp)==f.Payload,"复制后校验失败 "+f.Name);
                if(f.Old!=null) {
                    Shared.NoLink(dst);
                    Shared.Require(Shared.Hash(dst)==f.Old,"文件在启用时发生变化 "+dst);
                    File.Move(dst,old);
                }
                File.Move(tmp,dst);
            }
        }
        static void RestoreOne(Journal j,Item f) {
            Shared.Require(Array.IndexOf(Names,f.Name)>=0,"恢复文件清单错误。");
            string dst=Path.Combine(j.Directory,f.Name),old=Backup(j,f);
            Exclusive(dst);Exclusive(old);
            string actual=File.Exists(dst)?Shared.Hash(dst):null;
            if(f.Old!=null && !File.Exists(old)) {
                Shared.Require(actual==f.Old,"原件缺失或有变化 "+dst);
            } else {
                if(f.Old!=null) Shared.Require(Shared.Hash(old)==f.Old,"备份已变化 "+old);
                if(actual!=null) {
                    Shared.Require(actual==f.Payload,"检测到外部修改，已保留文件和备份 "+dst);
                    File.Delete(dst);
                }
                if(f.Old!=null)File.Move(old,dst);
            }
            if(File.Exists(old+".new"))File.Delete(old+".new");
        }
        public static void Restore(){Restore(null);}
        public static void Restore(string target) {
            List<string> errors=new List<string>();
            foreach(string file in Pending()) {
                try {
                    Journal j=Shared.Read<Journal>(file);
                    Shared.Require((file==Record(j.Id)||file==Path.Combine(State,"pending.xml")) &&
                        Path.GetDirectoryName(j.Target)==j.Directory,"恢复记录无效 "+file);
                    if(!Matches(j,target))continue;
                    CheckDir(j.Directory);NotRunning(j.Target);
                    // Persist only unresolved entries. On interruption every action is safe to retry.
                    int count=j.Files.Count;
                    for(int i=j.Files.Count-1;i>=0;i--) {
                        try { RestoreOne(j,j.Files[i]);j.Files.RemoveAt(i); }
                        catch(Exception e){errors.Add(e.Message);}
                    }
                    if(j.Files.Count==0) {
                        File.Delete(file);
                        Shared.Log(State,"已恢复 "+j.Target);
                    } else if(count!=j.Files.Count) Shared.Save(file,j);
                } catch(Exception e) { errors.Add(e.Message+" ["+file+"]"); }
            }
            if(errors.Count!=0)throw new InvalidOperationException(String.Join(Environment.NewLine,errors.ToArray()));
        }
    }
}
