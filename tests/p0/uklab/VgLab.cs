using System;
using System.IO;
using System.Text;
using System.Globalization;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.SceneManagement;
using UnityEngine.UI;

public sealed partial class VgLab : MonoBehaviour {
    static VgLab instance;
    string dir;
    static readonly Dictionary<string,object> prefs = new Dictionary<string,object>();
    static readonly HashSet<KeyCode> held = new HashSet<KeyCode>();
    static readonly HashSet<KeyCode> down = new HashSet<KeyCode>(), up = new HashSet<KeyCode>();
    static float dx,dy;
    static readonly CultureInfo ci = CultureInfo.InvariantCulture;

    // Read existing preferences but keep all demo script writes session-local.
    public static void SetInt(string k,int v) { prefs[k]=v; }
    public static void SetFloat(string k,float v) { prefs[k]=v; }
    public static void SetString(string k,string v) { prefs[k]=v; }
    public static void DeleteKey(string k) { prefs[k]=null; }
    public static void Save() {}
    public static bool HasKey(string k) { return prefs.ContainsKey(k) ? prefs[k]!=null : PlayerPrefs.HasKey(k); }
    public static int GetInt(string k) { return GetInt(k,0); }
    public static int GetInt(string k,int v) { return prefs.ContainsKey(k) ? (prefs[k] is int ? (int)prefs[k] : v) : PlayerPrefs.GetInt(k,v); }
    public static float GetFloat(string k,float v) { return prefs.ContainsKey(k) ? (prefs[k] is float ? (float)prefs[k] : v) : PlayerPrefs.GetFloat(k,v); }
    public static string GetString(string k) { return prefs.ContainsKey(k) ? (prefs[k] as string ?? "") : PlayerPrefs.GetString(k); }

    public static bool GetKey(KeyCode key) { return held.Contains(key) || !Auto && Input.GetKey(key); }
    public static bool GetKeyDown(KeyCode key) { return down.Contains(key) || !Auto && Input.GetKeyDown(key); }
    public static bool GetKeyUp(KeyCode key) { return up.Contains(key) || !Auto && Input.GetKeyUp(key); }
    static float Axis(string axis,float value) {
        if (Auto) value=0;
        if (axis=="Mouse X") return value+dx;
        if (axis=="Mouse Y") return value+dy;
        if (axis=="Horizontal" && (held.Contains(KeyCode.A)||held.Contains(KeyCode.D))) return held.Contains(KeyCode.A)?-1:1;
        if (axis=="Vertical" && (held.Contains(KeyCode.W)||held.Contains(KeyCode.S))) return held.Contains(KeyCode.S)?-1:1;
        return value;
    }
    public static float GetAxis(string k) { return Axis(k,Input.GetAxis(k)); }
    public static float GetAxisRaw(string k) { return Axis(k,Input.GetAxisRaw(k)); }
    public static void Boot() {
        if (instance) return;
        string root=Environment.GetEnvironmentVariable("VG_LAB_DIR");
        if (String.IsNullOrEmpty(root)) return;
        var go=new GameObject("VBoxGPU lab");
        DontDestroyOnLoad(go);
        instance=go.AddComponent<VgLab>();
        instance.dir=root;
        Application.runInBackground=true;
        long hz;QueryPerformanceFrequency(out hz);
        instance.Log("ready "+Application.unityVersion+" hz="+hz);
        SceneManager.sceneLoaded += (s,m)=>instance.Loaded(s.name);
    }
    [DllImport("kernel32.dll")] static extern bool QueryPerformanceCounter(out long t);
    [DllImport("kernel32.dll")] static extern bool QueryPerformanceFrequency(out long hz);
    void Log(string text) {
        long t;
        if (!text.StartsWith("> ") && text!="stopped" && text!="manual" && QueryPerformanceCounter(out t)) text+=" qpc="+t;
        string line=Time.frameCount+" "+Time.realtimeSinceStartup.ToString("F3",ci)+" "+text;
        Debug.Log("[VgLab] "+line);
        File.AppendAllText(Path.Combine(dir,"events.log"),line+"\n");
    }
    static string Pos(Vector3 v) { return String.Format(ci,"{0:F2} {1:F2} {2:F2}",v.x,v.y,v.z); }
    static string Status() {
        var player=FindObjectOfType<NewMovement>();
        var cam=Camera.main;
        var stats=FindObjectOfType<StatsManager>();
        return SceneManager.GetActiveScene().name+" diff="+GetInt("Diff",2)+" "+Screen.width+"x"+Screen.height+
          " scale="+Time.timeScale+" player="+(player?Pos(player.transform.position):"none")+
          " aim="+(cam?Pos(cam.transform.forward):"none")+" hp="+(player?player.hp:-1)+
          " live="+Live()+" kills="+(stats?stats.kills:-1)+
          " revolver="+(FindObjectOfType<Revolver>()!=null);
    }
    static int Live() {
        int count=0;
        foreach(var enemy in FindObjectsOfType<EnemyIdentifier>())
            if(!enemy.dead && enemy.isActiveAndEnabled)count++;
        return count;
    }
    static bool Test(string what) {
        switch(what){
        case "floor":
            var pl=FindObjectOfType<NewMovement>();
            return pl && pl.activated && pl.transform.position.y<0 && !pl.dead;
        case "revolver":return FindObjectOfType<Revolver>()!=null;
        case "enemies":return Live()>0;
        case "kill":
            var stats=FindObjectOfType<StatsManager>();
            return stats && stats.kills>0;
        case "punch":
            foreach(var text in FindObjectsOfType<Text>())
                if(text.enabled && text.text.Contains("PUNCH"))return true;
            return false;
        default:throw new ArgumentException("unknown condition "+what);
        }
    }
    static string Tree(Transform t) {
        string name=t.name;
        while (t.parent) { t=t.parent; name=t.name+"/"+name; }
        return name;
    }
    void Inspect(string kind) {
        var b=new StringBuilder();
        b.AppendLine(Status());
        if (kind=="ui") {
            foreach(var t in FindObjectsOfType<Text>()) {
                if (!t.enabled || String.IsNullOrEmpty(t.text)) continue;
                b.AppendLine(Tree(t.transform)+" | "+(t.font?t.font.name:"none")+" "+t.fontSize+" "+t.material.name+
                    " rect="+t.rectTransform.rect+" scale="+t.transform.lossyScale+" color="+t.color+" | "+t.text);
            }
            foreach(var t in FindObjectsOfType<TMPro.TMP_Text>())
                if(t.enabled) b.AppendLine(Tree(t.transform)+" TMP "+t.fontSize+" | "+t.text);
            foreach(var c in FindObjectsOfType<Camera>())
                b.AppendLine(c.name+" depth="+c.depth+" target="+(c.targetTexture?c.targetTexture.width+"x"+c.targetTexture.height:"screen"));
        } else {
            foreach(var t in Resources.FindObjectsOfTypeAll<MonoBehaviour>()) {
                if(!t || t.gameObject.scene!=SceneManager.GetActiveScene()) continue;
                if(!(t is ActivateArena || t is ActivateNextWave || t is CheckPoint || t is WeaponPickUp ||
                     t is EnemyIdentifier || t is PlayerActivator)) continue;
                var col=t.GetComponent<Collider>();
                b.AppendLine(t.GetType().Name+" "+(t.isActiveAndEnabled?"active":"off")+" "+t.GetInstanceID()+
                    " "+Pos(col && col.enabled && t.isActiveAndEnabled ? col.bounds.center : t.transform.position)+" "+Tree(t.transform));
            }
        }
        File.WriteAllText(Path.Combine(dir,kind+".txt"),b.ToString());
    }

    // Capture the GDI surface actually written by the W7 ICD (Unity readback is a different path).
    [DllImport("user32.dll")] static extern IntPtr GetActiveWindow();
    [DllImport("user32.dll")] static extern IntPtr GetDC(IntPtr w);
    [DllImport("user32.dll")] static extern int ReleaseDC(IntPtr w,IntPtr dc);
    [DllImport("gdi32.dll")] static extern IntPtr CreateCompatibleDC(IntPtr dc);
    [DllImport("gdi32.dll")] static extern IntPtr CreateDIBSection(IntPtr dc,int[] info,uint use,out IntPtr pixels,IntPtr file,uint off);
    [DllImport("gdi32.dll")] static extern IntPtr SelectObject(IntPtr dc,IntPtr obj);
    [DllImport("gdi32.dll")] static extern bool DeleteObject(IntPtr obj);
    [DllImport("gdi32.dll")] static extern bool DeleteDC(IntPtr dc);
    [DllImport("gdi32.dll")] static extern bool BitBlt(IntPtr dst,int x,int y,int w,int h,IntPtr src,int sx,int sy,int rop);
    [DllImport("gdi32.dll")] static extern bool GdiFlush();

    void Shot(string name) {
        if (!System.Text.RegularExpressions.Regex.IsMatch(name,@"^[a-zA-Z0-9_-]{1,50}$")) throw new ArgumentException("shot name");
        string path=Path.Combine(dir,name+".png");
        int w=Screen.width,h=Screen.height;
        var wnd=GetActiveWindow();
        if(wnd==IntPtr.Zero) throw new Exception("Focus the game window to capture");
        var dc=GetDC(wnd);
        if(dc==IntPtr.Zero) throw new Exception("GetDC failed");
        var mem=CreateCompatibleDC(dc);
        IntPtr pixels, bitmap=CreateDIBSection(dc,new int[]{40,w,h,0x200001,0,0,0,0,0,0},0,out pixels,IntPtr.Zero,0);
        var old=SelectObject(mem,bitmap);
        var data=new byte[w*h*4];
        try {
            if(bitmap==IntPtr.Zero || !BitBlt(mem,0,0,w,h,dc,0,0,0xCC0020)) throw new Exception("GDI capture failed");
            GdiFlush();
            Marshal.Copy(pixels,data,0,data.Length);
        } finally {
            SelectObject(mem,old); DeleteObject(bitmap); DeleteDC(mem); ReleaseDC(wnd,dc);
        }
        for(int i=0;i<data.Length;i+=4){byte t=data[i];data[i]=data[i+2];data[i+2]=t;data[i+3]=255;}
        var tex=new Texture2D(w,h,TextureFormat.RGBA32,false);
        try {tex.LoadRawTextureData(data);File.WriteAllBytes(path,tex.EncodeToPNG());}
        finally {Destroy(tex);}
    }

    readonly Queue<string> commands=new Queue<string>();
    float resumeAt,nextPoll;
    int pauseAfter;
    bool paused;
    string nextScene;
    float sceneDeadline;
    string condition;
    float deadline;
    bool busy;
    static float Num(string n) {
        float v=float.Parse(n,ci);
        if(float.IsNaN(v) || float.IsInfinity(v) || Math.Abs(v)>100000)throw new ArgumentException("invalid number");
        return v;
    }
    static void Release() { up.UnionWith(held); held.Clear(); down.Clear(); dx=dy=0; }
    void ResetRun(){
        DriverOff(); commands.Clear(); busy=false; condition=null; Release(); resumeAt=0; pauseAfter=0; paused=false; nextScene=null; Time.timeScale=1;
    }
    void Execute(string line) {
        var p=line.Split(new[]{' ','\t'},StringSplitOptions.RemoveEmptyEntries);
        switch(p[0]){
        case "tas": case "route": case "manual": case "pilot": case "seed": case "probe": case "pace": case "tape": case "effects": case "replay": DriverCommand(p);break;
        case "scene":
            DriverOff();
            var target=p[1];
            if(target=="menu") target="Main Menu";
            else if(target=="tutorial") target="Tutorial";
            else target="Level "+target;
            if (!Application.CanStreamedLevelBeLoaded(target)) throw new ArgumentException("scene not installed");
            Release();paused=false;pauseAfter=0;Time.timeScale=1;
            nextScene=target;sceneDeadline=Time.realtimeSinceStartup+45;
            SceneManager.LoadScene(target);
            break;
        case "restart": Execute("scene "+SceneManager.GetActiveScene().name.Replace("Level ","").Replace("Tutorial","tutorial").Replace("Main Menu","menu")); break;
        case "status": Log(Status());break;
        case "ui": case "actors": Inspect(p[0]);break;
        case "pause": paused=true;Time.timeScale=0;break;
        case "step": paused=false;pauseAfter=Time.frameCount+1;Time.timeScale=1;break;
        case "resume": paused=false;pauseAfter=0;Time.timeScale=1;break;
        case "until": condition=p[1];deadline=Time.realtimeSinceStartup+Num(p[2])/1000;break;
        case "wait": resumeAt=Time.realtimeSinceStartup+Num(p[1])/1000;break;
        case "shot": Shot(p[1]);break;
        case "look": dx=Num(p[1]);dy=Num(p[2]);break;
        case "down": case "up":
            for(int i=1;i<p.Length;i++){
                var k=(KeyCode)Enum.Parse(typeof(KeyCode),p[i],true);
                if(p[0]=="down"){if(held.Add(k))down.Add(k);}
                else if(held.Remove(k))up.Add(k);
            }
            break;
        case "warp":
            var player=FindObjectOfType<NewMovement>();
            if(!player)throw new Exception("player unavailable");
            var pos=new Vector3(Num(p[1]),Num(p[2]),Num(p[3]));
            var rb=player.GetComponent<Rigidbody>();
            if(rb){rb.velocity=Vector3.zero;rb.position=pos;}
            player.transform.position=pos;
            Physics.SyncTransforms();
            break;
        case "release": Release();break;
        case "quit": ResetRun();Application.Quit();break;
        default:throw new ArgumentException("unknown command "+p[0]);
        }
    }
    void LateUpdate(){
        down.Clear();up.Clear();dx=dy=0;
        try {
            float now=Time.realtimeSinceStartup;
            if(pauseAfter!=0 && Time.frameCount>=pauseAfter){paused=true;pauseAfter=0;}
            if(paused)Time.timeScale=0;
            if(now>=nextPoll){
                nextPoll=now+.1f;
                string f=Path.Combine(dir,"commands.txt");
                if(File.Exists(f)){
                    var lines=File.ReadAllLines(f);
                    File.Delete(f);
                    foreach(string row in lines){
                        string line=row.Trim();
                        if(line.Length==0||line.StartsWith("#")) continue;
                        if(line=="manual"){Handover();Log("manual");}
                        else if(line=="stop"){ResetRun();Log("end stop");Log("stopped");}
                        else { commands.Enqueue(line);busy=true; }
                    }
                }
            }
            if(nextScene!=null){
                if(now>sceneDeadline)throw new TimeoutException(nextScene);
                if(SceneManager.GetActiveScene().name!=nextScene) return;
                nextScene=null;resumeAt=now+.25f;
            }
            DriverTick(now);
            if(!busy || now<resumeAt)return;
            if(condition!=null){
                if(!Test(condition)){
                    if(now>deadline)throw new TimeoutException("until "+condition+" "+Status());
                    resumeAt=now+.05f;
                    return;
                }
                Log("reached "+condition+" "+Status());
                condition=null;
            }
            if(commands.Count==0){
                busy=false;
                Log("done "+Status());
                return;
            }
            string cmd=commands.Dequeue();
            Log("> "+cmd);
            Execute(cmd);
        } catch(Exception ex) {
            ResetRun();
            try{Log("ERROR "+ex.Message);}catch {enabled=false;}
            Debug.LogException(ex);
        }
    }
}
