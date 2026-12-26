public class Service {
    public static async Task<Row> MapAsync(Request data) {
        var num = data.Items.Where(x => x.Num != null).Select(item => item.Num).FirstOrDefault();
        return await Task.FromResult(new Row { Num = num });
    }
}
