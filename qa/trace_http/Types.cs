public class Request { public Row[] Items { get; set; } = []; }
public class Row { public string Num { get; set; } }
public class Store {
    public List<Row> Rows { get; } = new();
    public Task SaveChangesAsync() => Task.CompletedTask;
}
