using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;

namespace Uss.Tests;

/// <summary>
/// 不依赖测试框架的控制台程序，两个目标框架共用：<c>Uss.Core.Tests 样例目录 [用例名…]</c>，不给用例名则全部执行。
/// </summary>
internal static class Program
{
    private static readonly Dictionary<string, Action<string>> Cases = new()
    {
        ["roundtrip"] = _ => WriteReadTests.RoundTrip(),
        ["pointers"] = _ => WriteReadTests.Pointers(),
        ["live"] = _ => WriteReadTests.Live(),
        ["failure"] = _ => RecoveryTests.WriteFailure(),
        ["close_failure"] = _ => RecoveryTests.CloseFailure(),
        ["recovery"] = _ => RecoveryTests.Recovery(),
        ["salvage"] = _ => RecoveryTests.Salvage(),
        ["sidecar"] = _ => SidecarTests.Sidecar(),
        ["verify"] = _ => InteropTests.VerifyProgress(),
        ["fixtures"] = InteropTests.Fixtures,
        ["arguments"] = _ => InteropTests.Arguments(),
    };

    private static int Main(string[] args)
    {
        Console.OutputEncoding = new UTF8Encoding(false);
        if (args.Length == 0)
        {
            Console.Error.WriteLine("用法：Uss.Core.Tests 样例目录 [" + string.Join("|", Cases.Keys) + "]…");
            return 2;
        }
        int failed = 0;
        foreach (string name in args.Length > 1 ? args.Skip(1) : Cases.Keys)
        {
            if (!Cases.TryGetValue(name, out Action<string>? run))
            {
                Console.Error.WriteLine("没有这个用例：" + name);
                return 2;
            }
            try
            {
                run(args[0]);
                Console.WriteLine("通过 " + name);
            }
            catch (Exception e)
            {
                ++failed;
                Console.WriteLine($"失败 {name}：{e}");
            }
        }
        return failed == 0 ? 0 : 1;
    }
}

/// <summary>
/// 核对失败。
/// </summary>
internal sealed class CheckException(string message) : Exception(message);

/// <summary>
/// 断言。
/// </summary>
internal static class Check
{
    internal static void That(bool condition, string what)
    {
        if (!condition)
        {
            throw new CheckException(what);
        }
    }

    internal static void Equal<T>(T expected, T actual, string what) =>
        That(EqualityComparer<T>.Default.Equals(expected, actual), $"{what}：应为 {expected}，实为 {actual}");

    internal static void Same<T>(ReadOnlySpan<T> expected, ReadOnlySpan<T> actual, string what)
        where T : IEquatable<T> => That(expected.SequenceEqual(actual), what + "：内容不一致");

    internal static T Throws<T>(Action action, string what)
        where T : Exception
    {
        try
        {
            action();
        }
        catch (T e)
        {
            return e;
        }
        throw new CheckException($"{what}：应抛出 {typeof(T).Name}");
    }

    internal static void Fails(UssStatus status, Action action, string what) => Equal(status, Throws<UssException>(action, what).Status, what);
}

/// <summary>
/// 用完即删的文件路径，带空格和中文。
/// </summary>
internal sealed class TempFile : IDisposable
{
    internal string Path { get; } = System.IO.Path.Combine(System.IO.Path.GetTempPath(), "uss 绑定 " + Guid.NewGuid().ToString("N") + ".uss");

    public void Dispose() => File.Delete(Path);
}
