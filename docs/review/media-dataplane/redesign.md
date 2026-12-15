# FreeSWITCH 事件循环媒体数据面（10x 目标）Redesign 方案 v2

状态：已按独立专家组第一轮审查意见（`SUMMARY.md`、`review-*.md`）修订，待第二轮独立评审。
代码状态：未实现、未提交、未 push。日期：2026-12-15。基线提交：831329c032。

## 1. 方向与根因

当前 RTP pump 仍把每包交给会话线程（ring + condvar + 拷贝 + 锁），epoll/kqueue 只做
收包前置，凭空多一跳，必然慢于旧 poll/recv 线程模型。问题不在 epoll/kqueue，而在
“每条媒体腿一个会话线程每包消费”的架构。

新方向（参考 RustPBX 0.5.0 独立 media runtime + 同 codec 零拷贝 relay fast path）：

- lane 线程内直接完成 RTP 收/路由/头改写/转发（同一 lane 内的 bridge pair）；
- 会话线程退出每包媒体路径，只负责信令、控制、定时、RTCP、事件、统计/超时判断；
- 目标：同 codec relay 的媒体面吞吐/每路 CPU 相对 FS 现有路径 ≥10x（按 §9 分平台校准）。

## 2. 范围与硬边界（首期）

### 2.1 首期 fast relay 准入（默认 deny）

新增独立 `switch_media_plane_eligible(rtp_session, channel, bridge_pair)`，只有全部满足
才可进入 `FAST_RELAY`，否则走 legacy：

- 双向/单向音频，同一固定帧长白名单 codec（首期 PCMU/PCMA，相同 clock/frames-per-packet），
  相同 PT/ptime；**不做**转码、CSRC/扩展头/Padding/多路复用流；
- 现有 `proxy_media` 同 codec relay 参考语义可覆盖（不启用 jitter buffer/PLC）；非
  proxy_media 普通 bridge 若需要 jitter/decode/frame 重定时，首期走 legacy；
- 无 `session->bugs`、无录音/检测/会议/IVR/放音/按键注入/应用媒体钩子、
  `SSF_MEDIA_BUG_TAP_ONLY`；
- 无 DTMF/CN 动态处理需求：`recv_te/te`（RFC2833 协商）或 `cng_pt/AUTO_CNG` 或带内 DTMF
  配置时，首期走 legacy（阶段 2 再实现 lane 单写者等价 DTMF/CN；首期不得以“如需要”绕过）；
- 无 hold/pause/mute/`CF_BRIDGE_NOWRITE`/`CF_SUSPEND`/`CF_ACCEPT_CNG`/自定义 `rtp_bugs`/
  AUTOADJ/ICE/STUN/DTLS/SRTP/RTCP-MUX/RTCP passthru/`fire_rtcp_events`/video/text/UDPTL/T38；
- 无 `switch_rtp_pump` 同时接管（配置互斥；新数据面开启时旧 pump 必须 off）；
- runtime 任一条件失效（re-INVITE、PT/codec/ptime 变化、hold/transfer、bug 增删、录音
  启动、源地址族/端口替换等）立即通过同步 quiesce 钩子降级 legacy；新增 bug/录音在
  首包处理前完成降级。

### 2.2 首期明确不做（legacy fallback）

转码、jitter buffer、DTMF/CN（见上）、SRTP/DTLS/ICE、RTCP-MUX/RTCP passthru/RTCP events、
视频/文本/T.38/UDPTL、会议/IVR/放音/注入、录音/媒体 bug、Windows/IOCP。
录音/媒体 tap 移至阶段 3，且不得在 lane 内同步写文件/编码（见 §8）。

## 3. 架构与热路径（阶段 1 冻结）

### 3.1 线程/拓扑

- media lane：Unix 直接 epoll(Linux)/kqueue(macOS) 抽象（不经过 APR pollfd 包装），
  每个 lane 一个线程；默认低 K（实测 K=1 最优，配置 `rtp-dataplane-threads=auto|N`，
  auto 初始 N=1，按 Phase 0 数据再调）。
- **首期 fast relay 只支持同一 lane 内的 bridge pair**：建桥时两条腿若可进入快路径，
  一起接入同一个 lane；无法同 lane（lane 满/leg 已在别处活跃/跨 lane 需求）→ 整个 pair
  走 legacy。首期不做跨 lane SPSC/MPSC 队列，不做活跃 leg 迁移；不存在“每 lane SPSC
  多生产者”矛盾。阶段 2 若要跨 lane，必须另行评审每目标队列的 MPMC/每连接队列与内存序。
- lane 分配按活跃 leg/pps 计数选择，不用 `fd % K`；lane 有最大 leg 预算与过载降级策略。

### 3.2 数据包路径（每包零锁、零每包原子、零跨线程唤醒）

1. pollset 事件携带 `(media_leg_t *leg, uint64_t generation)`；lane 本地 `fd -> leg` 表，
   O(1) 查找，校验 generation；不匹配/旧 fd 事件直接丢弃计数。
2. **单包读取默认**：每 ready fd 一次 `recvmsg`（或 `recvfrom` 到 lane pool buffer）；
   `recvmsg` 读到 `EAGAIN` 后不再额外发第二次失败系统调用，留到下一次 poll（level-triggered）。
   Linux 可在满足条件（测到 burst/高 pps 或 `rtp-dataplane-batch>1`）时用 `recvmmsg` 批量；
   50pps/腿默认 `batch=1`，避免 16–32 槽 setup 开销。macOS 无 `recvmmsg`，不循环到 EAGAIN。
3. 解析与校验：长度 ≥12、version==2、CC==0/X==0/P==0（不满足则丢弃计数，可选控制事件），
   按 eligibility 允许的 PT/codec 匹配；源地址在注册时校验/固定（首期不允许 peer 漂移，
   否则降级 legacy）。
4. 原地改写 12B RTP 头（payload 零拷贝）：按每方向 `rtp_map` 写输出 SSRC、seq、timestamp、
   PT/marker；具体映射以现有 proxy_media 参考语义为准（首期 seq/SSRC 映射，timestamp
   保持/偏移固定，PT 不变；不做 CSRC/扩展/Padding）。输入 buffer 从 lane packet pool 取，
   `sendto` 直接发到对端 leg 的 out fd，发送完成后回收 buffer。
5. **发送语义**：同 lane 直接非阻塞 `sendto`（socket 设非阻塞；处理 EINTR/EAGAIN/ENOBUFS：
   不分配新 seq，不递增发送统计，计入 drop 并限速日志/控制错误；不重试、不阻塞）。首期不
   做跨 fd `sendmmsg` 合并；同一 fd 的批量优化仅在 Phase 0/1 实测有收益后另评审。
6. 单写者：`FAST_RELAY` 期间 leg 的 RTP socket、seq/ts/SSRC/marker、RTP 发送、DTMF/CN
   状态只由 lane 写；会话线程不得写这些字段，只能通过控制命令和版本化快照交互。
7. 热路径不分配内存、不加锁、不做每包原子 RMW；lane-local 计数/状态直接更新；统计/RTCP/
   session 可见性通过 §6 的版本化快照发布。packet pool 按 lane 固定大小，耗尽则丢弃并计数，
   不阻塞。

### 3.3 控制等待与 bridge pair 模型（架构 F-01/F-05）

- 定义 bridge pair 对象（两个 leg + 两个方向 route + 共享 pair 状态）及建立/拆除/
  transfer/rebridge 生命周期。现有 bridge 是两条独立会话线程循环，快路径必须在会话层
  增加显式 `FAST_RELAY` 等待模式：
  - `audio_bridge_thread` 不再阻塞在 `read_frame` 上等待媒体包，而是等待“控制事件队列/
    定时器/会话消息/挂起/结束”事件（统一 wait 接口，带 deadline）；
  - 保留原 bridge 的 answer timeout、private event、消息解析、hangup/cause、bridge end、
    CDR、统计更新等逻辑，由定时器/控制事件驱动；定义等价清单并逐项测试；
  - 两个会话线程不互相阻塞等待；pair 级拆除由控制面顺序发起：一方 hangup/transfer →
    控制命令 quiesce 双方 → lane ack → 双方退出 fast → 正常 bridge 结束流程。
- 状态机：`LEGACY` → `FAST_RELAY`（仅 pair 原子切换；half-relay 不允许，失败整体回滚）；
  `FAST_RELAY` → `QUIESCING` → `LEGACY/FALLBACK`（或 `CLOSING`）。
- `route_add`/`route_remove` 为 lane 邮箱中的原子控制事务：处理前先停止新 RX 派发，排空/
  按策略处理在途包与 TX，发布状态快照，再 ack；session 收到 ack 后才能恢复 legacy 读/
  关闭/替换 fd。**flood 下不得无限排空**：定义 quiesce 超时/强制丢弃策略（计数、marker
  或明确接受 seq 间隙），永不卡死 teardown。旧 ack 用 generation 拒绝；session/lane 不得
  互等对方持有的锁。

## 4. fd/socket 所有权与生命周期（安全 SMC-01/03/04/05）

- **唯一所有者状态机**：`SOCKET_SESSION_OWNED` ↔ `SOCKET_LANE_OWNED`，中间只有
  `QUIESCING` 过渡；只有所有者可读/写/关闭 socket。所有权切换只能由 session 发起控制
  命令，lane ack 后才完成切换。close 只能发生在 session 拥有且 lane 已确认停止/移除
  pollset/排空引用之后；fd 关闭前经历代 generation 失效，所有在途事件带 generation 校验；
  禁止 fd 复用 ABA 旧事件命中。
- **路由/leg 对象**：由 lane 独占创建/更新/释放；session 只持不透明 handle + generation。
  控制面操作串行在 lane 邮箱中，不使用热路径 RCU 指针发布；跨 lane 指针引用首期不存在
  （只支持同 lane pair）。控制事件只携带值/拷贝数据，不携带 session/channel 指针，不回调
  session 锁；lane 不获取 session 锁。释放路径：session 删除 handle → lane 移除 pollfd/
  引用 → ack → session 释放。错误/部分初始化有回滚路径。
- **共享 `switch_rtp_t` 字段 ownership 表**（实现前写入私有头注释/文档）：
  - lane-owned during FAST_RELAY：`sock_input/sock_output` 的读写、seq/ts/ssrc、
    `last_rtp_hdr`、发送统计、入向原始统计/时间戳、DTMF/CN 相关状态（首期排除）；
  - session-owned：信令/channel flags/地址配置（修改必须先 quiesce 降级）、RTCP 定时与
    生成、超时判断、事件/CDR；
  - 只读共享：pool 生命周期、不可变映射/配置；所有跨线程读写走 §6 快照或控制命令，
    禁止无同步并发读写。

## 5. RTP/DTMF/CN/RTCP/统计/超时契约

### 5.1 RTP 头改写与状态交接（协议 F-01/F-04）

- 首期参考模型冻结为现有 `proxy_media` 同 codec relay 的可观测行为：以 production-faithful
  oracle 对同一输入流逐包比对 legacy 输出；映射规则在实现前写成表：
  - SSRC：输出固定 SSRC（每方向选定一次）；
  - seq：输出独立单调计数器，仅在实际成功 `sendto` 的 RTP 上推进；发送失败/丢弃不消耗
    seq（与 legacy 发送失败回滚一致）；输入丢失是否产生输出间隙按 legacy proxy_media
    oracle 判定并测试；
  - timestamp：按参考模型保持/固定偏移映射，处理 2^32 回绕；首期不改变时钟率；
  - PT/payload map：同 codec 白名单且 PT 映射固定；未知 PT/PT 变化 → 立即 quiesce 降级；
  - marker 按参考模型映射；输入短包/非法版本/CC/X/P 非零 → 丢弃计数（或按 oracle 若
    legacy 不同则一致化），绝不越界读。
- `route_remove` 快照交接：lane 在 ack 中发布最后成功发送 seq/ts/ssrc、最后统计快照；
  session 恢复 legacy 时继承该状态；未发送队列排空/丢弃规则明确，避免重复或乱序。
- 源地址校验：注册时锁定 peer 地址/端口；首期 AUTOADJ/源漂移/ICE 均走 legacy，防止
  UDP 反射/媒体注入。

### 5.2 DTMF / CN / 事件（协议 F-03）

首期：eligibility 强制排除任何 `recv_te/te`、`cng_pt/AUTO_CNG`、带内 DTMF、DTMF 注入/
回调需求；不能仅“如需要”处理。阶段 2 实现 lane 单写者 RFC2833/CN：lane 解析并维护
DTMF 队列/事件上报（有界高优先级控制队列）、PT/seq/ts/marker/duration/end/offset/重复
语义与 legacy 对照，会话线程仅消费事件不能并发写媒体；未完成前始终 legacy。

### 5.3 RTCP、统计、超时与事件队列（架构 F-03、协议 F-07/F-08）

- **RTCP**：首期非 RTCP-MUX 的 RTCP 接收由 lane 转发到会话控制事件队列；SR/RR 生成仍由
  会话线程在固定定时器上执行（不依赖媒体 read tick 驱动）。lane 通过版本化快照提供实际
  已成功发送的 RTP 计数/字节/ts/SSRC 与原始入向 seq/SSRC/到达时间统计；首期规定：
  - SR 的 `ts/pc/oc/ssrc` 只来自已成功 `sendto` 的包；发送失败/丢弃单独计数，不虚增；
  - RR 的 fraction/cumulative lost/jitter 由 lane 按原始入向头与单调时钟维护（或首期若
    难以等价则把需要 RR 统计的流排除在快路径外），与 legacy oracle 校验；
  - RTCP 事件队列独立、有界、高优先级、FIFO、带 generation；容量溢出策略显式（丢弃计数+
    控制错误/降级 legacy，绝不静默丢 SR/RR/BYE）；首期排除 RTCP-MUX/passthru/events/AVPF；
    BYE 保持 legacy 无动作语义。
- **统计/超时/挂机**：lane 维护 `last_activity`（定义事件集与 legacy 对齐：有效 RTP/RTCP
  等；首期仅 eligible 流量）、收/发包/字节/丢包/错误计数；快照使用 seqlock/双缓冲（lane
  写、session 读，无撕裂），`switch_rtp_get_stats`/CDR 从一致快照计算 MOS 等，禁止并发写
  shared stats。会话定时器按固定周期（如 20ms/100ms，按 legacy 语义）检查超时、
  `max_missed_packets`、hold timeout（首期 hold 均 legacy，不需要）；定义完整挂机原因映射
  （MEDIA_TIMEOUT、`-2`、poll/socket error、SRTP error 等）。超时精度与控制等待 deadline
  明确，不在 lane 热路径做定时器唤醒。

### 5.4 控制事件/邮箱协议

- session→lane 邮箱：有界 MPSC（每 lane 单消费者），命令带 generation/sequence，支持
  route_add/remove、quiesce、tx_ctl（低频控制发送）、stats_snapshot、lane_stats；lane
  每轮 poll 边界批量处理；命令完成通过 ack 事件返回；支持取消/超时/错误码。邮箱满时
  session 请求失败/降级，不得丢关键命令。
- lane→session 事件队列：每 session/每 leg 独立有界队列，至少区分 RTCP/错误/统计/DTMF
  优先级；事件携带值拷贝 + generation，不携带裸指针；溢出计数并可观测；唤醒用 eventfd/pipe
  合并（非每包）。
- lane 不阻塞在 session 队列上；session 不阻塞在 media 热路径上；所有队列容量/超时/
  清理规则明确，避免死锁/优先级反转。

## 6. 批量、内存与性能约束（IO 审查）

- 默认无 per-packet 分配/拷贝：lane packet pool 按 MTU 上限（如 2048）分块，buffer 从
  RX 到 sendto 零拷贝；源地址在 recv 时写入小结构（只收实际 family 大小，避免固定
  128B 拷贝），报文头原地改写。
- `recv` 策略：默认 level-triggered 每 fd 每次 poll 读 1 包；仅 Linux 且检测到 burst 时
  `recvmmsg`；避免 macOS 每包额外 EAGAIN 系统调用。send 默认直接 `sendto`（非阻塞、
  connected/非 connected 语义明确），不做跨 fd 合并；后续 send batching 需数据支持。
- 每 lane 最大 leg 数/包池配额/队列上限；池耗尽/过载时丢弃并计数/上报，不能阻塞其他 leg；
  lane 公平性按每轮每个 fd 处理包数上限（防单一 flow 饿死其他 leg）。
- 热路径状态紧凑（每 leg 仅路由/映射/计数，约百字节级），保持路由/leg 元数据 cache 友好；
  明确 cache line 对齐与结构布局，不在热路径触碰 session 大对象。
- 可选 Linux 绑核后续评估，默认关闭；macOS affinity 仅 best-effort/通常不可用。

## 7. 代码落点与配置

- `src/switch_media_plane.c`：lane/pollset 抽象、packet pool、控制邮箱、事件队列、
  统计快照。
- `src/switch_media_leg.c`：leg/route/pair 生命周期、RTP 校验改写、所有权状态机、quiesce。
- `src/include/switch_media_plane.h`、`src/include/private/switch_media_plane_pvt.h`。
- 集成：`src/switch_rtp.c`、`src/switch_core_media.c`、`src/switch_ivr_bridge.c`、
  `src/switch_core_media_bug.c`（bug/录音增删同步降级钩子）、`src/switch_channel.c`/
  `switch_core_session.c`（控制等待/唤醒/deadline 接口）。
- 配置（默认 off，与旧 `rtp-pump-*` 互斥校验）：
  `rtp-dataplane=off|relay|auto`、`rtp-dataplane-threads=auto|N`、
  `rtp-dataplane-batch=1`（Linux 可选 >1）、`rtp-dataplane-max-legs-per-lane`。
- 旧 pump/legacy 保留可配置回退；不删除旧路径。

## 8. 录音/媒体 tap（阶段 3，首期强制 legacy）

首期/阶段 2 所有 `session->bugs`/录音/检测/放音/会议/IVR 均在 eligibility 排除；bug 增删/
录音启动 API 必须同步 quiesce 先降级 legacy 再处理首包。阶段 3 若实现 tap：
- 独立 sink 线程/有界 batch 队列（非阻塞 lane），lane 仅做 packet 拷贝入队，队列满计数/
  丢弃可观测；不得在 lane 内写文件/编码；
- 冻结与 legacy 的逐帧/逐事件等价契约（方向、native encoded 帧、codec/重采样/时序、
  pause/resume/stop、文件轮转/混音、DTMF/CN 顺序）及动态 bug 生命周期；
- 未满足前录音长期走 legacy。

## 9. Production-faithful 基准与可证伪口径

### 9.1 Harness 与路径证明

- 仓库内新增可执行基准工具（`tools/media-plane-bench/`，一命令构建/运行，macOS/Linux），
  **必须链接真实 libfreeswitch 并执行真实会话/bridge/RTP 代码路径**，不得复制简化模型。
  - 提供运行时路径证明：通过生产 API/仅测试可读断言确认（a）实际创建了真实 session/
    bridge/switch_rtp 对象；（b）`new-dataplane` 运行时确实处于 `FAST_RELAY` 且 lane 计数
    增长、会话线程无媒体帧读取；（c）legacy 模式确实走原 `switch_rtp_read/write` 路径；
    （d）发送/接收使用真实 UDP socket，包经过真实 bridge/pair 路由。
  - 发送端/接收端独立进程，不计入 FS CPU；校验 sender 实际 pps/errors/CPU/socket buffer，
    丢弃任何 sender 未达到目标的 run；不可复用的 `--sender-threads` 参数删除。
  - 端口动态分配并绑定冲突检查（避免固定端口/TOCTOU）；输出 JSON schema、commit/host/
    loadavg/编译参数/原始 CSV、失败证据和退出码；脚本可一键复现。
- 三基线配置冻结并逐项记录：`legacy-ticking`（默认 softtimer 20ms）、`legacy-no-tick`
  （已支持 notimer-during-bridge）、`new-dataplane`；每个 run 隔离执行（不同时跑基线和
  新路径，避免争用），每档 4s load + 10s idle、warmup、至少 5 次重复取 median/min-max；
  loadavg/噪声超阈值标记无效或重跑；旧 standalone 12.8/19–20 µs 仅作诊断，不作验收基线。

### 9.2 计数与指标口径

- 术语：`leg/RTCP socket` = 一条媒体腿；`call` = bridge pair（两腿）；`packet` 除非特别
  说明指被 FS 处理的 RTP 数据包（不含 RTCP/DTMF/空包/控制包；这些单独计数）。
- 窗口：排除 warmup（首包后稳定期）、启动/teardown 单列；CPU 采样为整个 FS 进程
  `getrusage`/平台等价（Linux `/proc`/cgroup、macOS `proc_pid_rusage`），包含所有线程/
  内核时间，排除 sender 进程；ctx、syscall（recvmsg/recvmmsg/sendmsg/sendmmsg/epoll_wait/
  kevent）、RSS、p99 延迟、丢包/乱序/重复均有平台采集定义与原始计数来源。
- 必报：`cpu_us_per_pkt`、`%core/leg`、`N 路核数`、lane/控制线程 CPU 拆分、syscall/pkt、
  ctx/pkt、丢包/乱序/重复、p50/p99/p999、idle CPU/10s、RSS/leg、同 lane 比例、batch 统计。
- 矩阵分级：主验收 `1000 calls`（2000 legs，50pps/方向，G.711 20ms，定时 4s+10s）
  + 诊断档 `100/500/2000 calls`、`10ms` 压力、`churn`、`relay+record`（阶段 3 单列）；
  Phase 0 评估运行预算（避免 ~360 配置全矩阵盲跑）。

### 9.3 硬验收与平台校准

- 主目标：同 codec relay（1000 calls，50pps/方向，无丢包）`new-dataplane` 相对
  `legacy-ticking` 与 `legacy-no-tick` 的 `cpu_us_per_pkt`/`cores_per_leg` 提升 ≥10x；
  `relay+record` 阶段 3 单独设同等目标，不与无录音混报。
- **平台校准门禁**：Phase 0 在本机 macOS 和 Linux 分别测真实 legacy 基线与最小系统调用
  下界；若某平台/负载的相对 no-tick 10x 与实测下界冲突（如 macOS 无 recvmmsg/50pps/腿
  poll+recv 下界），必须在编码前把实测证据和可达上界提交 Owner 决策平台/基线阈值；不得
  静默降标，也不得把不可达阈值硬写进实现验收。ticking/no-tick 三项基线均如实报告。
- 功能等价判据（替代“丢包不高于基线”）：可执行归一化逐包/逐事件 oracle（§10）；失败
  即停并输出成本拆分，不事后改口径。

## 10. 正确性 oracle 与安全门禁

在阶段 1 编码前落地可执行契约测试（真实 libfreeswitch + 真实 UDP + 可控注入/假时钟）：

- 同一输入流分别跑 legacy 与 fast，按归一化语义比对：payload 字节、PT、seq 增量、
  ts 偏移/回绕、SSRC、marker、DTMF/CN 事件（阶段 2）、RTCP 字段关系、统计/挂机原因/CDR。
- 对抗用例：seq/ts 回绕；短包/畸形 CC/X/P/长度/截断/未知 PT/PT 变化；乱序/重复/丢包注入；
  源地址漂移/伪造源（negative eligibility）；re-INVITE 同/异 codec/PT/ptime、IPv4↔IPv6、
  hold/unhold/mute/pause、transfer/rebridge、双方同时挂机；route_add/remove 边界注入；
  录音/media bug 动态增删；队列满/包池耗尽/sendto EAGAIN/ENOBUFS/目标 lane 故障；RTCP
  突发/队列阻塞/溢出；快速 churn；ASAN/UBSAN/TSAN + 畸形包 fuzz；negative eligibility
  断言绝不进入 FAST_RELAY。故障注入下无 UAF/double-close/死锁/资源泄漏。
- 安全清单（C 专项）：输入长度/整数溢出/越界/对齐/严格别名/NULL/未初始化/错误路径清理/
  format string/配置与 fd/端口校验/pool 可失败分配；所有契约纳入评审 checklist。

## 11. 实施阶段与答辩门禁

- **阶段 0**：production-faithful harness + 路径证明 + 正确性 oracle 骨架；测真实
  ticking/no-tick 基线与平台下界；冻结 §9 阈值/口径，输出报告后再定是否进入阶段 1。
- **阶段 1**：lane 数据面内核（同 lane pair、控制邮箱/事件队列/快照/所有权状态机、
  零拷贝 relay、默认 off）+ oracle/安全门禁；只覆盖 §2.1 白名单。
- **阶段 2**：bridge/会话控制等待接口接入、RTCP/统计/超时/事件、动态降级、DTMF/CN 单写者
  （如实现）与扩展 eligibility；补回归。
- **阶段 3**：独立异步录音 tap（§8）；按收益/风险决定是否做 SRTP/DTLS 等。
- 每个阶段变更说明 + 独立多角色评审 + 独立 QA 后提交；不 push；阶段 1 前必须完成
  redesign v2 第二轮评审通过。
