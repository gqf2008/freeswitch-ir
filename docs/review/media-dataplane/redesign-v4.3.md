# Redesign v4.3：v4.2 复核剩余 MEDIUM 收敛补丁

状态：关闭 v4.2 复核剩余的 RTCP ring/leg 生命周期冲突与 coordinator fencing 问题；
**v4.3 > v4.2 > v4.1 > v4 > v3 > v2**。Owner 10x 口径不变。未改核心实现。

## 1. RTCP ring 读端与 leg 生命周期（A4.2-01 / IO4.2-01 / S4.1 残余）

- 每 leg 的 `media_plane_leg_t` 独立 refcounted（`_Atomic int refcount`），其内嵌
  的 `rtcp_ring[cap]`（cap 1..8，默认 4）、解析快照与路由/统计状态随 leg 对象一起
  分配；refcount = lane active 引用 1 + 每个 session handle 引用（A/B 各 1）。
  pair_add 创建 leg 对象并返回 session handle（含 leg ref 与 registry ref）；
  quiesce/remove ack 时 lane 从 poll 表移除并将 `active=false`、释放 lane active
  引用，但**不释放 leg/ring 及 lane data pool 中仍被 leg 引用的内存**；session 通过
  自己持有的 leg ref 在 remove 后仍可安全读取 ring/drain（无 UAF），drain 完成/会话
  destroy 时 release handle leg ref；最后一个 ref 归零才释放 leg/ring 内存（把 ring
  从其分配池（独立 slab）释放，不依赖已释放的 lane 全局 data pool；lane data pool
  只容纳非引用计数 buffer，另设 leg slab pool 或单独 malloc/free）。若 session
  永不 release，则 leg 对象保留计数并告警（不 UAF）；drain 不等 session handle 归零，
  只释放非 refcounted pool，refcounted leg 由引用者回收/进程退出兜底。
- RTCP ring 精确 SPSC 序：lane 写 `slot[head % cap]`（先写 payload，任何字段
  不跨线程读前），`atomic_store_explicit(&head, head+1, memory_order_release)`；
  session：`h = atomic_load_explicit(&head, memory_order_acquire)`；
  `if (tail == h) empty`；读 `slot[tail % cap]`（已由 release/acquire 保证可见），
  拷贝到本地后 `atomic_store_explicit(&tail, tail+1, memory_order_release)`；
  full 条件 `head - tail >= cap`（lane 侧用 head 本地值与 load(tail, acquire)）；
  ring 满 overflow 计数 + 可靠 fault bit。session 不写 head，lane 不读 tail 内容
  除 full 判定 acquire；quiesce 后 lane 停止写，session 用上述序 drain 至可安全
  release leg ref；drain 时若 leg active=false 且 ring 空可立即 release；否则先
  drain 再 release。
- `pair_add` 失败：不返回 handle，lane 释放预分配的 wake ref/ring/leg（refcount
  归零）；已部分分配逆序回滚，无泄漏。

## 2. Coordinator fencing 分离 heartbeat 与独占 token

- `_Atomic uint64_t coordinator_heartbeat_ns` 仅由当前 owner 刷新，用于 lease
  超时判断（TTL 按 v4.2）；**不参与 fencing**。`_Atomic uint64_t coordinator_token`
  为独占 fencing token：A 初始 token=1；A 挂机/lease 过期后 B 用
  `CAS(coordinator_token, old, old+1)` 夺取并成为 owner；此后 A 的任何控制命令
  携带其旧 token，被 lane/coordinator 以 `STALE_COORDINATOR_TOKEN` 拒绝（即使 A
  仍存活/尝试刷新 heartbeat 也不能获得更高 token，刷新 heartbeat 前必须校验
  owner token 相等，否则丢弃）。所有 quiesce/remove/pair_add/降级命令与 token
  绑定；lane 只接受 `cmd.token == current coordinator_token` 的独占命令（
  quiesce/remove 的幂等 ALREADY_REMOVED 可允许但同样校验 generation/pair token）。
  owner 迁移/双挂机/网络延迟测试覆盖旧 token 拒绝与心跳刷新隔离。
