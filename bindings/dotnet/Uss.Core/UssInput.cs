using System;
using System.Buffers;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace Uss;

/// <summary>
/// 一组输入所在的内存，供已经持有固定地址缓冲的调用方使用。布局与 C 接口相同。
/// </summary>
/// <remarks>
/// 波形排列为 [帧][流][样本]，列为 [帧][格][分量]，派生图平面为 [行][列][分量]。
/// 有效位每帧 ceil(格数 / 32) 个 32 位字，低位在前，多余高位须为 0；不给出表示全部有值。
/// </remarks>
[StructLayout(LayoutKind.Sequential)]
public readonly struct UssInput
{
    private readonly IntPtr _data;
    private readonly ulong _dataLength;
    private readonly IntPtr _valid;
    private readonly ulong _validLength;

    /// <summary>
    /// 描述一组输入。
    /// </summary>
    /// <param name="data">数据首地址，调用期间须保持有效。</param>
    /// <param name="dataLength">数据字节数。</param>
    /// <param name="valid">有效位首地址，为零表示全部有值。</param>
    /// <param name="validLength">有效位字节数。</param>
    public UssInput(IntPtr data, long dataLength, IntPtr valid = default, long validLength = 0)
    {
        _data = data;
        _dataLength = Native.Unsigned(dataLength, nameof(dataLength));
        _valid = valid;
        _validLength = Native.Unsigned(validLength, nameof(validLength));
    }
}

/// <summary>
/// 一组放在托管内存里的输入，调用期间由本库固定。排列见 <see cref="UssInput"/>。
/// </summary>
public abstract class UssArray
{
    private protected UssArray()
    {
    }

    /// <summary>
    /// 用数组描述一组输入。
    /// </summary>
    /// <typeparam name="T">元素类型，须与定义中的数据类型一致。</typeparam>
    /// <param name="data">数据。</param>
    /// <param name="valid">有效位；省略或为空引用表示全部有值，长度为 0 的数组不算省略。</param>
    /// <returns>可以传给写入方法的输入。</returns>
    /// <exception cref="ArgumentException">有数据，但给出的位图长度为 0。</exception>
    public static UssArray From<T>(T[] data, uint[]? valid = null)
        where T : unmanaged => new Of<T>(data ?? throw new ArgumentNullException(nameof(data)), valid);

    /// <summary>
    /// 用一段内存描述一组输入。
    /// </summary>
    /// <typeparam name="T">元素类型，须与定义中的数据类型一致。</typeparam>
    /// <param name="data">数据。</param>
    /// <param name="valid">有效位；省略表示全部有值，长度为 0 的一段内存不算省略。</param>
    /// <returns>可以传给写入方法的输入。</returns>
    /// <exception cref="ArgumentException">有数据，但给出的位图长度为 0。</exception>
    public static UssArray From<T>(ReadOnlyMemory<T> data, ReadOnlyMemory<uint> valid = default)
        where T : unmanaged => new Of<T>(data, valid);

    private protected abstract UssInput Pin(out MemoryHandle data, out MemoryHandle valid);

    private sealed class Of<T> : UssArray
        where T : unmanaged
    {
        private readonly ReadOnlyMemory<T> _data;
        private readonly ReadOnlyMemory<uint> _valid;

        internal Of(ReadOnlyMemory<T> data, ReadOnlyMemory<uint> valid)
        {
            // 空数组多半是上游弄丢了位图，不能悄悄当作全部有值。省略时是默认值，与任何一段真实内存都不相等。
            if (valid.IsEmpty && !valid.Equals(default) && !data.IsEmpty)
            {
                throw new ArgumentException("位图长度为 0；全部有值时请省略这个参数。", nameof(valid));
            }
            (_data, _valid) = (data, valid);
        }

        private protected override unsafe UssInput Pin(out MemoryHandle data, out MemoryHandle valid)
        {
            data = _data.Pin();
            valid = _valid.IsEmpty ? default : _valid.Pin();
            return new UssInput((IntPtr)data.Pointer, (long)_data.Length * sizeof(T), (IntPtr)valid.Pointer, (long)_valid.Length * sizeof(uint));
        }
    }

    /// <summary>一次调用期间固定住的全部输入。</summary>
    internal sealed class Pinned : IDisposable
    {
        private readonly MemoryHandle[] _handles;
        private int _count;

        internal Pinned(IReadOnlyList<UssArray> arrays, string parameter)
        {
            if (arrays is null)
            {
                throw new ArgumentNullException(parameter);
            }
            Inputs = new UssInput[arrays.Count];
            _handles = new MemoryHandle[Inputs.Length * 2];
            try
            {
                for (int i = 0; i < Inputs.Length; ++i)
                {
                    UssArray array = arrays[i] ?? throw new ArgumentException("含有空项。", parameter);
                    Inputs[i] = array.Pin(out _handles[_count], out _handles[_count + 1]);
                    _count += 2;
                }
            }
            catch
            {
                Dispose();
                throw;
            }
        }

        internal UssInput[] Inputs { get; }

        public void Dispose()
        {
            for (int i = 0; i < _count; ++i)
            {
                _handles[i].Dispose();
            }
            _count = 0;
        }
    }
}
