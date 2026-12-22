"""给当前进程设内存上限。读损坏文件的测试都须在导入 numpy 之前先导入本模块。

被测代码若按文件声明的数量分配内存，会立刻得到 MemoryError，而不是拖垮整台机器；超时只能限制时间，挡不住这种情况。
上限由子进程继承。数值库会给每个线程预留地址空间，因此只留一个线程。
"""
import mmap
import os
import resource

LIMIT = 2 << 30

for name in ("OPENBLAS_NUM_THREADS", "OMP_NUM_THREADS", "MKL_NUM_THREADS"):
    os.environ[name] = "1"
_, _hard = resource.getrlimit(resource.RLIMIT_AS)
if _hard == resource.RLIM_INFINITY or _hard > LIMIT:
    resource.setrlimit(resource.RLIMIT_AS, (LIMIT, LIMIT))
try:                                                                 # 只申请地址空间，不占用物理内存
    mmap.mmap(-1, LIMIT).close()
except OSError:
    pass
else:
    raise SystemExit("内存上限没有生效，拒绝继续")
