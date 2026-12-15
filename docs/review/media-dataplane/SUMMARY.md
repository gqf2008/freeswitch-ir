# 事件循环媒体数据面 redesign 独立专家组审查汇总

被审文档：`docs/review/media-dataplane/redesign.md`
审查日期：2026-12-15
代码状态：仅设计审查，未改源码、未提交、未 push。

## 总体结论

5 个独立专家角色全部给出 **ACCEPT WITH CHANGES**（方向认可，但当前文档未达到可直接进入
阶段 1 实现的冻结程度）：

| 报告 | 视角 | 结论 | 主要阻断点 |
|---|---|---|---|
| `review-architecture.md` | FreeSWITCH 媒体/桥接架构 | ACCEPT WITH CHANGES | 5 BLOCKER：bridge 控制等待契约、DTMF 所有权、RTCP/超时/统计归属、leg 生命周期、bridge pair 模型 |
| `review-io-performance.md` | epoll/kqueue 数据面性能 | ACCEPT WITH CHANGES | 10x 判据与 macOS 下界冲突；批量策略/跨 lane 队列/同 lane 配对/轮询固定成本 |
| `review-protocol-correctness.md` | RTP/RTCP/DTMF/ICE/DTLS 协议正确性 | ACCEPT WITH CHANGES | 3 Critical：头改写契约、源校验/AUTOADJ/jitter 被绕过、DTMF/CN 写者未定义 |
| `review-security-memory-concurrency.md` | 安全/内存安全/并发/C 专项 | ACCEPT WITH CHANGES | 5 BLOCKER：fd 所有权/close 协议、跨 lane SPSC 不成立、quiesce/ack 状态机、回收模型、共享字段所有权 |
| `review-benchmark-robustness.md` | 基准方法论与鲁棒性 | ACCEPT WITH CHANGES | harness 路径证明、基线/计数/窗口/平台指标口径、验收判据矛盾、过载/运维契约 |

## 进入阶段 1 前必须补齐的设计契约（汇总）

1. **会话线程控制等待契约 + bridge pair 模型**
   - 定义 `FAST_RELAY` 下 bridge/状态机等待控制事件/定时的替代循环，替换当前挂在阻塞
     `read_frame` 上的消息/超时/挂起/结束逻辑（`switch_ivr_bridge.c`、`switch_core_session.c`）。
   - 建立 bridge pair 双向 route 模型及建立/拆除/transfer/rebridge 生命周期。
2. **RTP 写者与改写语义冻结**
   - 单一写者：lane 或会话线程，不得并发写同一 leg 的 seq/ts/SSRC/marker/PT。
   - 冻结输入校验、SSRC/seq/ts/marker/PT 映射、回绕/不连续/重复/乱序/发送失败/重置、
     CSRC/扩展/Padding、源地址校验、AUTOADJ/ICE/STUN、jitter buffer/PLC 语义。
   - 首期固定帧长白名单 codec；其余走 legacy。
3. **DTMF/RFC2833 与 CN/DTX**
   - 不能“如需要”。首期要么 lane 完整等价实现（检测/抑制/注入/duration/end/offset/
     timestamp/事件顺序/出向 DTMF），要么所有使用 recv_te/cng_pt/AUTO_CNG/带内 DTMF
     的通道强制 legacy；写者唯一。
4. **权威 eligibility 与动态降级**
   - 默认 deny；列出谓词与判定时机；排除 jitter buffer、ICE/STUN/DTLS/SRTP/RTCP-MUX/
     RTCP passthru/events、video/text/UDPTL/T38、转码、hold/pause/mute、任何 media bug/
     录音/会议/IVR/放音、自定义 rtp_bugs 等。
   - 在 media bug 增删、录音启动、re-INVITE/PT/hold/transfer 等入口加同步 quiesce 钩子，
     确保首包处理前完成降级；与旧 `rtp-pump-*` 配置互斥/迁移关系写清。
5. **fd/socket 所有权与交接状态机**
   - 明确 quiesce → 停止提交/排空/丢弃策略 → 发布带 generation 快照 → ack → 关闭/替换 fd
     → 恢复 legacy/lane 的精确顺序；覆盖 v4/v6 family 变化、在途包、TX 队列排空、旧 poll
     事件过滤、fd ABA、leg refcount/RCU 回收、half-relay 回滚、活跃 leg 迁移（首期应禁止）。
   - 解决 `switch_rtp_t` 共享字段（flags/seq/ts/ssrc/stats/pmaps/remote_addr/DTMF/ICE/DTLS）
     的所有权、内存序、一致快照（seqlock/双缓冲）问题；明确 lane 不获取 session 锁。
6. **跨 lane 队列与数据路径拓扑**
   - “每 lane SPSC TX 队列”不成立：多源 lane 会形成 MPSC；需改每连接/每目标队列或证明多
     生产者协议、无锁内存序、批量唤醒与 missing wakeup 处理；buffer 池配额/耗尽/EAGAIN/
     ENOBUFS/部分发送/seq 分配与丢弃计数规则。
   - 批量策略需按 pps 条件化：50pps/腿时每 fd `recvmmsg(16–32)` 通常只返 1 包且有 setup
     开销；macOS recvmsg 循环到 EAGAIN 每包多一次失败 syscall；sendmmsg 不能跨 fd 合并。
   - 默认低 K（实测 K=1 最优）、同 lane 配对、禁止活跃迁移、lane 公平/过载策略。
7. **RTCP/统计/超时/事件队列归属**
   - RTCP SR 的 ts/pc/oc/SSRC 必须与实际已发送 RTP 一致（版本化原子快照）；RR loss/jitter
     由 lane 按原始入向头与单调时钟维护或明确成本；RTCP 入向事件独立有界队列、优先级/
     溢出/顺序/generation 规则；RTCP BYE 等保持 legacy 语义。
   - 媒体超时/hold timeout/max_missed_packets/媒体事件集/挂机原因/CDR/统计快照 schema 与
     `switch_rtp_get_stats` 并发安全需冻结。
8. **录音/媒体 tap 隔离**
   - 首期所有 `session->bugs`、录音/检测/会议/IVR 走 legacy；阶段 3 的 tap 必须独立异步
     I/O sink + 有界队列，不能阻塞 lane，并冻结与 legacy 逐帧/逐事件等价契约。
9. **正确性 oracle 与安全门禁**
   - 可执行契约测试：真实 libfreeswitch + 真实 UDP + 可控注入/假时钟；归一化逐包/逐事件
     对照（payload/PT/seq 增量/ts 偏移/SSRC/marker/DTMF/RTCP/统计/挂机原因）。
   - 覆盖回绕、畸形包、DTMF/CN、re-INVITE/hold/transfer、IPv4↔IPv6、录音/media bug
     动态生命周期、队列满/池耗尽/发送失败、route 边界注入、快速 churn；ASAN/UBSAN/TSAN/fuzz
     门禁；negative eligibility 断言不进入 FAST_RELAY。
10. **基准口径与验收修正**
    - 提供仓库内可执行 harness 与路径证明（如何验证真实 bridge/session/RTP 路径与 FAST_RELAY
      生效）；冻结三基线配置、计数口径/测量窗口/warmup/teardown/idle、平台 CPU/ctx/syscall/
      RSS/p99 采集方式、发送端校验（实际 pps/errors/CPU）、统计重复/显著性、JSON schema/
      退出码/失败证据、一键复现脚本。
    - 10x 判据需按平台/pps 分档并用 Phase 0 校准：IO 专家指出在 macOS 50pps/腿下，相对
      no-tick 12.8 µs/包要求 ≤1.28 µs/包与实际 poll/syscall 下界冲突；同时满足 ticking 与
      no-tick 的硬判据需 Owner/Phase 0 数据确认，不能直接把不可达阈值写死。
    - 解决 `relay+record` 与阶段范围矛盾；补 lane 过载/背压、配置热更新、mailbox/quiesce
      超时、lane 故障监督、错误恢复、统计 reset、可观测性/日志限速。

## 下一步建议

先按上述 10 项修订 redesign 文档并冻结契约，再进入阶段 0/1；修改设计后重新交独立评审，
评审通过和 QA 前不开始核心媒体代码改造，不 push。

---

# 第二轮复核汇总（redesign v2）

复核日期：2026-12-15。被审文档：`docs/review/media-dataplane/redesign.md`（v2）。
5 位专家均在各自报告追加 `## 第二轮复核（v2）`，结论仍全部为 **ACCEPT WITH CHANGES**
（无 REJECT，无遗留 BLOCKER；首轮安全 5 BLOCKER 已消解，剩余 2 项 HIGH 前置项）。

| 报告 | 第一轮后关闭情况 | 第二轮 verdict | 剩余首期前置重点 |
|---|---|---|---|
| architecture | F-12 关闭，其余主要部分关闭 | ACCEPT WITH CHANGES | N-01 seq 语义与 proxy_media 真实行为矛盾；N-02 每会话 20ms 定时器重现 ticking；N-03 RTCP socket/字段 ownership 遗漏；N-04 降级后重入规则；N-06 proxy_media vs 普通 bridge 边界 |
| io-performance | 8 项关闭（IO-2/3/4/5/9/10/15 等），7 项部分关闭 | ACCEPT WITH CHANGES | N-1 poll udata 存不下 leg*+generation（先解引用校验有 UAF/ABA）；N-2 RTCP 出向 ownership/队列溢出矛盾；N-3 每会话固定 timer 大量 wakeups；N-4 无锁邮箱/SPSC/seqlock/ack 内存序与 ABA；N-5 seq 规则内部矛盾 |
| protocol-correctness | F-03/F-09/F-10 首期关闭，F-04 基本关闭；其余部分关闭 | ACCEPT WITH CHANGES | V2-01 proxy_media 与普通 bridge legacy 语义/发送失败 seq/畸形包矛盾；V2-02 默认 AUTOADJ 与 telephone-event 导致 eligibility 误拒/判定时机未定；V2-03 RTCP socket ownership、RR 归属/快照 schema；V2-04 超时/丢包/挂机/统计 schema；V2-05 quiesce/pair 并发/socket 模式/别名 fd；V2-06 eligibility 字段与 bridge 等待等价清单；V2-07 oracle schema/双参照/对抗用例 |
| security-memory-concurrency | SMC-02/09/10 关闭，其余部分关闭，0 未关闭 | ACCEPT WITH CHANGES | R2-01 FAST_RELAY RTCP 发送 socket ownership 与 `tx_ctl` 契约（或排除 RTCP）；R2-02 关键命令邮箱满/超时/ack 可靠交付（预留槽/取消/generation 拒绝迟到 ack）；残余 MEDIUM/LOW：leg pool owner、MSG_TRUNC/recvmmsg 错误、quiesce 超时、generation 位宽、shutdown/reload、fd ABA 测试 |
| benchmark-robustness | F12、F16 关闭，F8 record 矛盾关闭；其余部分关闭 | ACCEPT WITH CHANGES | F1/F2/F4/F5/F8/F11/F13/F15：harness 断言点/计数窗口/平台指标具体契约、配置热更新、lane 监督/错误恢复/统计 reset/日志限速、JSON schema/退出码/有效 run 判定、预算与 Owner 确认 2000 calls 压力档 |

## 第二轮后进入阶段 1 前仍需冻结的主要契约（v3 待补）

1. **参考路径唯一化**：建议首期只覆盖 `CF_PROXY_MEDIA` 同 codec relay 并以真实 proxy_media
   行为作唯一 oracle；冻结 seq 在 send 前/后推进、send 失败是否回滚、非法/CC/X/P 包透传或
   丢弃、marker/ts/SSRC 逐字段表，同时给出普通 bridge 的 negative oracle（首期不进快路径）。
2. **RTCP 归属二选一并闭合**：把 `rtcp_sock_*`/`rtcp_from_addr`/`stats.rtcp`/`rtcp_frame` 等
   纳入 ownership 表；决定首期是否所有 ENABLE_RTCP 流 legacy，或由 lane poll/维护 RR 统计
   并由 session 通过 `tx_ctl`（关键命令可靠槽）生成发送 SR/RR；定义版本化 SR/RR 快照
   schema/时钟基准；明确 `fire_rtcp_events`、RTCP 独立/别名 fd、非阻塞模式保存恢复。
3. **去掉每会话固定 tick**：会话等待改为 deadline/timer-wheel + 控制事件唤醒，不为每个
   FAST_RELAY leg 添加 20ms/100ms 定时器；冻结 timeout 精度、最大延迟与 `last_activity`
   事件集、`max_missed_packets`/`execute_on_media_timeout`/挂机原因/CDR 映射 schema。
4. **默认配置与 eligibility 精确谓词**：明确 AUTOADJ（显式关闭/首包源确认后）、telephone-
   event/CN/DTMF（proxy passthrough 或统一 legacy）、全部 bridge/channel flags/vars/callback/
   early media/运行时 API 清单及基准 SDP 配置；补默认配置 negative 测试。
5. **交接/生命周期闭合**：poll udata 用 slot/index 表而非裸 leg*+generation；quiesce 在途包
   策略唯一化（排空/丢弃+marker/seq 规则）、pair 并发事务唯一协调者/锁序/回滚、socket
   `O_NONBLOCK` 保存恢复、fd 别名/混合 IPv4-IPv6、关键命令邮箱预留槽与可靠 ack、迟到 ack
   拒绝、generation 位宽与 fd ABA、leg/route pool owner；无锁队列/seqlock 内存序协议。
6. **bridge 等待等价清单与 oracle 可执行 schema**：列出 `audio_bridge_thread` FAST_RELAY
   唤醒源、lead frames/media ack/消息/private event/UNBRIDGE/answer timeout/DTMF/hold/
   pause/transfer/bridge end/CDR；oracle 归一化逐字段比较规则、双参考路径、并发/RTCP/
   队列溢出/混合地址族/EAGAIN-ENOBUFS 对抗用例、ASAN/TSAN/fuzz 门禁。
7. **基准与运维契约落表**：实际 harness 断言点/二进制身份校验/计数与窗口定义/平台指标
   采集命令/有效 run 判定/统计显著性/JSON schema/失败证据与退出码/预算与分级矩阵/
   配置热更新/统计 reset/日志限速/lane 监督恢复。

---

# 第三轮聚焦复审汇总（redesign v3）

复核日期：2026-12-15。被审文档：`docs/review/media-dataplane/redesign-v3.md`。
5 位专家均在各自报告追加 `## 第三轮聚焦复审（v3）`，结论仍全部为
**ACCEPT WITH CHANGES**（无 REJECT；首期范围已收敛到仅 `CF_PROXY_MEDIA` 同
codec relay，但进入阶段 1 前仍有需闭合的契约/安全/基准残余项）：

| 报告 | 第三轮 verdict | 主要残余重点 |
|---|---|---|
| `review-architecture.md` | ACCEPT WITH CHANGES | R-01..R-10：LEGACY→WAIT_CONTROL→FAST handshake/A 协调失败、re-INVITE 重入、RTCP 覆盖、eligibility jitter/VAD/smode/event hooks、RTCP 事件语义、bridge 超时/等待等价、quiesce 顺序细节 |
| `review-io-performance.md` | ACCEPT WITH CHANGES | G1..G6 / I-1..I-6：阶段 1 proxy-only 与 normal ticking 基线错配、低负载/单次噪声、floor flood 乐观性、指标分母与 syscall/p99/RSS/RTCP/路径 proof 退出码缺口 |
| `review-protocol-correctness.md` | ACCEPT WITH CHANGES | V3-01..V3-07：proxy_media oracle 冲突、阶段 1 基线匹配、Stage0 oracle/caveat、超时/统计/挂机 schema、handoff 细节、运行时 RTP 规则、文档限定词 |
| `review-security-memory-concurrency.md` | ACCEPT WITH CHANGES | R3-01/R3-02 HIGH：poll udata 用 slot+generation 的 ABA 风险、关键命令 ack 超时/lane 卡住/LANE_OWNED fd 隔离；其余 MEDIUM/LOW（C11 memory order、quiesce、generation 位宽等） |
| `review-benchmark-robustness.md` | ACCEPT WITH CHANGES | Stage0 结果诚实但验收契约未冻结；G 系列基准门禁/计数/窗口/平台指标/JSON schema/有效 run 判定/预算分级/热更新与统计 reset |

阶段 0 真实 harness、macOS 基线与 10x 校准见 `stage0-report.md` 与
`stage0-data/`；Linux 172 实测基线、Zig Linux 构建/parity 与平台校准见
`stage0-linux-report.md` 与 `stage0-data-linux/`。阶段 1 代码尚未开始，未提交、
未 push。

---

# 第四轮聚焦复审汇总（v4）

复核日期：2026-12-15。被审文档：`redesign-v4.md`（552 行，第三轮残余收敛稿）。
5 位专家均在各自报告追加 `## 第四轮聚焦复审（v4）`，全部 **ACCEPT WITH CHANGES**
（无 REJECT；Owner 已明确 10x 不放宽不降档、生产档 2000/5000 calls 为固定目标）。

| 报告 | 第四轮 verdict | 主要 HIGH 残余（阶段 1 编码前须关） |
|---|---|---|
| `review-architecture.md` | ACCEPT WITH CHANGES | A4-01 `queue_message`/`kill_channel(BREAK)`→`switch_rtp_break`→`ping_socket` 在 FAST 下触碰 lane socket；A4-02 `media_timeout` 自动派生 `max_missed_packets>0` 与 eligibility 冲突；A4-03..08 中等项（bug INIT 顺序、快照新鲜度 50ms vs ≤10ms、RTCP stats 归属、oracle 差异等） |
| `review-io-performance.md` | ACCEPT WITH CHANGES | IO4-01/02 seqlock 非原子字段 C11 data race、唤醒原语二义、MPSC/completion 协议与 RTCP 池归还；IO4-03 fd/slot 预算；IO4-04 burst 迟滞/结构复用与 sendto/sendmmsg 契约不一致；IO4-05..10 floor 数据统计口径/延迟桶/覆盖 |
| `review-protocol-correctness.md` | ACCEPT WITH CHANGES | V4-01 `media_timeout` 与 max_missed 冲突；V4-02 AUTOADJ 连带 `RTCP_AUTOADJ` 使初始等待不可达；V4-03 RECV_RTCP_MESSAGE 仅在 `rtcp_fresh_frame` 刷新时触发（非任意合法 RTCP）；V4-05 进入快照缺 legacy 流状态种子；V4-04/06..12 中等/低项 |
| `review-security-memory-concurrency.md` | ACCEPT WITH CHANGES | S4-01 token 未编码 RTP/RTCP fd 角色；S4-02 seqlock 非原子字段违反 C11/TSAN；S4-03 lane 写 per-session `reliable_fault_bits`/eventfd 生命周期未定义；S4-07 lane join 后释放 pool 与迟到 handle 返回 `LANE_STOPPED` 矛盾；S4-04..08 中等项 |
| `review-benchmark-robustness.md` | ACCEPT WITH CHANGES | B4-01 Stage0 `path_ok/oracle.ok`/退出码/run 脚本门禁仍缺且报告曾失实；B4-02 2000/5000 单次与 lossy run 未标 valid；B4-04 `lane_floor.c` 统计/发送拓扑/覆盖缺口；B4-03/05/06 有效 run/延迟桶/主分母口径 |

新增多 lane + recvmmsg/sendmmsg floor：`tools/media-plane-bench/lane_floor.c`，
数据 `stage0-data-linux/lane-floor.jsonl`，分析见 `stage0-linux-report.md` §7。
当前 naive 多 lane floor 在 2000 calls 已低于 7.71µs 目标（epoll/mmsg 2 lane
~7.3µs；单 lane mmsg 5.0µs 但 32–65ms 延迟），5000 calls lossless 4 lane
~7.9–8.0µs（目标 6.84µs，约 15% 差距），6/8 lane 低延迟但 9–10.7µs；证明不是
物理墙，需按 Owner 要求继续用真实实现与 io_uring/busy-poll/AF_XDP/批量优化
缩小差距，不得降档。

---

# 第五轮快速复核（v4.1/v4.2/v4.3）

- v4.1/v4.2/v4.3 连续收敛了第四轮所有 HIGH/MEDIUM 残余（控制唤醒/所有权线性化、
  AUTOADJ 确认状态机、media_timeout `(timeout+1)` deadline 与 last_media==0 哨兵、
  RTP 偏离矩阵修正、全 `_Atomic` seqlock、Vyukov MPSC/completion RUNNING、每 leg
  refcounted RTCP ring、eventfd/pipe 唯一 wake 对象、registry/handle 生命周期、
  coordinator fencing 分离 heartbeat/token、有效 run/oracle/runner/floor/schema 门禁）。
- 最终复核结果：**architecture ACCEPT（v4.3）、io-performance ACCEPT（v4.3）、
  protocol-correctness ACCEPT（v4.2）、security-memory-concurrency ACCEPT（v4.3）、
  benchmark-robustness ACCEPT（v4.2）**；无 HIGH/MEDIUM 阻断，Owner 10x 目标不变。
- 阶段 1 已开工：
  - 新增 `src/include/switch_media_plane.h`、`src/include/private/switch_media_plane_pvt.h`、
    `src/switch_media_plane.c`（wake_t、Vyukov MPSC、completion、全原子 seqlock、
    RTCP ring、leg/token/slot、epoll/kqueue lane poll + live RTP relay），已接入
    `Makefile.am`、`build/zig/sources.zig`、`tests/unit/Makefile.am`；
  - 独立核心/relay 测试 `tests/unit/smp_core_test.c` 在 172 上 PASS（含真实 UDP
    pair relay、SSRC/seq 改写、snapshot、wake/MPSC/completion/RTCP ring/token）；
  - 新增 `tools/media-plane-bench/lane_impl_bench.c`（真实 lane 原型）与
    `lane_uring_bench.c`（io_uring 多 lane floor）、`validate_runs.py` + schema；
  - 172 实测：真实 epoll lane 原型 2000 calls 7.23µs、5000 calls 4 lane 7.40µs
    （2.8% 丢包）/6 lane 8.63µs lossless；io_uring 多 lane floor 5000 calls 4 lane
    lossless **6.13µs/offered-pkt**（低于 proxy 10x 目标 6.84µs，p99 bucket 8–16ms），
    6 lane lossless 6.85µs（p99 bucket 2–4ms）；数据
    `stage0-data-linux/lane-uring.jsonl`，报告 `stage0-linux-report.md` §8。
- 仍在进行：Stage1 harness/oracle 完整落地、将 io_uring backend 集成到 core lane
  （epoll fallback）并继续压 p99/成本、FreeSWITCH bridge/session 集成与 RTCP/
  handoff/deadline 实现、真实 2000/5000 calls 生产档验证。未 commit/push。

---

# 阶段 1 集成里程碑（2026-12-15 11:0x）

- 真实 FreeSWITCH `switch_ivr_bridge.c` proxy_media 双线程 handoff 已接入：
  `LEGACY → WAIT_CONTROL → FAST_RELAY → quiesce/LEGACY_PERMANENT`（共享 pair 状态 +
  临时条件变量；A=CF_BRIDGE_ORIGINATOR 协调，B 暂停/恢复；`switch_channel` gate、
  `switch_rtp_media_plane_export/eligible`、lane pair add/remove；当前为 epoll backend，
  io_uring backend 待接入，控制唤醒/deadline 等仍为初版实现）。
- 发现并修复真实拓扑：FS proxy bridge 是「读 A 腿 socket → 写 B 腿 socket 发往 peer B」，
  lane 必须在 partner leg socket 上用 partner 的 SSRC/seq 发送（非输入腿 fd/SSRC）；
  修复后首包 seq/SSRC/ts 与 legacy 连续，oracle 全 0。
- 172 上真实桥接验证（`conf-stage1` 启用 `rtp-dataplane=proxy`，1 lane）：
  - 100 calls：lane_pairs=100，path_proof/oracle 全绿，**16.48 µs/rx-pkt**（旧 proxy
    71.75 µs，~4.35×），0.165 cores；
  - 500 calls：lane_pairs=500，path_proof/oracle 全绿，**14.99 µs/rx-pkt**（旧 proxy
    76.74 µs，~5.12×），0.750 cores，idle 0.049 cores（fast-wait 超时唤醒成本待优化）。
  - `conf/freeswitch.xml` 已恢复为 legacy 基线配置；Stage1 使用 `conf-stage1/`。
- Zig Linux 构建/autotools 构建/parity 重新 PASS（导出符号 1885；公开 API 契约快照
  1945 符号已更新）。

- 2000 calls/4000 legs 真实 bridge fast-path（2 lanes epoll，conf-stage1-2，warmup 2s）：
  lane_pairs=2000，tx 400321 / rx 400256（lossless 0.016% diff），oracle 全 0，
  **8.72 µs/rx-pkt**、1.745 cores（旧 proxy 77.08 µs / 15.43 cores → **8.84×**，
  距 10× 目标 7.71µs 约 13%），idle 0.097 cores（5s 级 fast-wait 周期/事件唤醒
  待优化）。此前发现 `switch_core.c` 在配置加载后重置 media_plane_cfg 导致 threads
  强制为 1，已修复（config_init 移到 load 前）；1 lane 时 200kpps 仅 ~119kpps
  （队列积压），2 lane 后 lossless 200kpps。
