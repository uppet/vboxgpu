using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows.Automation;
using System.Collections.Generic;
using System.Text;
using System.Threading;
using System.Text.RegularExpressions;

namespace VBoxGPU {
    internal sealed class VM {
        public string Name,Identity,VBox;
        public Process Process;
        public IntPtr Window;
        public string Owner { get {return Process.Id+"-"+Window.ToInt64();} }
        public override string ToString(){return Name;}
        public bool Alive {
            get {
                // Qt popups can temporarily become Process.MainWindowHandle.
                uint owner;
                return !Process.HasExited && GetWindowThreadProcessId(Window,out owner)!=0 && owner==Process.Id;
            }
        }
        [DllImport("user32.dll")]static extern uint GetWindowThreadProcessId(IntPtr h,out uint pid);
        public string Manage(string arguments) {
            ProcessStartInfo si=new ProcessStartInfo(VBox,arguments);
            si.UseShellExecute=false;si.CreateNoWindow=true;
            si.RedirectStandardOutput=true;si.RedirectStandardError=true;
            si.StandardOutputEncoding=Encoding.UTF8;
            si.EnvironmentVariables["VBOX_CLI_LANGUAGE"]="C";
            using(Process run=System.Diagnostics.Process.Start(si)){
                var errors=new StringBuilder();
                var output=new StringBuilder();
                run.OutputDataReceived+=delegate(object sender,DataReceivedEventArgs e){if(e.Data!=null)output.AppendLine(e.Data);};
                run.ErrorDataReceived+=delegate(object sender,DataReceivedEventArgs e){if(e.Data!=null)errors.AppendLine(e.Data);};
                run.BeginOutputReadLine();run.BeginErrorReadLine();
                if(!run.WaitForExit(8000)) {
                    try {run.Kill();}catch(InvalidOperationException){}
                    throw new TimeoutException("VirtualBox 管理命令超时，请检查虚拟机状态。");
                }
                run.WaitForExit();
                Shared.Require(run.ExitCode==0,"VirtualBox "+errors.ToString().Trim());
                string result=output.ToString();
                return result;
            }
        }
        public static List<VM> Running() {
            List<VM> result=new List<VM>();
            foreach(Process p in System.Diagnostics.Process.GetProcessesByName("VirtualBoxVM")){
                try {
                    if(p.MainWindowHandle==IntPtr.Zero) continue;
                    VM vm=new VM();
                    vm.Process=p;vm.Window=p.MainWindowHandle;
                    vm.VBox=Path.Combine(Path.GetDirectoryName(p.MainModule.FileName),"VBoxManage.exe");
                    foreach(Match m in Regex.Matches(vm.Manage("list runningvms"),"(?m)^\"(.+)\" \\{([a-f0-9-]{36})\\}")){
                        string name=m.Groups[1].Value;
                        if(!p.MainWindowTitle.StartsWith(name+" [",StringComparison.OrdinalIgnoreCase)) continue;
                        Shared.Require(vm.Name==null,"无法唯一识别虚拟机。");
                        vm.Name=name;vm.Identity=m.Groups[2].Value;
                    }
                    if(vm.Name!=null)result.Add(vm);
                } catch(System.ComponentModel.Win32Exception) {}
            }
            return result;
        }
        public string Info(){return Manage("showvminfo "+Identity+" --machinereadable");}
        public void Remove(string name,string ours) {
            if(Process.HasExited)return;
            string info=Info();
            Match m=Regex.Match(info,"(?m)^SharedFolderNameTransientMapping(\\d+)=\""+name+"\"");
            if(!m.Success)return;
            string path=Regex.Match(info,"(?m)^SharedFolderPathTransientMapping"+m.Groups[1].Value+"=\"(.*)\"").Groups[1].Value.Replace("\\\\","\\");
            Shared.Require(String.Equals(path,ours,StringComparison.OrdinalIgnoreCase),"共享名已被占用，请检查 "+name);
            Manage("sharedfolder remove "+Identity+" --name "+name+" --transient");
        }
        public void Mount(string name,string path,bool ro) {
            Remove(name,path);
            Shared.Require(!Regex.IsMatch(Info(),"(?mi)^SharedFolderName\\w+=\""+name+"\""),"共享名冲突 "+name);
            Manage("sharedfolder add "+Identity+" --name "+name+" --hostpath "+Shared.Quote(path)+" --transient"+(ro?" --readonly":""));
        }
        public void Focus() {
            if(!Alive)return;
            if(IsIconic(Window))ShowWindow(Window,9);
            SetForegroundWindow(Window);
        }
        [DllImport("user32.dll")]static extern bool SetForegroundWindow(IntPtr window);
        [DllImport("user32.dll")]static extern bool IsIconic(IntPtr window);
        [DllImport("user32.dll")]static extern bool ShowWindow(IntPtr window,int cmd);
        static AutomationElement Child(AutomationElement parent,string cls) {
            AutomationElement child=parent.FindFirst(TreeScope.Children,new PropertyCondition(AutomationElement.ClassNameProperty,cls));
            Shared.Require(child!=null,"未找到 VirtualBox 菜单 "+cls);
            return child;
        }
        public void Mouse(string marker,bool restore) {
            // Qt creates the popup asynchronously. Re-read the toggle state on
            // every attempt, including when Invoke succeeded before a timeout.
            for(int attempt=0;;attempt++) {
                try { MouseOnce(marker,restore);return; }
                catch(Exception) {
                    if(attempt>=2 || !Alive)throw;
                    Thread.Sleep(300);
                }
            }
        }
        void MouseOnce(string marker,bool restore) {
            if(!Alive)return;
            if(restore) {
                if(!File.Exists(marker))return;
                if(File.ReadAllText(marker)!=Owner) {
                    File.Delete(marker); // Never toggle a different VM window.
                    return;
                }
            }
            var root=AutomationElement.FromHandle(Window);
            var input=Child(Child(root,"UIMenuBar"),"UIActionMenuRuntimeInput");
            var menu=(ExpandCollapsePattern)input.GetCurrentPattern(ExpandCollapsePattern.Pattern);
            Shared.Require(menu.Current.ExpandCollapseState==ExpandCollapseState.Collapsed,"请关闭 VirtualBox 输入菜单");
            try{
                menu.Expand(); Thread.Sleep(300);
                var item=Child(Child(input,"UIMenu"),"UIActionToggleRuntimeMouseIntegration");
                var toggle=(TogglePattern)item.GetCurrentPattern(TogglePattern.Pattern);
                var wanted=restore?ToggleState.On:ToggleState.Off;
                Shared.Require(toggle.Current.ToggleState!=ToggleState.Indeterminate,"无法读取鼠标集成状态。");
                if(toggle.Current.ToggleState!=wanted) {
                    if(!restore) Shared.Publish(marker,Owner);
                    ((InvokePattern)item.GetCurrentPattern(InvokePattern.Pattern)).Invoke();
                    Thread.Sleep(200);
                    Shared.Require(toggle.Current.ToggleState==wanted,"请检查 VirtualBox 鼠标集成。");
                }
                if(restore) File.Delete(marker);
            } finally {if(menu.Current.ExpandCollapseState!=ExpandCollapseState.Collapsed)menu.Collapse();}
        }
    }

    // Only the renderer is a job member. Closing the manager also closes
    // the last job handle even if the manager itself crashes.
    internal sealed class ChildJob : IDisposable {
        [DllImport("kernel32.dll")]static extern IntPtr CreateJobObject(IntPtr security,string name);
        [DllImport("kernel32.dll")]static extern bool SetInformationJobObject(IntPtr job,int kind,IntPtr data,uint size);
        [DllImport("kernel32.dll")]static extern bool AssignProcessToJobObject(IntPtr job,IntPtr process);
        [DllImport("kernel32.dll")]static extern bool CloseHandle(IntPtr handle);
        [DllImport("user32.dll")]static extern bool EnumWindows(EnumProc proc,IntPtr lParam);
        [DllImport("user32.dll")]static extern uint GetWindowThreadProcessId(IntPtr h,out uint pid);
        [DllImport("user32.dll",CharSet=CharSet.Unicode)]static extern int GetClassName(IntPtr h,StringBuilder text,int n);
        [DllImport("user32.dll")]static extern bool PostMessage(IntPtr h,uint message,IntPtr wParam,IntPtr lParam);
        delegate bool EnumProc(IntPtr h, IntPtr l);
        IntPtr job;
        Process child;
        public void Own(Process p) {
            child=p;
            job=CreateJobObject(IntPtr.Zero,null);
            // JOBOBJECT_EXTENDED_LIMIT_INFORMATION on Win64. LimitFlags in
            // BasicLimitInformation at offset 16, JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.
            byte[] data=new byte[144];data[17]=0x20;
            IntPtr buf=Marshal.AllocHGlobal(data.Length);
            try {
                Marshal.Copy(data,0,buf,data.Length);
                Shared.Require(IntPtr.Size==8 && job!=IntPtr.Zero &&
                    SetInformationJobObject(job,9,buf,(uint)data.Length)&&AssignProcessToJobObject(job,p.Handle),"无法托管渲染进程。");
            } finally { Marshal.FreeHGlobal(buf); }
        }
        public void Dispose() {
            try {
                if(child!=null&&!child.HasExited) {
                    EnumWindows(delegate(IntPtr h, IntPtr l) {
                        uint pid; GetWindowThreadProcessId(h,out pid);
                        if(pid==child.Id) {
                            StringBuilder title=new StringBuilder(100);
                            GetClassName(h,title,title.Capacity);
                            if(title.ToString()=="VBoxGPUBridgeServer")PostMessage(h,16,IntPtr.Zero,IntPtr.Zero);
                        }
                        return true;
                    },IntPtr.Zero);
                    if(!child.WaitForExit(4500))child.Kill();
                }
                if(child!=null)child.WaitForExit();
            } finally {if(job!=IntPtr.Zero)CloseHandle(job);}
        }
    }
}
