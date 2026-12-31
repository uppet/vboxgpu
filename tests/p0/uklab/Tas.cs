using System;
using System.IO;
using System.Text;
using System.Collections.Generic;
using UnityEngine;
using UnityEngine.SceneManagement;
using R = UnityEngine.Random;

public sealed partial class VgLab {
    static readonly Dictionary<int,R.State> streams = new Dictionary<int,R.State>();
    static int seed, salt;
    static R.State Enter(int site) {
        var state = R.state;
        R.State stream;
        if (streams.TryGetValue(site,out stream)) R.state=stream;
        else R.InitState(unchecked(seed * 1000003 + salt + site*7919));
        return state;
    }
    static void Leave(int site,R.State original) { streams[site]=R.state;R.state=original; }
    public static int Rand_Range(int a,int b,int site) {
        if(seed==0)return R.Range(a,b);
        var old=Enter(site);
        try{return R.Range(a,b);}finally{Leave(site,old);}
    }
    public static float Rand_Range(float a,float b,int site) {
        if(seed==0)return R.Range(a,b);
        var old=Enter(site);
        try{return R.Range(a,b);}finally{Leave(site,old);}
    }
    public static float Rand_get_value(int site) {
        if(seed==0)return R.value;
        var old=Enter(site);
        try{return R.value;}finally{Leave(site,old);}
    }
    public static Vector2 Rand_get_insideUnitCircle(int site) {
        if(seed==0)return R.insideUnitCircle;
        var old=Enter(site);
        try{return R.insideUnitCircle;}finally{Leave(site,old);}
    }
    public static Vector3 Rand_get_insideUnitSphere(int site) {
        if(seed==0)return R.insideUnitSphere;
        var old=Enter(site);
        try{return R.insideUnitSphere;}finally{Leave(site,old);}
    }
    public static Vector3 Rand_get_onUnitSphere(int site) {
        if(seed==0)return R.onUnitSphere;
        var old=Enter(site);
        try{return R.onUnitSphere;}finally{Leave(site,old);}
    }
    public static Quaternion Rand_get_rotation(int site) {
        if(seed==0)return R.rotation;
        var old=Enter(site);
        try{return R.rotation;}finally{Leave(site,old);}
    }
    public static bool GetButtonDown(string k) {
        return (k=="Fire1" && down.Contains(KeyCode.Mouse0)) || (!Auto && Input.GetButtonDown(k));
    }
    class Point {
        public float x,z,r=1.45f,y;
        public string flags="";
        public bool height;
        public Point(string row) {
            var a=row.Split(',');
            x=Num(a[0]);z=Num(a[1]);
            if(a.Length>2)flags=a[2];
            if(a.Length>3)r=Num(a[3]);
            if(a.Length>4){height=true;y=Num(a[4]);}
        }
        public bool Has(string f){return flags.Contains(f);}
        public override string ToString(){return x+","+z+","+flags;}
    }

    FistControl hands;
    GunControl arsenal;
    GameObject drop;
    float nextPickup;
    bool placed;
    NewMovement hero;
    Camera main;
    readonly List<Point> path=new List<Point>();
    int index;
    bool pilot,tour,waiting,canResume;
    string routeScene;
    static bool Auto { get { return !ReferenceEquals(instance,null) && (instance.pilot || instance.waiting); } }
    void Handover(){
        canResume=tour && pilot;
        ResetRun();
        Log("human input seed="+seed);
    }
    string stage;
    float nextLog,sceneTime,lastProgress,closest,nextScan,nextJump,nextPunch,nextDash;
    float nextTap,t0,entered,settle;
    bool finishing,demoSeen;
    int retry,rewinds,returns;
    string lastStage;
    Vector3 lastPos;
    int tframe,peak;
    bool tape;
    readonly StringBuilder trace=new StringBuilder();
    EnemyIdentifier[] foes=new EnemyIdentifier[0];
    readonly Dictionary<int,Collider> heads=new Dictionary<int,Collider>();
    readonly HashSet<KeyCode> desired=new HashSet<KeyCode>();
    class Sample {
        public float x,y;
        public readonly List<KeyCode> keys=new List<KeyCode>();
    }
    readonly Queue<Sample> clip=new Queue<Sample>();
    bool replaying;
    void Replay(string[] p){
        DriverOff();
        int lo=int.Parse(p[1]),hi=int.Parse(p[2]);
        if(lo<0 || hi<lo || hi-lo>=36000) throw new Exception("Invalid frame range");
        int next=lo;
        foreach(string row in File.ReadLines(Path.Combine(dir,"inputs.tsv"))){
            string[] v=row.Split('\t');
            int frame=int.Parse(v[0]);
            if(frame<lo)continue;
            if(frame!=next)throw new Exception("Missing input at "+next);
            var a=new Sample{x=Num(v[2]),y=Num(v[3])};
            for(int i=4;i<v.Length;i++)a.keys.Add((KeyCode)Enum.Parse(typeof(KeyCode),v[i]));
            clip.Enqueue(a);
            if(++next>hi)break;
        }
        if(next<=hi)throw new Exception("Incomplete clip");
        paused=false;Time.timeScale=1;replaying=true;pilot=true;
    }
    void DriverOff(){ replaying=false;clip.Clear(); pilot=false;tour=false;waiting=false;desired.Clear();Release();FlushTape(); }
    void FlushTape(){
        if(trace.Length==0)return;
        File.AppendAllText(Path.Combine(dir,"inputs.tsv"),trace.ToString());
        trace.Length=0;
    }
    void StreamSeed(string scene){
        streams.Clear();
        salt=0;
        foreach(char c in scene)salt=unchecked(salt*31+c);
    }
    void Loaded(string scene){
        if(replaying){DriverOff();Log("replay interrupted by scene");}
        demoSeen=false;finishing=false;lastPos=Vector3.zero;hero=null;main=null;heads.Clear();foes=new EnemyIdentifier[0];Release();
        StreamSeed(scene);
        sceneTime=Time.realtimeSinceStartup;nextScan=nextTap=nextPunch=nextJump=nextDash=0;
        Log("loaded "+scene+" seed="+seed+" diff="+GetInt("Diff",2));
        if(!tour){pilot=false;waiting=false;canResume=false;}
        if(tour && scene=="Credits"){Log("tour credits");DriverOff();return;}
        if(tour){
            stage=scene.Replace("Level ","");
            if(stage!=lastStage){lastStage=stage;rewinds=0;}
            else if(++rewinds>8){Log("restart limit "+stage);Handover();return;}
            waiting=true;pilot=false;
        }
    }
    void Next(){
        placed=false;settle=nextPickup=0;entered=lastProgress=Time.realtimeSinceStartup;closest=float.MaxValue;
        if(index<path.Count)Log("node "+index+" "+path[index]);
    }
    void Route(string[] p,int start){
        routeScene=SceneManager.GetActiveScene().name;canResume=false;path.Clear();
        for(int j=start;j<p.Length;++j)path.Add(new Point(p[j]));
        index=0;retry=returns=0;lastPos=Vector3.zero;Next();pilot=true;waiting=false;paused=false;Time.timeScale=1;Release();
    }
    void ReadTour(){
        foreach(string line in File.ReadAllLines(Path.Combine(dir,"routes.txt"))){
            var p=line.Split(new[]{' ','\t'},StringSplitOptions.RemoveEmptyEntries);
            if(p.Length>1 && p[0]==stage){Route(p,1);return;}
        }
        Log("no route for "+stage+" - manual");DriverOff();
    }
    void DriverCommand(string[] p){
        switch(p[0]){
        case "replay":Replay(p);break;
        case "manual":Handover();break;
        case "pilot":
            if(routeScene!=SceneManager.GetActiveScene().name||index>=path.Count)throw new Exception("No current route");
            pilot=true;tour=canResume;retry=0;paused=false;Time.timeScale=1;Next();break;
        case "route":tour=false;Route(p,1);break;
        case "tas":
            DriverOff();lastStage=null;rewinds=0;QualitySettings.vSyncCount=0;Application.targetFrameRate=60;SetInt("Pix",0);SetInt("VSync",0);SetInt("FraRatLim",3);SetInt("Diff",2);
            seed=p.Length>1?int.Parse(p[1]):47;
            stage=SceneManager.GetActiveScene().name.Replace("Level ","");
            StreamSeed(stage);tour=true;waiting=true;sceneTime=Time.realtimeSinceStartup;
            if(p.Length>2 && p[2]=="here") {ReadTour();break;}
            paused=false;Time.timeScale=1;SceneManager.LoadScene("Level 0-1");break;
        case "effects":
            int lite=p[1]=="lite"?1:0;
            foreach(string k in new[]{"SimExp","SimFir","SimSpa","FreGor"})SetInt(k,lite);
            break;
        case "seed":seed=int.Parse(p[1]);StreamSeed(SceneManager.GetActiveScene().name);break;
        case "probe":Probe();break;
        case "pace":Log("pace "+(Time.frameCount-tframe)+" updates in "+(Time.realtimeSinceStartup-t0)+" s max ms="+peak);tframe=Time.frameCount;t0=Time.realtimeSinceStartup;peak=0;break;
        case "tape":tape=p[1]=="on";FlushTape();break;
        }
    }
    static Vector3 Flat(Vector3 d){d.y=0;return d;}
    void Probe(){
        var p=FindObjectOfType<NewMovement>();
        if(!p)throw new Exception("No player");
        var c=Camera.main;
        var o=p.transform.position;
        var b=new StringBuilder(Status()+"\n");
        b.AppendLine("cc "+p.cc.rotationY+" "+p.cc.rotationX+" ground="+p.gc.onGround+" input="+p.activated+" speed="+Pos(p.rb.velocity));
        foreach(var e in FindObjectsOfType<EnemyIdentifier>())if(!e.dead)b.AppendLine("enemy "+Pos(e.transform.position)+" "+Tree(e.transform));
        foreach(var d in FindObjectsOfType<Door>())if(Vector3.Distance(o,d.transform.position)<60)b.AppendLine("door "+Pos(d.transform.position)+" open="+d.open+" locked="+d.locked+" "+Tree(d.transform));
        foreach(var item in Physics.OverlapSphere(o,9)){
            if(item.transform.IsChildOf(p.transform))continue;
            b.AppendLine((item.isTrigger?"trigger ":"solid ")+Pos(item.bounds.center)+" size "+Pos(item.bounds.size)+" "+Tree(item.transform));
        }
        for(int i=0;i<16;i++){
            var dirn=Quaternion.Euler(0,i*22.5f,0)*Vector3.forward;
            RaycastHit hit;
            if(Physics.Raycast(o+Vector3.up*.3f,dirn,out hit,60,~0,QueryTriggerInteraction.Ignore))b.AppendLine("ray "+i*22.5f+" "+Pos(hit.point)+" "+Tree(hit.transform));
        }
        File.WriteAllText(Path.Combine(dir,"probe.txt"),b.ToString());
    }
    Vector3 AimPoint(EnemyIdentifier e){
        Collider box;int id=e.GetInstanceID();
        if(!heads.TryGetValue(id,out box)|| !box){
            foreach(var col in e.GetComponentsInChildren<Collider>()){
                if(!col.enabled)continue;
                if(col.tag=="Head"||col.name=="Head"){box=col;break;}
                if(!box&&!col.isTrigger)box=col;
            }
            heads[id]=box;
        }
        return box?box.bounds.center:e.transform.position;
    }
    bool Sight(Vector3 o,Vector3 d,EnemyIdentifier e){
        RaycastHit hit;
        if(!Physics.Raycast(o,d.normalized,out hit,d.magnitude,~0,QueryTriggerInteraction.Ignore))return true;
        if(hit.transform.IsChildOf(e.transform))return true;
        var part=hit.collider.GetComponent<EnemyIdentifierIdentifier>();
        return part&&part.eid==e;
    }
    void Apply(){
        foreach(var k in held)if(!desired.Contains(k))up.Add(k);
        held.ExceptWith(up);
        foreach(var k in desired)if(held.Add(k))down.Add(k);
        if(tape && !replaying){
            trace.Append(Time.frameCount).Append('\t').Append(Time.realtimeSinceStartup.ToString("F4",ci)).Append('\t').Append(dx).Append('\t').Append(dy);
            foreach(var k in held)trace.Append('\t').Append(k);
            trace.AppendLine();
            if(trace.Length>65536)FlushTape();
        }
    }
    void DriverTick(float now){
        if(Input.GetKeyDown(KeyCode.F8)){ Handover();Log("F8 manual");return; }
        peak=Math.Max(peak,(int)(Time.unscaledDeltaTime*1000));
        if(waiting && now-sceneTime>.5f){
            QualitySettings.vSyncCount=0;Application.targetFrameRate=60;
            ReadTour();
        }
        if(replaying && !paused){
            if(clip.Count==0){DriverOff();Log("replay end");return;}
            var sample=clip.Dequeue();dx=sample.x;dy=sample.y;
            desired.Clear();desired.UnionWith(sample.keys);Apply();return;
        }
        if(!pilot||paused||now<settle)return;
        desired.Clear();
        if(stage=="1-1" && !demoSeen && now>=nextLog && FindObjectOfType<DemoEnd>()){
            demoSeen=true;Log("end demo "+Status());
            // Let the last tally finish before the next tap can dismiss it.
            nextTap=now+10;
        }
        if(!hero)hero=FindObjectOfType<NewMovement>();
        if(!main)main=Camera.main;
        if(now-lastProgress>90 && (!hero||hero.dead||!hero.activated||index>=path.Count)){Log("timeout");Handover();return;}
        if(!hero||hero.dead||!hero.activated||!hero.cc||!main || (tour&&index>=path.Count)){
            if(now>=nextTap){
                if(hero && hero.dead)desired.Add(KeyCode.R);
                var rank=FindObjectOfType<FinalRank>();
                if(rank && rank.complete && rank.reachedSecondPit && !finishing){
                    finishing=true;
                    Log("rank "+Status());
                    try { Shot("rank-"+stage); }catch(Exception ex){Log("capture "+ex.Message);}
                }else if(rank || (hero && hero.dead))desired.Add(KeyCode.Mouse0);
                nextTap=now+.6f;
            }
            if(now>nextLog){Log("wait "+Status());nextLog=now+2;}
            Apply();return;
        }
        if(index>=path.Count){Log("route end "+Status());DriverOff();return;}
        var point=path[index];
        var o=hero.transform.position;
        if(lastPos.sqrMagnitude>0 && (Flat(o-lastPos).magnitude>28 || (o-lastPos).y>26) && index>0){
            if(++rewinds>8){Log("checkpoint limit "+stage);Handover();return;}
            float best=24;
            int rewind=index;
            for(int n=0;n<index;n++){
                var pt=path[n];
                if(pt.height && Math.Abs(pt.y-o.y)>9)continue;
                float d=Flat(new Vector3(pt.x,0,pt.z)-o).magnitude;
                if(d<best){best=d;rewind=n;}
            }
            Log("checkpoint "+Pos(o)+" rewind "+index+" -> "+rewind);
            index=rewind;point=path[index];Next();
        }
        // A missed jump can leave the target directly overhead. Repeat the
        // approach from the preceding r point rather than jumping at a ceiling.
        if(point.Has("v") && point.height && now-entered>2.5f &&
            (o.y < point.y-8 || now-lastProgress>4) && returns<4){
            for(int n=index-1;n>=0;n--)if(path[n].Has("r")){
                Log("missed jump "+index+" return "+n+" "+Pos(o));
                returns++;retry=0;index=n;Next();lastPos=o;Apply();return;
            }
        }
        lastPos=o;
        var travel=Flat(new Vector3(point.x,0,point.z)-o);
        // A defeated Swordsmachine can drop its gun away from the route.
        // Walk up to it and let the normal pickup trigger populate slot 2.
        if(point.Has("q")){
            if(!arsenal)arsenal=FindObjectOfType<GunControl>();
            if(arsenal && arsenal.slot2!=null && arsenal.slot2.Count>0){
                Log("shotgun acquired "+Pos(o));index++;retry=0;Next();Apply();return;
            }
            if(!drop && now>=nextPickup){
                nextPickup=now+.25f;
                drop=GameObject.Find("ShotgunPickUp(Clone)");
                if(drop)Log("shotgun drop "+Pos(drop.transform.position));
            }
            if(drop)travel=Flat(drop.transform.position-o);
        }
        var cam=main.transform;
        if(!point.Has("n") && now>=nextScan){foes=FindObjectsOfType<EnemyIdentifier>();nextScan=now+.16f;}
        float nearest=point.Has("b")?95:55;
        Vector3 attack=Vector3.zero;
        bool fight=false;
        if(!point.Has("n")&&!point.Has("i")&&!point.Has("o")&&!(point.Has("q")&&drop)){
            foreach(var e in foes){
                if(!e || e.dead || !e.isActiveAndEnabled)continue;
                var d=AimPoint(e)-cam.position;
                if(d.magnitude>=nearest || !Sight(cam.position,d,e))continue;
                nearest=d.magnitude;attack=d;fight=true;
            }
        }
        float gap=travel.magnitude;
        // i/o face a pedestal, then verify possession before moving on.
        if(point.Has("i") || point.Has("o")){
            if(!hands)hands=FindObjectOfType<FistControl>();
            if(hands && ((point.Has("i") && hands.heldObject) ||
                         (point.Has("o") && !hands.heldObject && gap<3.5f && placed))){
                Log("item "+(hands.heldObject?hands.heldObject.name:"placed")+" "+Pos(o));
                index++;retry=0;Next();Apply();return;
            }
            if(gap<2.45f && now-entered<5){
                var towards=new Vector3(point.x,o.y+.8f,point.z)-cam.position;
                var angleItem=Quaternion.LookRotation(towards).eulerAngles;
                float speed=Mathf.Max(.01f,hero.cc.opm.mouseSensitivity/10f);
                float x=Mathf.DeltaAngle(cam.eulerAngles.y,angleItem.y);
                float y=Mathf.DeltaAngle(cam.eulerAngles.x,angleItem.x);
                dx=x/speed*(hero.cc.reverseX?-1:1);
                dy=-y/speed*(hero.cc.reverseY?-1:1);
                if(Math.Abs(x)<5 && Math.Abs(y)<5 && now>nextPunch && now-entered>.3f && hero.gc.onGround){
                    desired.Add(KeyCode.F);nextPunch=now+.65f;placed=true;
                }
                Apply();return;
            }
            if(now-entered>=5){
                if(++retry>3){Log("item blocked "+index);Handover();return;}
                Next();Apply();return;
            }
        }
        if(point.Has("e") && now-entered<2.65f){
            float t=now-entered;
            var facing=Quaternion.LookRotation(travel.normalized).eulerAngles;
            float sensitivity=Mathf.Max(.01f,hero.cc.opm.mouseSensitivity/10f);
            dx=Mathf.DeltaAngle(cam.eulerAngles.y,facing.y)/sensitivity*(hero.cc.reverseX?-1:1);
            dy=-Mathf.DeltaAngle(cam.eulerAngles.x,0)/sensitivity*(hero.cc.reverseY?-1:1);
            if(t<.35f)desired.Add(KeyCode.Alpha2);
            if(t>.2f&&t<.62f)desired.Add(KeyCode.S);
            if(t>.84f&&t<1.25f)desired.Add(KeyCode.Mouse1);
            if(t>2.1f)desired.Add(KeyCode.Alpha1);
            lastProgress=now;Apply();return;
        }
        if(point.Has("c") && now-entered<1.85f && !(point.height&&Math.Abs(o.y-point.y)<3.2f)){
            float to=point.Has("u")?-85:85;
            dy=-Mathf.DeltaAngle(cam.eulerAngles.x,to)/Mathf.Max(.01f,hero.cc.opm.mouseSensitivity/10f)*(hero.cc.reverseY?-1:1);
            if(now-entered<1.45f)desired.Add(KeyCode.Mouse1);
            Apply();return;
        }
        bool grounded=hero.gc && hero.gc.onGround;
        if(point.Has("g") && gap<point.r && !grounded && now-entered<4){Apply();return;}
        bool arrived=gap<point.r&&(!point.height||Math.Abs(o.y-point.y)<3.2f);
        if(arrived && !point.Has("q") && !(fight&&point.Has("b"))){
            index++;retry=0;Next();Apply();return;
        }
        if(gap<closest-.5f){lastProgress=now;closest=gap;}
        float stuck=now-lastProgress;
        if(fight){lastProgress=now;closest=gap;}
        Vector3 aim=fight?attack:travel;
        if(!fight&&point.Has("d"))aim.y=-aim.magnitude*.48f;
        if(!fight&&point.Has("u"))aim.y=aim.magnitude*.65f;
        if(aim.sqrMagnitude<.0001f)aim=cam.forward;
        var angle=Quaternion.LookRotation(aim).eulerAngles;
        float yaw=Mathf.DeltaAngle(cam.eulerAngles.y,angle.y);
        float pitch=Mathf.DeltaAngle(cam.eulerAngles.x,angle.x);
        float scale=hero.cc.opm?Mathf.Max(.01f,hero.cc.opm.mouseSensitivity/10f):5;
        dx=Mathf.Clamp(yaw,-100,100)/scale*(hero.cc.reverseX?-1:1);
        dy=-Mathf.Clamp(pitch,-75,75)/scale*(hero.cc.reverseY?-1:1);
        bool close=fight && nearest<6;
        bool locked=fight && (point.Has("b")||close) && !point.Has("m");
        Vector3 move=travel;
        if(locked && !point.Has("h")){
            move=Flat(attack).normalized*(nearest>19?1:nearest<5?-.7f:0)+
                Vector3.Cross(Vector3.up,Flat(attack).normalized)*(Mathf.Sin(now*3.6f)>0?.75f:-.75f);
        }
        if(locked && point.Has("h"))move=Vector3.zero;
        if(!locked && stuck>.55f && !point.Has("s") && !point.Has("k")){
            RaycastHit wall;
            if(Physics.Raycast(o,travel.normalized,out wall,1.8f,~0,QueryTriggerInteraction.Ignore)){
                var along=Flat(Vector3.ProjectOnPlane(travel,wall.normal));
                if(along.magnitude>.85f)move=along;
            }
        }
        var local=Quaternion.Euler(0,-cam.eulerAngles.y,0)*move.normalized;
        if(local.z>.38f)desired.Add(KeyCode.W);
        if(local.z<-.38f)desired.Add(KeyCode.S);
        if(local.x>.38f)desired.Add(KeyCode.D);
        if(local.x<-.38f)desired.Add(KeyCode.A);
        if(point.Has("s"))desired.Add(KeyCode.LeftControl);
        // Dash-jump from a standstill after rotating to the crossing.
        if(point.Has("k")){
            float t=now-entered;
            if(t<.12f)desired.Clear();
            else if(t<.18f)desired.Add(KeyCode.LeftShift);
            else if(t<.28f)desired.Add(KeyCode.Space);
        }
        if((point.Has("j")||stuck>1.65f||locked&&!point.Has("h")) && now>nextJump && (grounded||point.Has("w"))){
            desired.Add(KeyCode.Space);nextJump=now+.4f;
        }
        if((point.Has("a")||locked&&!point.Has("h")&&nearest<5)&&now>nextDash&&hero.boostCharge>=100){
            desired.Add(KeyCode.LeftShift);nextDash=now+1;
        }
        if(!point.Has("i")&&!point.Has("o")&&(point.Has("p")||close||stuck>.4f)&&now>nextPunch){
            desired.Add(KeyCode.F);nextPunch=now+.26f;
        }
        if((fight && Mathf.Abs(yaw)<18&&Mathf.Abs(pitch)<22)||point.Has("f"))desired.Add(KeyCode.Mouse0);
        Apply();
        if(now>nextLog){
            Log("tas "+index+" "+Pos(o)+" dir="+Pos(cam.forward)+" y="+hero.cc.rotationY+" ground="+grounded+" hp="+hero.hp+" target="+(fight?Pos(attack):"-")+" dt="+stuck.ToString("F1",ci));
            nextLog=now+1;
        }
        if(stuck>5 || now-entered>75){
            if(++retry<=4){
                Log("retry "+index+" "+Status());
                desired.Clear();Apply();Next();
                settle=now+1.1f;
                entered=lastProgress=settle; // Begin timed inputs after settling.
            } else {
                Log("blocked "+index+" "+Status());
                Handover();Probe();Shot("blocked");
            }
        }
    }
}
