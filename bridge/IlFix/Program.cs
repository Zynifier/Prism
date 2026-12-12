// Rewrites delegate creation in an assembly so NativeAOT can bind it.
//
// Some compilers emit `ldvirtftn` against an *overriding* generic virtual method
// (for example FAssetArchive::Read<int> instead of FArchive::Read<int>). NativeAOT
// keys its generic virtual method tables by the slot-defining method, so the
// lookup fails at run time with "Generic virtual method pointer lookup failure".
// Pointing those instructions at the slot-defining method keeps the exact same
// behavior (virtual dispatch still picks the override) and lets the lookup succeed.
//
// It also adds a per-thread switch for one static mesh layout (see AddDistanceFieldSwitch).
//
// Usage: IlFix <input.dll> <output.dll>
using Mono.Cecil;
using Mono.Cecil.Cil;

if (args.Length != 2)
{
    Console.Error.WriteLine("usage: IlFix <input.dll> <output.dll>");
    return 2;
}

var input = Path.GetFullPath(args[0]);
var output = Path.GetFullPath(args[1]);
var resolver = new DefaultAssemblyResolver();
resolver.AddSearchDirectory(Path.GetDirectoryName(input)!);
// Framework assemblies, for resolving base types outside the input.
resolver.AddSearchDirectory(Path.GetDirectoryName(typeof(object).Assembly.Location)!);

using var assembly = AssemblyDefinition.ReadAssembly(input, new ReaderParameters { AssemblyResolver = resolver, ReadSymbols = false });
var module = assembly.MainModule;
int patched = 0;

foreach (var type in module.GetTypes())
foreach (var method in type.Methods)
{
    if (!method.HasBody) continue;
    foreach (var ins in method.Body.Instructions)
    {
        if (ins.OpCode != OpCodes.Ldvirtftn || ins.Operand is not GenericInstanceMethod gim) continue;
        MethodDefinition? def;
        try { def = gim.ElementMethod.Resolve(); } catch { continue; }
        if (def == null || !def.IsVirtual || def.IsNewSlot) continue;

        var slot = FindSlot(def);
        if (slot == null || slot == def) continue;

        var replacement = new GenericInstanceMethod(module.ImportReference(slot));
        foreach (var arg in gim.GenericArguments) replacement.GenericArguments.Add(arg);
        ins.Operand = replacement;
        patched++;
    }
}

var switches = AddDistanceFieldSwitch(module);
var aligned = AlignInstanceDataToBulkSize(module);
var cloth = AddLegacyClothSectionSwitch(module);
var syncHandles = OpenHandlesSynchronously(module);

Directory.CreateDirectory(Path.GetDirectoryName(output)!);
assembly.Write(output);
Console.WriteLine($"IlFix: {patched} delegate target(s) rewritten, {switches} static mesh version check(s) switchable, {aligned} bulk record reader(s) aligned, {cloth} cloth section check(s) switchable, {syncHandles} file handle(s) opened for synchronous reads in {Path.GetFileName(input)}");
return 0;

// Walks up the base types to the method that introduced the virtual slot.
static MethodDefinition? FindSlot(MethodDefinition method)
{
    var current = method;
    var type = method.DeclaringType;
    while (current is { IsNewSlot: false })
    {
        TypeDefinition? baseType;
        try { baseType = type.BaseType?.Resolve(); } catch { return null; }
        if (baseType == null) return null;
        var match = baseType.Methods.FirstOrDefault(m =>
            m.IsVirtual && m.Name == current.Name &&
            m.GenericParameters.Count == current.GenericParameters.Count &&
            m.Parameters.Count == current.Parameters.Count &&
            m.Parameters.Select(p => p.ParameterType.FullName).SequenceEqual(current.Parameters.Select(p => p.ParameterType.FullName)));
        type = baseType;
        if (match != null) current = match;
    }
    return current;
}

// Some UE 5.4 based games (Fortnite 27.x among them) write static mesh render data the
// UE 5.3 way in two places: the distance field bounds and mip vectors are doubles, and the
// render data does not end with strip flags. CUE4Parse picks both by engine version, so
// for these games it reads past the data and the mesh has no geometry. This adds
//   [ThreadStatic] public static bool PrismUE53MeshLayout;
// to FSparseDistanceFieldMip and makes those version checks see a UE 5.3 game while the
// switch is on, so the bridge can retry a mesh with the other layout. Off, nothing changes.
static int AddDistanceFieldSwitch(ModuleDefinition module)
{
    var mip = module.GetType("CUE4Parse.UE4.Assets.Exports.StaticMesh.FSparseDistanceFieldMip");
    var egame = module.GetType("CUE4Parse.UE4.Versions.EGame");
    if (mip == null || egame == null) return 0;
    var ue53 = egame.Fields.FirstOrDefault(f => f.Name == "GAME_UE5_3")?.Constant;
    var ue54 = egame.Fields.FirstOrDefault(f => f.Name == "GAME_UE5_4")?.Constant;
    if (ue53 == null || ue54 == null) return 0;

    var flag = new FieldDefinition("PrismUE53MeshLayout", FieldAttributes.Public | FieldAttributes.Static, module.TypeSystem.Boolean);
    var threadStatic = typeof(ThreadStaticAttribute).GetConstructor(Type.EmptyTypes)!;
    flag.CustomAttributes.Add(new CustomAttribute(module.ImportReference(threadStatic)));
    mip.Fields.Add(flag);

    // Every version check of the distance field readers.
    var sites = new List<(MethodDefinition Method, Instruction Getter)>();
    var volume = module.GetType("CUE4Parse.UE4.Assets.Exports.StaticMesh.FDistanceFieldVolumeData5");
    foreach (var ctor in mip.Methods.Concat(volume?.Methods ?? Enumerable.Empty<MethodDefinition>()).Where(m => m.IsConstructor && !m.IsStatic && m.HasBody))
        sites.AddRange(ctor.Body.Instructions.Where(IsGameGetter).Select(i => (ctor, i)));

    // The render data's closing `if (Ar.Game >= GAME_UE5_4) new FStripDataFlags(Ar)`: the last
    // version check of the constructor, compared with UE 5.4 and followed by the strip flags.
    var renderData = module.GetType("CUE4Parse.UE4.Assets.Exports.StaticMesh.FStaticMeshRenderData");
    foreach (var ctor in renderData?.Methods.Where(m => m.IsConstructor && !m.IsStatic && m.HasBody && m.Parameters.Count == 1) ?? [])
    {
        var last = ctor.Body.Instructions.LastOrDefault(IsGameGetter);
        if (last == null) continue;
        var after = new List<Instruction>();
        for (var i = last.Next; i != null && after.Count < 6; i = i.Next) after.Add(i);
        var comparesUE54 = after.Take(2).Any(i => i.OpCode == OpCodes.Ldc_I4 && Equals(i.Operand, Convert.ToInt32(ue54)));
        var readsStripFlags = after.Any(i => i.OpCode == OpCodes.Newobj && i.Operand is MethodReference { DeclaringType.Name: "FStripDataFlags" });
        if (comparesUE54 && readsStripFlags) sites.Add((ctor, last));
    }

    foreach (var (method, getter) in sites)
    {
        // game -> PrismUE53MeshLayout ? GAME_UE5_3 : game
        var il = method.Body.GetILProcessor();
        var keep = il.Create(OpCodes.Nop);
        il.InsertAfter(getter, keep);
        il.InsertBefore(keep, il.Create(OpCodes.Ldsfld, flag));
        il.InsertBefore(keep, il.Create(OpCodes.Brfalse, keep));
        il.InsertBefore(keep, il.Create(OpCodes.Pop));
        il.InsertBefore(keep, il.Create(OpCodes.Ldc_I4, Convert.ToInt32(ue53)));
    }
    return sites.Count;
}

// Per-instance mesh records changed size across UE4 versions (4.16 still writes the lightmap and
// shadowmap UV biases after the matrix), while CUE4Parse picks the layout by game alone and then
// rejects the array. Bulk arrays state their element size, so ReadBulkArray(size, count, getter)
// records it and FInstancedStaticMeshInstanceData ends each record at that size.
static int AlignInstanceDataToBulkSize(ModuleDefinition module)
{
    var archive = module.GetType("CUE4Parse.UE4.Readers.FArchive");
    var record = module.GetType("CUE4Parse.UE4.Assets.Exports.Component.StaticMesh.FInstancedStaticMeshInstanceData");
    if (archive == null || record == null) return 0;
    var bulk = archive.Methods.FirstOrDefault(m => m.Name == "ReadBulkArray" && m.HasGenericParameters && m.Parameters.Count == 3 &&
                                                   m.Parameters[0].ParameterType.MetadataType == MetadataType.Int32 && m.HasBody);
    // Position comes from System.IO.Stream; reuse the references CUE4Parse's own code makes.
    var calls = module.Types.SelectMany(t => t.Methods).Where(m => m.HasBody).SelectMany(m => m.Body.Instructions)
        .Select(i => i.Operand as MethodReference).Where(r => r?.DeclaringType.Name is "FArchive" or "Stream").ToList();
    var getPosition = calls.FirstOrDefault(r => r!.Name == "get_Position");
    var setPosition = calls.FirstOrDefault(r => r!.Name == "set_Position");
    var ctor = record.Methods.FirstOrDefault(m => m.IsConstructor && !m.IsStatic && m.HasBody && m.Parameters.Count == 1 &&
                                                  m.Parameters[0].ParameterType.Name == "FArchive");
    if (bulk == null || getPosition == null || setPosition == null || ctor == null) return 0;
    var readArray = bulk.Body.Instructions.FirstOrDefault(i => (i.OpCode == OpCodes.Call || i.OpCode == OpCodes.Callvirt) &&
                                                               i.Operand is MethodReference { Name: "ReadArray" });
    if (readArray == null) return 0;

    var size = new FieldDefinition("PrismBulkElementSize", FieldAttributes.Public | FieldAttributes.Static, module.TypeSystem.Int32);
    size.CustomAttributes.Add(new CustomAttribute(module.ImportReference(typeof(ThreadStaticAttribute).GetConstructor(Type.EmptyTypes)!)));
    archive.Fields.Add(size);

    // ReadBulkArray: PrismBulkElementSize = elementSize; ReadArray(...); PrismBulkElementSize = 0;
    var il = bulk.Body.GetILProcessor();
    var first = bulk.Body.Instructions[0];
    il.InsertBefore(first, il.Create(OpCodes.Ldarg_1));
    il.InsertBefore(first, il.Create(OpCodes.Stsfld, size));
    il.InsertAfter(readArray, il.Create(OpCodes.Stsfld, size));
    il.InsertAfter(readArray, il.Create(OpCodes.Ldc_I4_0));

    // Record constructor: start = Ar.Position; ...; if (PrismBulkElementSize > 0) Ar.Position = start + PrismBulkElementSize;
    var start = new VariableDefinition(module.TypeSystem.Int64);
    ctor.Body.Variables.Add(start);
    ctor.Body.InitLocals = true;
    il = ctor.Body.GetILProcessor();
    first = ctor.Body.Instructions[0];
    il.InsertBefore(first, il.Create(OpCodes.Ldarg_1));
    il.InsertBefore(first, il.Create(OpCodes.Callvirt, getPosition));
    il.InsertBefore(first, il.Create(OpCodes.Stloc, start));
    foreach (var ret in ctor.Body.Instructions.Where(i => i.OpCode == OpCodes.Ret).ToList())
    {
        // Branches to the return land on the alignment first.
        var align = il.Create(OpCodes.Ldsfld, size);
        foreach (var i in ctor.Body.Instructions.Where(i => i.Operand == ret)) i.Operand = align;
        il.InsertBefore(ret, align);
        il.InsertBefore(ret, il.Create(OpCodes.Ldc_I4_0));
        il.InsertBefore(ret, il.Create(OpCodes.Ble, ret));
        il.InsertBefore(ret, il.Create(OpCodes.Ldarg_1));
        il.InsertBefore(ret, il.Create(OpCodes.Ldloc, start));
        il.InsertBefore(ret, il.Create(OpCodes.Ldsfld, size));
        il.InsertBefore(ret, il.Create(OpCodes.Conv_I8));
        il.InsertBefore(ret, il.Create(OpCodes.Add));
        il.InsertBefore(ret, il.Create(OpCodes.Callvirt, setPosition));
    }
    return 1;
}

// Some UE4 games (Fortnite 1.7.2) write skeletal mesh custom version 9 but still serialize the
// section's cloth data the pre-8 way (a submesh index instead of FClothingSectionData). The
// section reader compares the custom version with NewClothingSystemAdded (8); a thread-static
// switch makes that comparison pick the older layout, and the bridge retries meshes with it.
static int AddLegacyClothSectionSwitch(ModuleDefinition module)
{
    var section = module.GetType("CUE4Parse.UE4.Assets.Exports.SkeletalMesh.FSkelMeshSection");
    var versions = module.GetType("CUE4Parse.UE4.Versions.FSkeletalMeshCustomVersion")?.NestedTypes.FirstOrDefault(t => t.Name == "Type");
    var added = versions?.Fields.FirstOrDefault(f => f.Name == "NewClothingSystemAdded")?.Constant;
    if (section == null || added == null) return 0;
    var value = Convert.ToInt32(added);

    var flag = new FieldDefinition("PrismLegacyClothSections", FieldAttributes.Public | FieldAttributes.Static, module.TypeSystem.Boolean);
    flag.CustomAttributes.Add(new CustomAttribute(module.ImportReference(typeof(ThreadStaticAttribute).GetConstructor(Type.EmptyTypes)!)));
    section.Fields.Add(flag);

    var sites = 0;
    foreach (var ctor in section.Methods.Where(m => m.IsConstructor && !m.IsStatic && m.HasBody))
    {
        var body = ctor.Body.Instructions;
        // The local holding FSkeletalMeshCustomVersion.Get(Ar).
        var store = body.FirstOrDefault(i => i.Previous is { Operand: MethodReference { Name: "Get", DeclaringType.Name: "FSkeletalMeshCustomVersion" } } &&
                                             i.OpCode.Code is Code.Stloc or Code.Stloc_S or Code.Stloc_0 or Code.Stloc_1 or Code.Stloc_2 or Code.Stloc_3);
        if (store == null) continue;
        var local = LocalIndex(store, ctor);
        var compares = body.Where(i => IsLoadInt(i, value) && i.Previous != null && IsLoadLocal(i.Previous, ctor) && LocalIndex(i.Previous, ctor) == local).ToList();
        var il = ctor.Body.GetILProcessor();
        foreach (var load in compares)
        {
            // version < NewClothingSystemAdded  ->  version < (PrismLegacyClothSections ? int.MaxValue : NewClothingSystemAdded)
            var keep = il.Create(OpCodes.Nop);
            il.InsertAfter(load, keep);
            il.InsertBefore(keep, il.Create(OpCodes.Ldsfld, flag));
            il.InsertBefore(keep, il.Create(OpCodes.Brfalse, keep));
            il.InsertBefore(keep, il.Create(OpCodes.Pop));
            il.InsertBefore(keep, il.Create(OpCodes.Ldc_I4, int.MaxValue));
            sites++;
        }
    }
    return sites;
}

static bool IsLoadInt(Instruction i, int value) => i.OpCode.Code switch
{
    Code.Ldc_I4 => Equals(i.Operand, value),
    Code.Ldc_I4_S => Convert.ToInt32(i.Operand) == value,
    Code.Ldc_I4_0 => value == 0, Code.Ldc_I4_1 => value == 1, Code.Ldc_I4_2 => value == 2, Code.Ldc_I4_3 => value == 3,
    Code.Ldc_I4_4 => value == 4, Code.Ldc_I4_5 => value == 5, Code.Ldc_I4_6 => value == 6, Code.Ldc_I4_7 => value == 7,
    Code.Ldc_I4_8 => value == 8,
    _ => false,
};

static bool IsLoadLocal(Instruction i, MethodDefinition m) =>
    i.OpCode.Code is Code.Ldloc or Code.Ldloc_S or Code.Ldloc_0 or Code.Ldloc_1 or Code.Ldloc_2 or Code.Ldloc_3;

static int LocalIndex(Instruction i, MethodDefinition m) => i.OpCode.Code switch
{
    Code.Ldloc_0 or Code.Stloc_0 => 0,
    Code.Ldloc_1 or Code.Stloc_1 => 1,
    Code.Ldloc_2 or Code.Stloc_2 => 2,
    Code.Ldloc_3 or Code.Stloc_3 => 3,
    _ => i.Operand is VariableDefinition v ? v.Index : -1,
};

static bool IsGameGetter(Instruction ins) =>
    (ins.OpCode == OpCodes.Callvirt || ins.OpCode == OpCodes.Call) && ins.Operand is MethodReference { Name: "get_Game" };

// Game files are opened with FileOptions.Asynchronous and then read with synchronous
// RandomAccess.Read from many threads at once. Each such read on an asynchronous handle goes
// through the thread pool's I/O completion port, and under load a completion can arrive for an
// overlapped structure that was already freed: "'overlapped' has already been freed", which ends
// the process. A handle opened for synchronous I/O reads at an offset without any of that, is
// just as safe to share between threads, and still serves RandomAccess.ReadAsync.
static int OpenHandlesSynchronously(ModuleDefinition module)
{
    const int Asynchronous = 0x40000000;
    int count = 0;
    foreach (var type in module.GetTypes())
    foreach (var method in type.Methods)
    {
        if (!method.HasBody) continue;
        var ins = method.Body.Instructions;
        for (int i = 0; i < ins.Count; i++)
        {
            if (ins[i].Operand is not MethodReference r || r.Name != "OpenHandle" || r.DeclaringType.FullName != "System.IO.File") continue;
            // Arguments: path, mode, access, share, options, preallocationSize. The options constant
            // sits just before the preallocation size (ldc.i4.0; conv.i8).
            for (int j = i - 1; j >= Math.Max(0, i - 4); j--)
            {
                if (ins[j].OpCode == OpCodes.Ldc_I4 && ins[j].Operand is int options && (options & Asynchronous) != 0)
                {
                    ins[j].Operand = options & ~Asynchronous;
                    count++;
                    break;
                }
            }
        }
    }
    return count;
}
