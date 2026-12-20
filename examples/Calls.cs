public static class Calls
{
    // Overloads sharing a name and arity must retain separate incoming edges.
    public static int Put(int value) => value;
    public static int Put(string value) => value.Length;
    public static int Save() => Put("text");
    public static int Run() => Save();
}
