# ADR-0028：compact 交付同一采集成果的锁档副本

- 状态：已采纳（用户确认）；细化 [ADR-0023](0023-explicit-snapshot-handoff.md) 的指定版本交付。
- 规则：[SNAP-01](../DATA_SPEC.md#snap-01)、[扩展链与 compact](../WIRE_FORMAT.md#overlay-handoff)。

Manifest 绑定文件 UUID；若另发新身份，就要改 Manifest、指纹及依赖它们的外部引用。本产品的 `compact` 是从已有成果挑选扩展交付，不是派生新的可写主文件。

因此逐字节保留原始采集区，继承主 UUID、封存指纹及所选条目身份；只重建控制槽和扩展链的物理定位。输出始终锁档，旧旁路照常配对，新结果另写旁路。接受的限制是：不能把同一身份的精简副本当作第二条可写主线。
