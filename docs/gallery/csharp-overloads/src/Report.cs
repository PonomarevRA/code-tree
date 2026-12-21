class Report
{
    static string Format(string mode) => mode;
    static string Format(int count) => "count";

    static string Run()
    {
        return Format("daily") + Format(42);
    }
}
