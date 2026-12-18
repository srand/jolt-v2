using System;

public static class Program {
    public static int Main(string[] args) {
        foreach (var arg in args) Console.WriteLine($"Hello, {Text.Words.Name(arg)}!");
        Console.WriteLine($"Greeted {Text.Words.Count(args.Length)}.");
        return 0;
    }
}
