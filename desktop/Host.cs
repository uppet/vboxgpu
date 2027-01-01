using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows.Forms;

namespace VBoxGPU {
    sealed class Broker {
        public static readonly string Root=Path.Combine(Shared.Local,"Host");
        readonly string guest=Path.Combine(Shared.Home,"Guest");
        readonly string renderer=Path.Combine(Shared.Home,"vbox_host_server.exe");
        readonly VM vm;
        readonly string state, data, mouse, previous;
        readonly Action<string> status;
        public volatile bool Stop,Active;
        string signature;
        public Broker(VM machine, Action<string> update) {
            vm=machine;status=update;
            state=Path.Combine(Root,vm.Identity);
            data=Path.Combine(state,"Exchange");
            mouse=Path.Combine(state,"mouse.owner");
            previous=Path.Combine(state,"package.owner");
        }
        string warning="";
        void Display(string line){status(line+(warning==""?"":"\n"+warning));}
        void Note(string line){Shared.Log(Root,vm.Name+"  "+line);Display(line);}
        void Warn(string line){warning=line;Shared.Log(Root,vm.Name+"  "+line);status(line);}
        void ResetMouse() {
            try {
                if(File.Exists(mouse)) {
                    vm.Mouse(mouse,true);
                    if(!File.Exists(mouse)) Shared.Log(Root,"Restored mouse integration "+vm.Name);
                }
            }
            catch(Exception e){Warn("鼠标集成需要检查 · "+e.Message);}
        }
        void Cleanup(string share,string path) {
            try{vm.Remove(share,path);}catch(Exception e){Note(e.Message);}
        }
        static void Drop(string path) {
            try {File.Delete(path);}catch(IOException){}catch(UnauthorizedAccessException){}
        }
        static void Reply(string prefix,string message) {
            string temp=prefix+"."+Shared.Token();
            using(FileStream f=new FileStream(temp,FileMode.CreateNew,FileAccess.Write,FileShare.None)){
                byte[] bytes=Encoding.UTF8.GetBytes(message);
                f.Write(bytes,0,bytes.Length);
            }
            File.Move(temp,prefix+".ready");
        }
        public void Listen() {
            bool pkg=false,exchange=false;
            try {
                Directory.CreateDirectory(data); Shared.NoLink(data);
                Shared.Require(File.Exists(renderer),"渲染器缺失，请重新解压完整运行包。");
                signature=Shared.Hash(Path.Combine(guest,"runtime.txt"));
                Shared.Require(signature==File.ReadAllText(Path.Combine(Shared.Home,"runtime.id")).Trim(),"两端运行库不匹配。");
                string info=vm.Info();
                Shared.Require(info.Contains("VMState=\"running\""),"请先恢复虚拟机运行。");
                Shared.Require(info.Contains("nic1=\"nat\""),"请将网卡 1 设为默认 NAT。");
                Shared.Require(Regex.IsMatch(info,@"GuestAdditionsRunLevel=[123]"),"请登录虚拟机并检查 Guest Additions。");
                ResetMouse();
                if(File.Exists(previous)) {
                    string old=File.ReadAllText(previous);
                    if(!String.Equals(old,guest,StringComparison.OrdinalIgnoreCase))vm.Remove(Shared.PackageShare,old);
                }
                vm.Mount(Shared.PackageShare,guest,true);pkg=true;
                Shared.Publish(previous,guest);
                vm.Mount(Shared.DataShare,data,false);exchange=true;
                foreach(string file in Directory.GetFiles(data,"vg-*.tmp"))
                    if(Regex.IsMatch(Path.GetFileName(file),"^vg-[a-f0-9]{16}-[ud]\\.tmp$"))Drop(file);
                Note("已连接 "+vm.Name+"    ·    等待应用启动");
                int checks=0;
                while(!Stop && vm.Alive) {
                    if(++checks%15==0) {
                        foreach(string stale in Directory.GetFiles(data)) {
                            if(Regex.IsMatch(Path.GetFileName(stale),"^[a-f0-9]{32}[.](live|ready|stop|request)$") &&
                                File.GetLastWriteTimeUtc(stale)<DateTime.UtcNow.AddMinutes(-2)) Drop(stale);
                        }
                    }
                    foreach(string file in Directory.GetFiles(data,"*.request")) {
                        string id=Path.GetFileNameWithoutExtension(file);
                        if(!Regex.IsMatch(id,"^[a-f0-9]{32}$"))continue;
                        string prefix=Path.Combine(data,id);
                        try {
                            if(File.Exists(prefix+".stop")||File.Exists(prefix+".ready")||
                                DateTime.UtcNow-File.GetLastWriteTimeUtc(file)>TimeSpan.FromMinutes(1))continue;
                            Shared.NoLink(file);Shared.Require(new FileInfo(file).Length<256,"请求长度无效。");
                            string[] request=File.ReadAllText(file).Split('|');
                            Shared.Require(request.Length==6&&request[0]=="VG1"&&request[1]==signature,"版本不匹配，请重新安装 Guest Tools。");
                            Shared.Require((request[2]=="x64"||request[2]=="x86")&&
                                (request[3]=="fast"||request[3]=="copy")&&
                                (request[4]=="mouse"||request[4]=="keep")&&
                                Regex.IsMatch(request[5],"^[a-f0-9]{32}$"),"不支持此请求。");
                            Active=true;
                            Serve(prefix,request);
                        } catch(Exception e) {
                            Note("连接失败 · "+e.Message);
                            try{if(!File.Exists(prefix+".ready"))Reply(prefix,e.Message);}catch(IOException){}
                        } finally {
                            Active=false;Drop(file);
                            if(File.Exists(prefix+".stop")){
                                Drop(prefix+".ready");Drop(prefix+".live");Drop(prefix+".stop");
                            }
                        }
                    }
                    Thread.Sleep(350);
                }
            } catch(Exception e) {Note(e.Message);}
            finally {
                ResetMouse();
                if(exchange)Cleanup(Shared.DataShare,data);
                if(pkg)Cleanup(Shared.PackageShare,guest);
                Shared.Log(Root,"Disconnected "+vm.Name);
            }
        }
        void Serve(string prefix,string[] request) {
            warning="";
            bool fast=request[3]=="fast";
            string stamp=DateTime.Now.ToString("yyyyMMdd-HHmmss")+"-"+Shared.Token().Substring(0,6);
            string work=Path.Combine(state,stamp);
            Directory.CreateDirectory(work);
            int port;
            TcpListener probe=new TcpListener(IPAddress.Loopback,0);
            probe.Start();port=((IPEndPoint)probe.LocalEndpoint).Port;probe.Stop();
            ProcessStartInfo si=new ProcessStartInfo(renderer,port.ToString());
            si.UseShellExecute=false;si.WorkingDirectory=work;si.CreateNoWindow=true;
            si.RedirectStandardError=true;si.RedirectStandardOutput=true;
            var env=si.EnvironmentVariables;
            List<string> inherited=new List<string>();
            foreach(string key in env.Keys)if(key.ToUpperInvariant().StartsWith("VBOXGPU_")||key.ToUpperInvariant().StartsWith("VK_"))inherited.Add(key);
            foreach(string key in inherited)env.Remove(key);
            env["VBOXGPU_LOOPBACK_ONLY"]="1";env["VBOXGPU_LOW_LATENCY"]="1";
            env["VBOXGPU_QUIET_TIMING"]="1";env["VBOXGPU_BULK_DIR"]=data;
            env["VBOXGPU_MAX_SESSIONS"]="1";
            env["VBOXGPU_PIPELINE_CACHE"]=Path.Combine(state,request[5]+".cache");
            if(request[2]=="x86")env["VBOXGPU_LARGE_UPLOADS"]="1";
            env["VBOXGPU_OVERLAY_VM"]=fast?vm.Window.ToInt64().ToString():"0";
            if(fast)env["VBOXGPU_OVERLAY_IMMEDIATE"]="1";
            Note("正在启动渲染器 · "+request[2]);
            try {
                using(var log=new StreamWriter(Path.Combine(work,"renderer.log"),false,Encoding.UTF8))
                using(var ready=new ManualResetEvent(false))
                using(var p=new Process())
                using(var job=new ChildJob()) {
                    p.StartInfo=si;
                    string mode=fast?"等待 Fast 画面":"兼容回传";
                    DataReceivedEventHandler read=delegate(object sender,DataReceivedEventArgs a){
                        if(a.Data==null)return;
                        lock(log) {
                            try {log.WriteLine(a.Data);}
                            catch(IOException) {}
                            catch(ObjectDisposedException) {return;}
                            if(a.Data.Contains("Listening on port " + port))ready.Set();
                            string changed=null;
                            if(a.Data.StartsWith("[Overlay] swapchain"))mode=a.Data.Contains("IMMEDIATE")?"Fast":"同步直显";
                            if(a.Data.StartsWith("[Overlay] visible"))changed=mode;
                            if(a.Data.StartsWith("[Overlay] fallback"))changed="正在回传";
                            if(changed!=null)Display(vm.Name+"    ·    "+changed);
                        }
                    };
                    p.OutputDataReceived+=read;p.ErrorDataReceived+=read;
                    p.Start();job.Own(p);p.BeginErrorReadLine();p.BeginOutputReadLine();
                    for(int i=0;i<100 && !p.HasExited && !Stop && !ready.WaitOne(100);i++) {}
                    Shared.Require(!Stop && !p.HasExited && ready.WaitOne(0),"渲染器启动失败，检查 Vulkan 驱动和日志。");
                    vm.Focus();
                    if(request[4]=="mouse") {
                        try {
                            vm.Mouse(mouse,false);
                            Shared.Log(Root,"Relative mouse active "+vm.Name);
                        }
                        catch(Exception e){Warn("请手动关闭鼠标集成 · "+e.Message);}
                    }
                    Reply(prefix,port.ToString());
                    Note(vm.Name+"    ·    "+mode+"    ·    "+request[2]);
                    Stopwatch idle=Stopwatch.StartNew();
                    DateTime heartbeat=DateTime.MinValue;
                    bool paused=false;
                    long nextCheck=10;
                    while(!Stop && !p.HasExited && vm.Alive && !File.Exists(prefix+".stop")) {
                        DateTime write=File.GetLastWriteTimeUtc(prefix+".live");
                        if(heartbeat!=write) {
                            heartbeat=write;idle.Restart();nextCheck=10;
                            if(paused) {paused=false;Note(vm.Name+" · 已恢复 · "+mode);}
                        }
                        if(idle.Elapsed.TotalSeconds>=nextCheck) {
                            nextCheck+=5;
                            string info=vm.Info();
                            if(info.Contains("VMState=\"paused\"")) {
                                if(!paused)Note("虚拟机已暂停，保留渲染会话。");
                                paused=true;idle.Restart();nextCheck=5;
                            } else if(paused) {
                                paused=false;idle.Restart();nextCheck=10;Note("等待虚拟机恢复通信。");
                            }
                        }
                        if(idle.Elapsed.TotalSeconds>40){Warn("来宾失去响应，请重新启动应用。");break;}
                        Thread.Sleep(350);
                    }
                    if(p.HasExited && !File.Exists(prefix+".stop"))Warn("渲染器意外退出，请重新启动应用。");
                }
            } finally {
                Drop(prefix+".ready");
                ResetMouse();
                Note("已连接 "+vm.Name+"    ·    等待应用启动");
            }
        }
    }

    internal static class Manager {
        static Form window;
        static ComboBox list;
        static Label message;
        static Button connect;
        static Thread worker;
        static Broker broker;
        static volatile bool closing;
        static string requested;
        static EventWaitHandle halt;
        static void Display(string text) {
            if(!closing && window.IsHandleCreated) {
                try {window.BeginInvoke(new Action(delegate{message.Text=text;}));}
                catch(InvalidOperationException){}
            }
        }
        static void Connect() {
            if(worker!=null&&worker.IsAlive) {
                if(!broker.Active || MessageBox.Show("断开连接会中断当前图形会话。继续？","VBoxGPU",MessageBoxButtons.YesNo)==DialogResult.Yes)
                    broker.Stop=true;
                return;
            }
            VM vm=list.SelectedItem as VM;
            if(vm==null)return;
            message.Text="正在连接 "+vm.Name;
            try {Shared.Publish(Path.Combine(Broker.Root,"paired"),vm.Identity);}
            catch(Exception e) {message.Text=e.Message;return;}
            broker=new Broker(vm,Display);
            worker=new Thread(broker.Listen);worker.Start();
            list.Enabled=false;connect.Text="断开连接";
        }
        static void Refresh() {
            if(worker!=null&&worker.IsAlive)return;
            list.Items.Clear();
            try {
                string pref=Path.Combine(Broker.Root,"paired");
                string saved=File.Exists(pref)?File.ReadAllText(pref):"";
                foreach(VM vm in VM.Running()){
                    list.Items.Add(vm);
                    if(requested==vm.Name||requested==vm.Identity||(requested==null&&saved==vm.Identity))list.SelectedItem=vm;
                }
                if(list.SelectedItem!=null) { Connect();return; }
                if(list.Items.Count>0)list.SelectedIndex=0;
                message.Text=list.Items.Count>0?"请选择可信虚拟机，首次连接后将记住它。":"请启动 VirtualBox 虚拟机，登录桌面后点刷新。";
            } catch(Exception e) {message.Text=e.Message;}
        }
        [STAThread]static int Main(string[] a) {
            Directory.CreateDirectory(Broker.Root);
            if(a.Length==1&&a[0]=="--shortcut") {
                try { Shared.Shortcut("VBoxGPU Host","",Application.ExecutablePath);return 0; }
                catch(Exception e){Shared.Log(Broker.Root,e.Message);return 1;}
            }
            using(Mutex m=new Mutex(true,@"Local\VBoxGPU.Desktop.Host.v1",out boolFirst)) {
                if(!boolFirst) {
                    if(Array.IndexOf(a,"--stop")>=0) EventWaitHandle.OpenExisting(@"Local\VBoxGPU.Desktop.Quit").Set();
                    else MessageBox.Show("VBoxGPU Host 已在运行。");
                    return 0;
                }
                if(Array.IndexOf(a,"--stop")>=0)return 0;
                halt=new EventWaitHandle(false,EventResetMode.ManualReset,@"Local\VBoxGPU.Desktop.Quit");
                if(a.Length==2&&a[0]=="--vm")requested=a[1];
                Application.EnableVisualStyles();
                window=new Form();Shared.Theme(window,"宿主机",340);
                Shared.Add(window,new Label(),"连接你的 VirtualBox 虚拟机。请只选择本机可信的来宾。",24,64,610,26);
                list=(ComboBox)Shared.Add(window,new ComboBox(),"",24,99,330,32);
                list.DropDownStyle=ComboBoxStyle.DropDownList;
                Shared.ActionButton(window,"刷新",372,95,98,delegate{Refresh();},false);
                connect=Shared.ActionButton(window,"连接",482,95,154,delegate{Connect();},true);
                message=(Label)Shared.Add(window,new Label(),"正在检测 …",24,152,612,56);
                Shared.Add(window,new Label(),@"首次在虚拟机中按 Win + R，运行  \\VBOXSVR\VBoxGPU\Install.cmd",24,220,618,26);
                Shared.Add(window,new Label(),"之后请用来宾桌面的 VBoxGPU 快捷方式启动应用。",24,248,618,26);
                Shared.ActionButton(window,"打开日志",24,286,142,delegate{Process.Start(Broker.Root);},false);
                Shared.ActionButton(window,"创建桌面快捷方式",179,286,180,delegate{
                    try {Shared.Shortcut("VBoxGPU Host","",Application.ExecutablePath);message.Text="已创建 VBoxGPU Host 桌面快捷方式。";}
                    catch(Exception e){message.Text=e.Message;}
                },false);
                int retry=0;
                var timer=new System.Windows.Forms.Timer();timer.Interval=400;
                timer.Tick+=delegate{
                    if(halt.WaitOne(0)) {closing=true;window.Close();return;}
                    if(worker==null && list.Items.Count==0 && ++retry%10==0)Refresh();
                    if(worker!=null&&!worker.IsAlive){worker=null;list.Enabled=true;connect.Text="连接";
                        if(broker.Stop) message.Text="连接已断开。";
                        else if(list.SelectedItem!=null && !((VM)list.SelectedItem).Alive)
                            message.Text="虚拟机已关闭或窗口已更换。请刷新。";}
                };
                window.Shown+=delegate{timer.Start();Refresh();};
                window.FormClosing+=delegate(object sender,FormClosingEventArgs e) {
                    if(!closing&&broker!=null&&broker.Active&&e.CloseReason==CloseReason.UserClosing &&
                        MessageBox.Show("仍有应用正在加速，确定中断？","VBoxGPU",MessageBoxButtons.YesNo)!=DialogResult.Yes)
                        {e.Cancel=true;return;}
                    closing=true;
                    if(broker!=null)broker.Stop=true;
                };
                Application.Run(window);
                if(worker!=null)worker.Join();
            }
            return 0;
        }
        static bool boolFirst;
    }
}
