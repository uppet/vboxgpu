// Instrument the user's demo copy at build time. Never write to the source module.
using System;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

class Instrument {
    static void Main(string[] args) {
        using (var game = ModuleDefinition.ReadModule(args[0]))
        using (var lab = ModuleDefinition.ReadModule(args[1])) {
            var api = lab.GetType("VgLab");
            var boot = game.ImportReference(api.Methods.Single(x => x.Name == "Boot"));
            foreach (string entry in new[]{"DiscordController.Awake","IntroTextChecker.Awake",
                                           "IntroViolenceScreen.Start","OptionsManager.Awake"}) {
                var parts = entry.Split('.');
                var method = game.GetType(parts[0]).Methods.Single(x => x.Name == parts[1]);
                var il = method.Body.GetILProcessor();
                il.InsertBefore(method.Body.Instructions[0], il.Create(OpCodes.Call, boot));
            }
            int keys = 0, prefs = 0, random = 0;
            foreach (var type in game.GetTypes())
            foreach (var method in type.Methods.Where(x => x.HasBody).ToArray())
            foreach (var instr in method.Body.Instructions.ToArray()) {
                if (instr.OpCode != OpCodes.Call) continue;
                var call = (MethodReference)instr.Operand;
                if (call.DeclaringType.FullName == "UnityEngine.Input") {
                    if (!new[]{"GetKey","GetKeyDown","GetKeyUp","GetAxisRaw","GetAxis","GetButtonDown"}.Contains(call.Name)) continue;
                    keys++;
                } else if (call.DeclaringType.FullName == "UnityEngine.PlayerPrefs") {
                    prefs++;
                } else if (call.DeclaringType.FullName == "UnityEngine.Random") {
                    // Retain the original branch target. Give each call site its own stream.
                    var relay = api.Methods.Single(m => m.Name == "Rand_" + call.Name &&
                        m.ReturnType.FullName == call.ReturnType.FullName);
                    var site = new MethodDefinition("LabRandom" + (++random),
                        MethodAttributes.Static | MethodAttributes.Private, call.ReturnType);
                    type.Methods.Add(site);
                    var il = site.Body.GetILProcessor();
                    foreach (var arg in call.Parameters) {
                        var param = new ParameterDefinition(arg.ParameterType);
                        site.Parameters.Add(param);
                        il.Emit(OpCodes.Ldarg, param);
                    }
                    il.Emit(OpCodes.Ldc_I4, random);
                    il.Emit(OpCodes.Call, game.ImportReference(relay));
                    il.Emit(OpCodes.Ret);
                    instr.Operand = site;
                    continue;
                } else continue;
                var replacement = api.Methods.Single(m => m.IsStatic && m.Name == call.Name &&
                    m.ReturnType.FullName == call.ReturnType.FullName &&
                    m.Parameters.Select(p => p.ParameterType.FullName).SequenceEqual(
                    call.Parameters.Select(p => p.ParameterType.FullName)));
                instr.Operand = game.ImportReference(replacement);
            }
            if (keys == 0 || prefs == 0) throw new InvalidDataException("Unknown game build");
            Console.WriteLine("Independent random sites: {0}",random);
            Console.WriteLine("Demo lab: {0} input sites, {1} preference sites", keys, prefs);
            game.Write(args[2]);
        }
    }
}
