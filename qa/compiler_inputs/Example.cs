namespace Demo {
    public class Counter {
        public int Add(int n) { return n + 1; }
        public string Add(string label) { return label; }
        public int Twice(int n) { return Add(Add(n)); }
        public static int Run() { return new Counter().Twice(3); }
    }
}
