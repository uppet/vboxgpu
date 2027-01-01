using System;
using System.IO;
using System.Diagnostics;
using System.Threading;
using System.Text;
using System.Windows.Forms;
using System.Collections.Generic;
using System.Text.RegularExpressions;

namespace VBoxGPU {
    internal static class Guest {
        static readonly string Data=@"\\VBOXSVR\"+Shared.DataShare;
        static readonly string Exe=Application.ExecutablePath;
        static string profilePath(string id) {
            Shared.Require(Regex.IsMatch(id,"^[0-9a-f]{32}$"),"配置编号无效。");
            return Path.Combine(Deploy.Profiles,id+".xml");
        }
        static string profileWarning="";
        static Profile LoadProfile(string path,string file) {
            Profile p=Shared.Read<Profile>(path);
            Shared.Require(p!=null && profilePath(p.Id)==file && Path.IsPathRooted(p.Target) &&
                p.Target.EndsWith(".exe",StringComparison.OrdinalIgnoreCase) &&
                (p.Architecture=="x86" || p.Architecture=="x64"),"配置字段无效。");
            return p;
        }
        public static List<Profile> List() {
            List<Profile> result=new List<Profile>();
            profileWarning="";
            foreach(string file in Directory.GetFiles(Deploy.Profiles,"*.xml")) {
                try {result.Add(LoadProfile(file,file));}
                catch(Exception e) {
                    string message="已跳过损坏配置 ";
                    try {
                        string backup=file+".bak";
                        Profile p=LoadProfile(backup,file);
                        File.Replace(backup,file,file+".bad-"+Shared.Token());
                        File.Copy(file,backup,false);
                        result.Add(p);message="已从备份恢复配置 ";
                    } catch(Exception) {}
                    profileWarning=message+Path.GetFileName(file)+"，详情见日志。";
                    Shared.Log(Deploy.State,profileWarning+e.Message);
                }
            }
            return result;
        }
        static void Register(Profile p) {
            foreach(Profile old in List()) if(String.Equals(old.Target,p.Target,StringComparison.OrdinalIgnoreCase)) {
                p.Id=old.Id;break;
            }
            Shared.Shortcut(Path.GetFileNameWithoutExtension(p.Target)+" - VBoxGPU","launch "+p.Id,p.Target);
            string path=profilePath(p.Id);
            Shared.Save(path,p);
            File.Copy(path,path+".bak",true);
        }
        static Profile Find(string arg) {
            if(Regex.IsMatch(arg,"^[0-9a-f]{32}$")) {
                foreach(Profile p in List())if(p.Id==arg)return p;
                throw new InvalidOperationException("快捷方式对应配置缺失或损坏，请重新添加。");
            }
            foreach(Profile p in List()) if(String.Equals(p.Target,Path.GetFullPath(arg),StringComparison.OrdinalIgnoreCase)) return p;
            throw new InvalidOperationException("请先添加应用。");
        }
        static void RestoreWithRetry(string target) {
            for(int i=0;;i++) {
                try {Deploy.Restore(target);return;}
                catch(InvalidOperationException) {if(i>=3)throw;Thread.Sleep(250);}
            }
        }
        static string DataFile(string id,string suffix) {return Path.Combine(Data,id+"."+suffix);}
        static void Release(string id) {
            try {
                if(File.Exists(DataFile(id,"request"))||File.Exists(DataFile(id,"ready")))
                    File.WriteAllText(DataFile(id,"stop"),"");
            } catch(Exception e) {Shared.Log(Deploy.State,e.Message);}
        }
        static bool Busy=false;
        static void Update(string s) {
            Shared.Log(Deploy.State,s);
            if(Info!=null) {Info.Text=s;Info.Refresh();}
        }
        static void Pause(int ms) { if(Info!=null)Application.DoEvents();Thread.Sleep(ms); }
        static void Recover() {RestoreWithRetry(null);}
        static void Watch(int parent,string id) {
            try {
                using(Process p=Process.GetProcessById(parent))
                using(EventWaitHandle done=EventWaitHandle.OpenExisting(@"Local\VBoxGPU.Done."+id)) {
                    while(!p.WaitForExit(500)) if(done.WaitOne(0,false))return;
                }
            }
            catch(ArgumentException) {}
            catch(WaitHandleCannotBeOpenedException) {}
            string journal=Deploy.Record(id);
            if(!File.Exists(journal)) return;
            Journal j=Shared.Read<Journal>(journal);
            if(j.Id!=id) return;
            for(;;) {
                try {
                    Locked(delegate {
                        if(File.Exists(journal) && Shared.Read<Journal>(journal).Id==id) {RestoreWithRetry(j.Target);Release(id);}
                    });
                    return;
                } catch(Exception e) {
                    if(!File.Exists(journal)) return;
                    if(Process.GetProcessesByName(Path.GetFileNameWithoutExtension(j.Target)).Length==0) {
                        Shared.Log(Deploy.State,"请手动恢复 "+e.Message);return;
                    }
                    try {Heartbeat(id);} catch(IOException) {}
                    Thread.Sleep(1000);
                }
            }
        }
        static void Locked(Action action) {
            using(Mutex gate=new Mutex(false,@"Local\VBoxGPU.Desktop.Guest.v1")) {
                bool held;
                try {held=gate.WaitOne(50,false);} catch(AbandonedMutexException) {held=true;}
                Shared.Require(held,"已有加速会话。请先关闭应用。");
                try {action();}finally {gate.ReleaseMutex();}
            }
        }
        static void Heartbeat(string id) {
            File.WriteAllText(DataFile(id,"live"),"1");
        }
        static int Request(Profile p,string id) {
            Shared.Require(Directory.Exists(Data),"请先在宿主机打开 VBoxGPU Host 并连接这台虚拟机。");
            string signature=Shared.Hash(Path.Combine(Shared.Home,"runtime.txt"));
            string req=String.Join("|",new string[]{"VG1",signature,p.Architecture,p.Fast?"fast":"copy",p.Relative?"mouse":"keep",p.Id});
            Heartbeat(id);
            Shared.Publish(DataFile(id,"request"),req);
            Stopwatch watch=Stopwatch.StartNew();
            string file=DataFile(id,"ready");
            while(watch.ElapsedMilliseconds<25000) {
                if(File.Exists(file)) {
                    string msg=File.ReadAllText(file);
                    int port;
                    Shared.Require(Int32.TryParse(msg,out port)&&port>1024 && port<=65535,"主机拒绝连接 "+msg);
                    return port;
                }
                Pause(140);
            }
            throw new TimeoutException("主机未响应，请检查 VBoxGPU Host 及共享文件夹。");
        }
        static IEnumerable<string> GetKeys(System.Collections.Specialized.StringDictionary env) {
            foreach(string name in env.Keys) {
                string key=name.ToUpperInvariant();
                if(key.StartsWith("VBOXGPU_") || key.StartsWith("VBOX_GPU_") || key.StartsWith("DXVK_") || key.StartsWith("VK_"))
                    yield return name;
            }
        }
        static void Run(Profile p) {
            ProcessStartInfo start=new ProcessStartInfo(p.Target,p.Arguments);
            start.WorkingDirectory=Path.GetDirectoryName(p.Target);
            Shared.Require(File.Exists(p.Target),"找不到程序 "+p.Target);
            RestoreWithRetry(p.Target);
            if(!p.Enabled) {
                start.UseShellExecute=false;
                using(Process app=Process.Start(start)) {Update("已使用原始环境启动。");}
                return;
            }
            string id=Shared.Token();
            Journal j=Deploy.Plan(p,id,false);
            string logs=Path.Combine(Path.Combine(Deploy.State,"Logs"),id);
            Directory.CreateDirectory(logs);
            Update("正在连接宿主机 …");
            using(EventWaitHandle done=new EventWaitHandle(false,EventResetMode.ManualReset,@"Local\VBoxGPU.Done."+id))
            try {
                int port=Request(p,id);
                start.UseShellExecute=false;
                var env=start.EnvironmentVariables;
                foreach(string name in new List<string>(GetKeys(env)))env.Remove(name);
                env["VBOX_GPU_HOST"]="10.0.2.2";env["VBOX_GPU_PORT"]=port.ToString();
                env["VBOXGPU_BULK_DIR"]=Data;env["VBOXGPU_DXVK_BATCH"]="1";
                env["VBOXGPU_OVERLAY"]=p.Fast?"1":"0";
                env["VBOXGPU_WIN7_BASIC"]="1";
                env["DXVK_FRAME_RATE"]="60";
                env["VK_ICD_FILENAMES"]=Path.Combine(j.Directory,"vbox_icd.json");
                env["VK_LOADER_LAYERS_DISABLE"]="*";
                env["DXVK_LOG_PATH"]=logs;
                env["VBOXGPU_ICD_LOG"]=Path.Combine(logs,"icd.log");
                Update("正在加载 "+p.Architecture+" · "+p.Target);
                ProcessStartInfo guard=new ProcessStartInfo(Exe,"watch "+Process.GetCurrentProcess().Id+" "+id);
                guard.UseShellExecute=false;
                using(Process watcher=Process.Start(guard)) { Deploy.Install(p,j); }
                using(Process app=Process.Start(start)) {
                    Update((p.Fast?"Fast":"兼容")+" · "+Path.GetFileName(p.Target)+" · 正在运行");
                    if(Window!=null) Window.WindowState=FormWindowState.Minimized;
                    long last=0;
                    int failures=0;
                    while(!app.WaitForExit(220)) {
                        if(Info!=null) Application.DoEvents();
                        if(DateTime.UtcNow.Ticks-last>20000000) {
                            try {
                                Heartbeat(id);
                                failures=File.Exists(DataFile(id,"ready"))?0:failures+1;
                            } catch(IOException) {failures++;}
                              catch(UnauthorizedAccessException) {failures++;}
                            if(failures==3) {
                                const string lost="宿主渲染会话已断开。请关闭应用，重新连接宿主机后再启动。";
                                Update(lost);
                                if(Window!=null)Window.WindowState=FormWindowState.Normal;
                                else if(!Quiet) {
                                    Thread notify=new Thread(delegate(){MessageBox.Show(lost,"VBoxGPU");});
                                    notify.IsBackground=true;notify.Start();
                                }
                            }
                            last=DateTime.UtcNow.Ticks;
                        }
                    }
                    Shared.Log(Deploy.State,"exit="+app.ExitCode+" logs="+logs);
                    ExitCode=app.ExitCode;
                }
            } finally {
                try { RestoreWithRetry(p.Target); } finally {
                    done.Set();Release(id);
                    if(Window!=null) Window.WindowState=FormWindowState.Normal;
                }
            }
            Update("已退出，原始文件已恢复。");
        }
        static int ExitCode;
        static bool Quiet;
        static Label Info;
        static Form Window;
        static void Preset(Profile p) {
            if(Path.GetFileName(p.Target).Equals("ULTRAKILL.exe",StringComparison.OrdinalIgnoreCase)) {
                p.Relative=true;p.Arguments="-force-d3d11 -screen-fullscreen 0 -screen-width 1280 -screen-height 720";
            } else if(Path.GetFileName(p.Target).Equals("Heaven.exe",StringComparison.OrdinalIgnoreCase)) {
                p.Arguments="-data_path ../ -engine_config ../data/heaven_4.0.cfg -system_script heaven/unigine.cpp -sound_app openal -video_app direct3d11 -video_mode -1 -video_width 1280 -video_height 720 -video_fullscreen 0 -extern_define RELEASE";
            }
        }
        static void Guard(Action a) {
            if(Busy)return;
            Busy=true;
            try {Locked(a);}
            catch(Exception e){Update(e.Message);MessageBox.Show(e.Message,"VBoxGPU",MessageBoxButtons.OK,MessageBoxIcon.Warning);}
            finally {Busy=false;}
        }
        static void Gui() {
            Application.EnableVisualStyles();
            Window=new Form(); Shared.Theme(Window,"来宾工具",488);
            Shared.Add(Window,new Label(),"选择应用，或拖入 EXE。启用后请使用带 VBoxGPU 名称的桌面快捷方式。",24,64,614,28);
            ListBox box=(ListBox)Shared.Add(Window,new ListBox(),"",24,100,612,125);
            box.BorderStyle=BorderStyle.FixedSingle;
            TextBox path=(TextBox)Shared.Add(Window,new TextBox(),"",24,235,612,25);path.ReadOnly=true;
            TextBox args=(TextBox)Shared.Add(Window,new TextBox(),"",110,269,526,25);
            Shared.Add(Window,new Label(),"启动参数",24,271,84,26);
            CheckBox mouse=(CheckBox)Shared.Add(Window,new CheckBox(),"相对鼠标（FPS）",200,300,190,30);
            CheckBox fast=(CheckBox)Shared.Add(Window,new CheckBox(),"Fast 直显",24,300,148,30);
            Shared.ActionButton(Window,"打开日志",516,298,120,delegate{Process.Start(Deploy.State);},false);
            Info=(Label)Shared.Add(Window,new Label(),"",24,392,612,46);
            box.SelectedIndexChanged+=delegate {
                Profile p=box.SelectedItem as Profile;
                if(p!=null){path.Text=p.Target;args.Text=p.Arguments;fast.Checked=p.Fast;mouse.Checked=p.Relative;}
            };
            Action<string> refresh=delegate(string id) {
                box.Items.Clear();
                int at=0;
                foreach(Profile p in List()){int n=box.Items.Add(p);if(p.Id==id) at=n;}
                if(box.Items.Count>0)box.SelectedIndex=at;
            };
            Func<Profile> selected=delegate {
                Profile p=box.SelectedItem as Profile;
                Shared.Require(p!=null,"请先选择应用。");
                p.Arguments=args.Text;p.Fast=fast.Checked;p.Relative=mouse.Checked;
                return p;
            };
            Action<string> add=delegate(string file) {
                RestoreWithRetry(Path.GetFullPath(file));
                Profile p=Deploy.Inspect(file,"",false);Preset(p);
                foreach(Profile current in List()) if(String.Equals(current.Target,p.Target,StringComparison.OrdinalIgnoreCase)) {
                    p.Arguments=current.Arguments;p.Fast=current.Fast;p.Relative=current.Relative;p.Enabled=current.Enabled;
                }
                Deploy.Plan(p,Shared.Token(),true);
                string existing=Deploy.Existing(p);
                if(existing!="" && MessageBox.Show(
                    "检测到已有图形组件。仅在运行期间备份并替换以下文件，退出时恢复。请关闭同目录其他程序。是否继续？\n\n"+
                    existing+"\n\n禁用加速后仍会使用这些原有组件。",
                    "文件冲突",MessageBoxButtons.YesNo,MessageBoxIcon.Warning,MessageBoxDefaultButton.Button2)!=DialogResult.Yes) return;
                Register(p);refresh(p.Id);Update("已建立受管快捷方式。重新添加可重新确认文件。");
            };
            Window.AllowDrop=true;
            Window.DragEnter+=delegate(object s,DragEventArgs e){if(e.Data.GetDataPresent(DataFormats.FileDrop))e.Effect=DragDropEffects.Copy;};
            Window.DragDrop+=delegate(object s,DragEventArgs e){Guard(delegate{add(((string[])e.Data.GetData(DataFormats.FileDrop))[0]);});};
            Shared.ActionButton(Window,"添加应用",24,342,110,delegate{Guard(delegate{
                using(OpenFileDialog pick=new OpenFileDialog()) {
                    pick.Filter="应用程序|*.exe";pick.RestoreDirectory=true;
                    if(pick.ShowDialog()==DialogResult.OK)add(pick.FileName);
                }});},false);
            Shared.ActionButton(Window,"启用并保存",143,342,123,delegate{Guard(delegate{
                Profile p=selected();p.Enabled=true;Register(p);refresh(p.Id);Update("快捷方式已启用加速。");});},false);
            Shared.ActionButton(Window,"禁用",275,342,93,delegate{Guard(delegate{
                Profile p=selected();RestoreWithRetry(p.Target);
                p.Enabled=false;Register(p);refresh(p.Id);Update("快捷方式将使用原始环境。");
                string existing=Deploy.Existing(p);
                if(existing!="")MessageBox.Show("已禁用加速。目录中的原有组件仍会生效，可能影响原生启动。\n"+existing,"VBoxGPU");});},false);
            Shared.ActionButton(Window,"恢复文件",377,342,114,delegate{Guard(delegate{Recover();Update("目录已恢复。");});},false);
            Shared.ActionButton(Window,"启动",500,342,136,delegate{ Guard(delegate{Profile p=selected();Register(p);Run(p);});},true);
            Shared.ActionButton(Window,"检查原有组件",24,439,164,delegate{Guard(delegate{
                Profile p=selected();RestoreWithRetry(p.Target);
                string files=Deploy.Existing(p);
                MessageBox.Show(files==""?"未检测到已知同名文件。":"以下原有组件会保留在目录内。禁用加速不会删除它们。\n\n"+files,"VBoxGPU");
            });},false);
            Shared.ActionButton(Window,"移除应用",202,439,130,delegate{Guard(delegate{
                Profile p=selected();
                if(MessageBox.Show("仅移除配置和受管快捷方式？游戏文件和存档将保留。","VBoxGPU",MessageBoxButtons.YesNo)!=DialogResult.Yes)return;
                RestoreWithRetry(p.Target);
                Shared.RemoveLinks(Exe,"launch "+p.Id);
                File.Delete(profilePath(p.Id)+".bak");File.Delete(profilePath(p.Id));
                path.Clear();args.Clear();refresh("");Update("已移除应用。");
            });},false);
            Window.FormClosing+=delegate(object s,FormClosingEventArgs e){if(Busy && e.CloseReason==CloseReason.UserClosing)e.Cancel=true;};
            Guard(delegate{Recover();});
            refresh("");
            if(Deploy.Pending().Length>0)Update("有目录待恢复，其他目录仍可使用。请查看日志。");
            else if(profileWarning!="")Update(profileWarning);
            else Update(Directory.Exists(Data)?"已发现共享目录。启动时将检查连接。":"请在宿主机打开 VBoxGPU Host。");
            Application.Run(Window);
        }
        [STAThread] static int Main(string[] a) {
            try {
                Quiet=Array.IndexOf(a,"--quiet")>=0;
                Directory.CreateDirectory(Deploy.Profiles);
                if(a.Length==0){Gui();return 0;}
                if(a[0]=="watch"){Watch(Int32.Parse(a[1]),a[2]);return 0;}
                Locked(delegate {
                    if(a[0]=="setup" || a[0]=="recover" || a[0]=="restore-all") Recover();
                    if(a[0]=="setup") {
                        Shared.Shortcut("VBoxGPU Guest Tools","",""+Exe);
                        foreach(Profile p in List()) Register(p);
                    } else if(a[0]=="enable"||a[0]=="once"){
                        RestoreWithRetry(Path.GetFullPath(a[1]));
                        Profile p=Deploy.Inspect(a[1],"",false);Preset(p);
                        int n=Array.IndexOf(a,"--args");
                        if(n>=0)p.Arguments=a[n+1];
                        if(Array.IndexOf(a,"--relative")>=0)p.Relative=true;
                        if(Array.IndexOf(a,"--copy")>=0)p.Fast=false;
                        Deploy.Plan(p,Shared.Token(),Array.IndexOf(a,"--backup")>=0);
                        if(a[0]=="enable")Register(p);else Run(p);
                    } else if(a[0]=="disable"){
                        Profile p=Find(a[1]);p.Enabled=false;Register(p);
                    } else if(a[0]=="launch")Run(Find(a[1]));
                    else if(a[0]=="restore-all")foreach(Profile p in List()){p.Enabled=false;Register(p);}
                    else Shared.Require(a[0]=="recover","未知命令。");
                });
                return ExitCode;
            } catch(Exception e) {
                Shared.Log(Deploy.State,e.ToString());
                if((a.Length==0 || a[0]=="launch") && !Quiet)
                    MessageBox.Show(e.Message,"VBoxGPU",MessageBoxButtons.OK,MessageBoxIcon.Warning);
                return 1;
            }
        }
    }
}
