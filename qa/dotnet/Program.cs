using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

// Resolve the exact build under test and open the snapshot produced by plain C.
nint library = NativeLibrary.Load(args[0]);
NativeLibrary.SetDllImportResolver(typeof(Native).Assembly,
    (name, _, _) => name == "codetree" ? library : 0);
if (Native.ct_abi_version() != 1)
    throw new InvalidOperationException("Wrong ABI version");
Native.Check(Native.ct_open(args[1], out var snapshot));
using (snapshot)
{
    Native.Check(Native.ct_exact(snapshot, "run", out uint id, 1, out nuint count));
    if (count != 1)
        throw new InvalidOperationException("Expected one caller");
    Span<byte> key = stackalloc byte[33];
    Native.Check(Native.ct_stable_id(snapshot, id, key));
    if (key[32] != 0 || key[..32].ContainsAnyExcept("0123456789abcdef"u8))
        throw new InvalidOperationException("Expected 32 hex digits and NUL");
    Native.Check(Native.ct_find_stable(snapshot, "run", key, out uint found));
    if (found != id) throw new InvalidOperationException("Stable lookup failed");
}
Native.CheckBlocks(args[1] + "-делегаты");
Console.WriteLine(".NET LibraryImport ABI passed");

internal sealed class Snapshot : SafeHandleZeroOrMinusOneIsInvalid
{
    public Snapshot() : base(ownsHandle: true) { }

    // Only the native library owns the mapping and its cached string pages.
    protected override bool ReleaseHandle()
    {
        Native.ct_close(handle);
        return true;
    }
}

internal static partial class Native
{
    [LibraryImport("codetree")]
    internal static partial uint ct_abi_version();

    [LibraryImport("codetree", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int ct_open(string directory, out Snapshot snapshot);

    [LibraryImport("codetree")]
    internal static partial void ct_close(nint snapshot);

    // This example always requests a single slot for the output ID.
    [LibraryImport("codetree", StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int ct_exact(Snapshot snapshot, string name, out uint id,
        nuint capacity, out nuint count);

    [LibraryImport("codetree")]
    internal static partial int ct_find_stable(Snapshot snapshot,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string name, ReadOnlySpan<byte> stable, out uint id);

    [LibraryImport("codetree")]
    internal static partial int ct_stable_id(Snapshot snapshot, uint id, Span<byte> output);

    [LibraryImport("codetree")]
    private static partial nint ct_last_error();

    [StructLayout(LayoutKind.Sequential)]
    private struct Options
    {
        public uint Size, Flags, Blocks;
    }

    [StructLayout(LayoutKind.Sequential)]
    private unsafe struct Change
    {
        public byte* Path;
        public byte* Data;
        public nuint Size;
        public uint Operation;
    }

    [LibraryImport("codetree")]
    private static partial uint ct_supported_blocks();

    [LibraryImport("codetree", StringMarshalling = StringMarshalling.Utf8)]
    private static unsafe partial int ct_ingest_ex(string destination, nint previous,
        Options* options, delegate* unmanaged<void*, Change*, int> next, void* context);

    // The one-file input lives on the caller's stack. Mark it consumed after copying.
    [UnmanagedCallersOnly]
    private static unsafe int Supply(void* context, Change* output)
    {
        Change* input = (Change*)context;
        if (input->Path == null) return 0;
        *output = *input;
        input->Path = null;
        return 1;
    }

    // Pin both buffers through EOF and request only the lambda inside a conditional.
    internal static unsafe void CheckBlocks(string destination)
    {
        const uint Lambdas = 8;
        if ((ct_supported_blocks() & Lambdas) == 0)
            throw new InvalidOperationException("Lambda block unavailable");
        Options options = new() { Size = (uint)sizeof(Options), Flags = 0, Blocks = Lambdas };
        ReadOnlySpan<byte> code = "def run(x):\n    if x: return lambda: x"u8;
        fixed (byte* path = "функция.py\0"u8)
        fixed (byte* body = code)
        {
            Change input = new() { Path = path, Data = body, Size = (nuint)code.Length, Operation = 0 };
            Check(ct_ingest_ex(destination, 0, &options, &Supply, &input));
        }
        Check(ct_open(destination, out var snapshot));
        using (snapshot)
        {
            Check(ct_exact(snapshot, "lambda", out _, 1, out nuint count));
            if (count != 1) throw new InvalidOperationException("Missing lambda");
            Check(ct_exact(snapshot, "if", out _, 1, out count));
            if (count != 0) throw new InvalidOperationException("Disabled branch found");
        }
    }

    // Copy the diagnostic on the failing thread before making another call.
    internal static void Check(int status)
    {
        if (status < 0)
            throw new InvalidOperationException(Marshal.PtrToStringUTF8(ct_last_error()));
        if (status > 0)
            throw new InvalidOperationException("Ambiguous name");
    }
}
