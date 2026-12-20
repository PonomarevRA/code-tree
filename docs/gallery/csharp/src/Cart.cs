public class Cart
{
    public int Total(int[] prices)
    {
        var sum = 0;
        foreach (var price in prices)
            if (price > 0) sum += price;
        return sum;
    }
}
