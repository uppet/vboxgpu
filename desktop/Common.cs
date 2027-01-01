using System;
using System.Diagnostics;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Windows.Forms;
using System.Drawing;
using System.Reflection;
using System.Xml.Serialization;
using System.Xml;

namespace VBoxGPU {
    internal static class Shared {
        public const string PackageShare = "VBoxGPU", DataShare = "VBoxGPUData";
        public static readonly string Home = AppDomain.CurrentDomain.BaseDirectory;
#if INSTALL_TEST
        public static readonly string Local = Path.Combine(Home,"Sandbox");
#else
        public static readonly string Local = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),"VBoxGPU");
#endif
        public static string Token() { return Guid.NewGuid().ToString("N"); }
        public static string Hash(string file) {
            using (Stream input = File.OpenRead(file))
            using (SHA256 algo = SHA256.Create())
                return BitConverter.ToString(algo.ComputeHash(input)).Replace("-", "").ToLowerInvariant();
        }
        public static void Require(bool ok, string why) {
            if (!ok) throw new InvalidOperationException(why);
        }
        public static void Publish(string file, string value) {
            string tmp = file+"."+Token()+".tmp";
            File.WriteAllText(tmp, value, new UTF8Encoding(false));
            if (File.Exists(file)) File.Replace(tmp,file,null);
            else File.Move(tmp,file);
        }
        public static void Save<T>(string file, T value) {
            string tmp = file+"."+Token()+".tmp";
            using (FileStream stream = new FileStream(tmp,FileMode.CreateNew,FileAccess.Write,FileShare.None,4096,FileOptions.WriteThrough))
                new XmlSerializer(typeof(T)).Serialize(stream,value);
            if (File.Exists(file)) File.Replace(tmp,file,null);
            else File.Move(tmp,file);
        }
        public static T Read<T>(string file) {
            XmlReaderSettings settings=new XmlReaderSettings();
            settings.XmlResolver=null;
            using(XmlReader reader=XmlReader.Create(file,settings))return (T)new XmlSerializer(typeof(T)).Deserialize(reader);
        }
        public static string Quote(string s) {
            Require(s.IndexOf('"') < 0,"参数含有无效的引号。");
            return "\""+s+"\"";
        }
        public static void Log(string root,string msg) {
            try { File.AppendAllText(Path.Combine(root,"desktop.log"),
                DateTime.Now.ToString("s")+"  "+msg+Environment.NewLine,Encoding.UTF8); } catch(IOException) {}
        }
        public static void NoLink(string path) {
            Require((File.GetAttributes(path) & FileAttributes.ReparsePoint)==0,"不能操作重定向路径 "+path);
        }
        public static Control Add(Control parent,Control c,string label,int x,int y,int w,int h) {
            c.Text=label; c.SetBounds(x,y,w,h); parent.Controls.Add(c); return c;
        }
        public static Button ActionButton(Control f,string text,int x,int y,int w,EventHandler action,bool primary) {
            Button b=(Button)Add(f,new Button(),text,x,y,w,36);
            b.FlatStyle=FlatStyle.Flat; b.FlatAppearance.BorderColor=Color.FromArgb(198,208,218);
            b.ForeColor=primary?Color.White:Color.FromArgb(35,56,74);
            b.BackColor=primary?Color.FromArgb(15,99,114):Color.White;
            b.Click+=action;return b;
        }
        static object Prop(object obj,string name,params object[] args) {
            return obj.GetType().InvokeMember(name,args.Length==0?BindingFlags.GetProperty:BindingFlags.SetProperty,null,obj,args);
        }
        public static void RemoveLinks(string target,string args) {
            Type shell=Type.GetTypeFromProgID("WScript.Shell");
            object ws=Activator.CreateInstance(shell);
            string desktop=Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
            foreach(string file in Directory.GetFiles(desktop,"*VBoxGPU*.lnk")) {
                try {
                    object link=shell.InvokeMember("CreateShortcut",BindingFlags.InvokeMethod,null,ws,new object[]{file});
                    string actual=(string)Prop(link,"Arguments");
                    if(String.Equals((string)Prop(link,"TargetPath"),target,StringComparison.OrdinalIgnoreCase) &&
                        (args==null || actual==args) && (string)Prop(link,"Description")=="VBoxGPU Desktop "+actual)
                        File.Delete(file);
                } catch(System.Reflection.TargetInvocationException) {}
            }
        }
        public static void Shortcut(string name,string args,string icon) {
            Shortcut(name,args,icon,Application.ExecutablePath);
        }
        public static void Shortcut(string name,string args,string icon,string target) {
            string file=Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory),name+".lnk");
            Type shell=Type.GetTypeFromProgID("WScript.Shell");
            object ws=Activator.CreateInstance(shell);
            object link=shell.InvokeMember("CreateShortcut",BindingFlags.InvokeMethod,null,ws,new object[]{file});
            if(File.Exists(file)) {
                if((string)Prop(link,"Description")!="VBoxGPU Desktop "+args) {
                    Shared.Require(args.StartsWith("launch ")&&!name.EndsWith(args.Substring(7,5)),"存在同名快捷方式，未覆盖 "+file);
                    Shortcut(name+" "+args.Substring(7,5),args,icon,target);return;
                }
            }
            Prop(link,"TargetPath",target);
            Prop(link,"Arguments",args);
            Prop(link,"WorkingDirectory",Path.GetDirectoryName(target));
            Prop(link,"IconLocation",icon+",0");
            Prop(link,"Description","VBoxGPU Desktop "+args);
            link.GetType().InvokeMember("Save",BindingFlags.InvokeMethod,null,link,null);
        }
        public static void Theme(Form f,string role,int height) {
            f.Text="VBoxGPU  /  "+role;
            f.Font=new Font("Microsoft YaHei UI",9.5F);
            f.BackColor=Color.FromArgb(246,248,250); f.ForeColor=Color.FromArgb(24,46,65);
            f.FormBorderStyle=FormBorderStyle.FixedSingle;f.MaximizeBox=false;
            f.ClientSize=new Size(660,height); f.StartPosition=FormStartPosition.CenterScreen;
            Control h=Add(f,new Label(),"VBoxGPU    ·    "+role,22,18,600,36);
            h.Font=new Font(f.Font.FontFamily,15,FontStyle.Bold);
        }
    }
}
