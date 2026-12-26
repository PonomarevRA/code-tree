using Microsoft.AspNetCore.Mvc;
public class Controller {
    [HttpPost]
    public async Task Post([FromBody] Request request, Store db) {
        var row = await Service.MapAsync(request).ConfigureAwait(false);
        if (row.Num == null) return;
        db.Rows.Add(row);
        await db.SaveChangesAsync();
    }
}
