using System.Runtime.CompilerServices;

// Keep two real call sites and a loop visible in a small CoreCLR listing.
public static class Probe
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    static int Leaf(int x) => x + 1;

    [MethodImpl(MethodImplOptions.NoInlining)]
    static int Sum(int n)
    {
        int sum = 0;
        for (int i = 0; i < n; ++i)
            sum += Leaf(i);
        return sum;
    }

    public static int Main() => Sum(5) == 15 ? 0 : 1;
}
