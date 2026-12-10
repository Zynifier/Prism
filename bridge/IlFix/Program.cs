// Rewrites delegate creation in an assembly so NativeAOT can bind it.
//
// Some compilers emit `ldvirtftn` against an *overriding* generic virtual method
// (for example FAssetArchive::Read<int> instead of FArchive::Read<int>). NativeAOT
// keys its generic virtual method tables by the slot-defining method, so the
// lookup fails at run time with "Generic virtual method pointer lookup failure".
// Pointing those instructions at the slot-defining method keeps the exact same
// behavior (virtual dispatch still picks the override) and lets the lookup succeed.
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

Directory.CreateDirectory(Path.GetDirectoryName(output)!);
assembly.Write(output);
Console.WriteLine($"IlFix: {patched} delegate target(s) rewritten in {Path.GetFileName(input)}");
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
