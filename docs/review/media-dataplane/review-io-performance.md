# 事件循环媒体数据面 Redesign —— I/O / 事件循环 / 系统性能独立评审

- 评审对象：`docs/review/media-dataplane/redesign.md`（基线 `831329c032`）
- 评审范围：只读审查；结合 `src/switch_rtp_pump.c`、`src/switch_rtp.c`、
  `tools/rtp-pump-bench/bench.c`、`docs/review/rtp-pump-followup/affinity.md`、
  `docs/review/performance.md`
- 角色：高性能网络 I/O / 事件循环 / 系统性能专家
- 结论：**ACCEPT WITH CHANGES**（架构方向成立，但性能判据、批量收发策略、
  跨 lane 拓扑、同 lane 配对/迁移、录制 tap 与若干每包隐藏成本必须在首期修正）

---

## 0. 总体判断

设计中最关键、也正确的部分：

1. **把媒体处理从“每腿一个会话线程”迁到“lane 线程独占腿状态”**，去掉每包
   ring 交接、per-entry mutex、condvar 唤醒会话线程和第二次 payload 拷贝，这是
   当前 pump 相对旧 notimer 路径变慢的主要根因，方向正确。
2. **同 codec、同 lane 配对时在 lane 内直接原地改 RTP 头并转发**，腿热状态压缩、
   无每包锁/原子操作、统计走控制面快照，符合高吞吐事件循环的常规做法。
3. **Packet pool 放 lane 级而不是每腿固定 ring**，可消除当前每腿 34–68KB
   （1000 腿 34–68MB）的固定工作集，方向正确。
4. **保留 legacy fallback，明确 ICE/DTLS/SRTP/转码/会议/IVR 首期不走快路径**，
   范围控制合理。

但设计目前有四个关键问题会直接决定“10x 是否可达”和“快路径是否真的无隐藏
每包成本”：

- **10x 硬判据在 macOS 50pps/腿 场景下与系统调用/事件循环物理下界冲突**，必须按
  平台和负载区间分开定义；
- **`recvmmsg`/`sendmmsg` 在 50pps/腿、每条腿独立 UDP socket 的模型下几乎不能形成
  有效批量**，且 macOS 上“recvmsg 循环到 EAGAIN”本身会引入每包一次额外失败
  系统调用；
- **跨 lane TX 队列的 SPSC 拓扑、buffer 所有权、头改写归属、唤醒合并和配对迁移**
  尚未定义，若按字面实现会退回每包跨线程交接或共享状态原子操作；
- **录音 tap 在 lane 内同步写文件/编码**是明确的反模式，会阻塞整条 lane 的所有
  通话，必须独立 sink 线程 + 有界批量队列。

---

## 1. Findings

### IO-1 [Critical] 10x 硬验收判据在 macOS 50pps/腿 场景下不可达，且两平台未分开

- **证据**
  - `redesign.md` §6“硬验收判据”：1000 腿 50pps/方向 same-codec relay，
    `cpu_us_per_pkt(new) <= cpu_us_per_pkt(legacy-ticking) / 10` 且
    `<= cpu_us_per_pkt(legacy-no-tick) / 10`（即 no-tick 12.8 µs/包时要求
    ≤1.28 µs/包）。
  - `docs/review/rtp-pump-followup/affinity.md` §2/§3：本机 macOS 实测 K=1
    当前 variant B 中位 `cpu_us/pkt=16.34`，其中 lane ≈8.0、consumer ≈8.1；
    线性拟合 lane CPU ≈ **9.5–11.4 µs/poll iteration + ≈3.8–4.0 µs/packet**，
    `polls/packet≈0.293`、`events/poll≈3.4`。旧 no-tick 模型为
    `tools/rtp-pump-bench/README.md:153` 的 **12.8 µs/包**。
  - `redesign.md` §3.1：macOS 只能 `kqueue + recvmsg`，Darwin 无公开
    `recvmmsg`；每包至少仍需一次 `recvmsg` + 一次 `sendto/sendmsg`，另加轮询
    `kevent` 摊销。即使新设计完全去掉 consumer 的 ~8µs 和 ring 的锁/拷贝/cond，
    仅 lane 侧 syscall + poll + 头解析就很难低于 ~3–6 µs/包，离 1.28 µs/包
    有数量级差距。
  - `redesign.md` §1 的“当前 pump 19.3–20.6 µs/包”来自 standalone bench，
    并非真实 FreeSWITCH 生产路径；文档 §6 自己也要求 production-faithful
    baseline，但硬判据已先写死，未测基线就先承诺 10x。
- **影响**
  - 即使架构正确，验收会因物理下界直接失败；或者团队被迫用极端手段（忙轮询、
    不可接受延迟/空闲 CPU）凑指标，导致设计目标失焦。
  - Linux（epoll+recvmmsg/sendmmsg+更低 syscall 成本）与 macOS（kqueue 无批处理）
    的真实上限差异很大，用同一套 10x 门槛无法反映系统能力。
- **修复建议**
  - 保留 10x 作为 stretch goal，但首期硬门槛按平台和 pps 区间分别定义（见 §3
    建议阈值），并在 phase 0 先测 real FS `legacy-ticking`/`legacy-no-tick` 与
    direct-relay 微基准（variant C），再锁定门禁。
  - 明确“每包 CPU”不随 lane 数下降：多 lane 只能并展核数，不能降低
    `cpu_us_per_pkt` 中的 syscall 下界；不要用多核并行掩盖单包成本。
  - 报告必须同时给出 syscall/pkt（成功 recv、EAGAIN、send、poll 分开计数）、
    poll/pkt、events/poll、ctx/pkt 与 CPU 拆分，否则无法区分“系统调用下界”与
    “实现退化”。

### IO-2 [Major] “每 fd recvmmsg 16–32 包”在 50pps/腿模型下收益极小，甚至负收益

- **证据**
  - `redesign.md` §3.1.2 要求 Linux 对每个 fd 用 `recvmmsg`（每批 16–32 包）排空。
  - 50pps/腿即 20ms 才 1 包；1000 腿 K=1 实测 `events/poll≈3.4`（affinity.md），
    单个 fd 在一次 poll 中通常只有 1 个数据报。`recvmmsg` 仍需初始化
    `vlen=16/32` 的 `mmsghdr`/`iovec` 数组、内核逐条填充，实际只返回 1 条，
    setup 成本高于直接 `recvmsg`；只有突发或高 pps 档（如 10ms ptime=100pps/腿
    且 lane 被延迟）才可能连续排空多包。
  - `sendmmsg` 只能对**同一 fd、同一目的地址**批量发送。桥接两条腿各有自己的
    UDP socket 和远端地址，跨腿无法合并到一次 `sendmmsg`；同 lane 多腿也不能
    合并。因此“批量 TX”通常只能批量“唤醒目标 lane / 一次处理多腿”，不能把
    每包 `sendto/sendmsg` 变成批量系统调用。
  - `redesign.md` §3.1.3 写“同 lane 直接 sendto/sendmsg 发给对端”，未说明发送
    是否仍为每包一次 syscall。
- **影响**
  - 设计文档给人“Linux 批量收 + 批量发可消除每包 syscall”的错觉，实际在 50pps
    主场景仍接近 **1 recv + 1 send (+ 可能 1 EAGAIN) 每包**，直接决定 IO-1 的
    10x 不可达。
  - 固定用 `recvmmsg(vlen=16)` 可能让收包路径比 `recvmsg` 更慢。
- **修复建议**
  - 低压/低 pps 默认 `recvmsg/recvfrom` 单包处理；仅在确认同一 fd 队列深度 >1
    或高 pps/突发档使用 `recvmmsg`，并复用 lane 级常驻 `mmsghdr/iovec` 数组，
    避免每次调用 memset 16/32 项。
  - `sendmmsg` 仅用于同一 fd 上确实排队了多个发往同一目的地的包（例如积压的
    DTMF/重传/同腿突发）；不要把它写成跨腿批量 TX 的通用收益。
  - 把“每包 syscall 数”作为 benchmark 一级指标；若要突破每包 syscall 下界，
    后续可单独评估 Linux `io_uring`/UDP GSO 等，但不要混入首期。

### IO-3 [Major] macOS “recvmsg 循环到 EAGAIN”引入每包额外失败系统调用，设计未规避

- **证据**
  - `redesign.md` §3.1.2：macOS kqueue + `recvmsg` 循环到 EAGAIN。
  - 当前 `tools/rtp-pump-bench/bench.c:659-678` 的 `drain_leg()` 也是
    `recv()` 直到 EAGAIN；`src/switch_rtp_pump.c:370-409` 的 lane 收包循环同样
    在读完包后再调用一次 `recvmsg` 拿 EAGAIN。
  - affinity.md §3 的 lane 拟合含 ~3.8–4.0 µs/packet 基础成本，其中包含每包一次
    成功 recv + 一次失败 EAGAIN；macOS 上没有 `recvmmsg` 的“返回数量即知是否
    排空”优化，EAGAIN 是纯额外 syscall。
- **影响**
  - 50pps/腿时每次 kqueue 事件通常 1 包，每包固定多一次 syscall，直接吞噬
    移除 ring/consumer 带来的收益；与 10x 目标冲突。
- **修复建议**
  - macOS/kqueue 默认采用 **level-triggered、一次事件读一个数据报**：读完后
    直接回到 `kevent`，若内核仍有包会再次上报 fd，由同一次 kevent 批量摊销；
    不要每包立即再 `recvmsg` 探测 EAGAIN。
  - 若用 edge-triggered/高 pps 批量，明确条件：至少读到 batch 上限或内核返回
    短批，且只在连续满批时继续 drain；对突发档实测 EAGAIN 占比。
  - Linux epoll 同样评估 level-triggered 单包 vs edge-triggered drain 到 EAGAIN
    的 syscall/poll 权衡，不要默认复制旧 pump 的 drain-to-EAGAIN 形态。

### IO-4 [Major] “每 lane SPSC TX 队列”拓扑不成立，buffer 所有权/头改写归属未定义

- **证据**
  - `redesign.md` §3.1.3：“跨 lane 走每 lane SPSC TX 队列，按批唤醒目标 lane”；
    §3.2：“控制面更新通过 lane 控制邮箱串行执行，或使用 RCU/epoch 发布”。
  - 若任意源 lane 都可向目标 lane 投递，目标 lane 的队列是 **MPSC**
    （多生产者），不是 SPSC；若做成每源→每目标队列，则是 N² 级队列，
    需明确规模/调度。
  - 同 lane 配对失败时，源 lane 在 §3.1.3 的流程里“先原地改输出 SSRC/seq/ts
    偏移再入队”，这会读取/修改目标腿的输出状态（seq/ts 基数、SSRC、PT 映射、
    统计、目的地址）。这些状态属于目标 lane 独占；跨 lane 访问必然引入锁/原子
    操作或数据竞争，违背“热路径无锁/无原子”目标。
  - 零拷贝 buffer 跨 lane 后，源 lane 不能 `sendto` 完成即回收；需等目标 lane
    发送完成，buffer 所有权/回收路径未定义。
- **影响**
  - 字面实现跨 lane 时会退化为每包原子/锁 + 每包跨线程唤醒（甚至每包 pipe/eventfd
    写），与设计目标相反；buffer 生命周期错误会导致 UAF/泄漏或额外拷贝。
- **修复建议**
  - 明确所有权：**每条腿的可变输出状态（输出 seq/ts 偏移、SSRC、PT 映射、
    目的地址、发送/接收统计）只由所属 lane 修改**。跨 lane 时源 lane 只把
    “已收到的数据报 + 元数据（源腿 id、长度、is_rtcp/flags）”入队，由目标 lane
    解析、改头、发送并更新统计。
  - 队列拓扑二选一：(a) 固定小 N（如 ≤8）时每有序 lane-pair 一条 SPSC 队列
    + 目标 lane 轮询；或 (b) 每目标 lane 一条 MPSC 批量入队（每批一次
    exchange 获取节点，非每包原子）+ 明确多生产者同步协议。不要笼统称 SPSC。
  - Buffer 归还：目标 lane 发完后批量归还到源 lane 的回收队列（每批一次），
    或采用 lane 本地池 + 跨 lane 批次借用，避免每包远程 free/原子。
  - 唤醒：目标 lane 仅在 parked 且 pending 标志未置位时写一次 eventfd/pipe，
    一个批次只唤醒一次；eventfd 天然合并，pipe 必须加 pending 标志避免写满。
  - 明确同 lane 占比目标；若跨 lane 比例高，需重新评估配对策略或直接回退。

### IO-5 [Major] 同 lane 配对、负载均衡与迁移互相冲突；K 值选择与实测趋势相反

- **证据**
  - `redesign.md` §3.2：“同 lane 配对：建桥时优先让两条腿同 lane；lane 分配按
    活跃 leg/pps 负载，不再使用 fd % threads”。两条腿通常在 originate/answer
    阶段分别创建，桥接关系确定时可能已在不同 lane；要求同 lane 就需要把已有
    腿迁 lane（quiesce + 从旧 pollset 删除 + 加入新 pollset + 重建状态）。
  - `affinity.md` §2/§3 实测：1000 腿 50pps 下 **K=1 最优**（K1 16.34 vs
    K2 21.32 vs K4 26.47 µs/包）；K>1 的主要代价是 poll 批量坍塌
    （polls/pkt 0.293→0.792→0.984，events/poll 3.4→1.2→1.0）及 ctx/pkt 上升。
  - 配对优先 + 按负载选 lane 可能导致大量 bridge 对对落到同一 lane（热点），
    与均衡冲突；运行时迁移活跃通话会引入控制面 burst、包乱序/丢失风险和
    generation/排空复杂度。
- **影响**
  - 如果配对策略使部分 lane 过载，K=1 可能仍是最优；若频繁跨 lane，回退到
    IO-4 的跨 lane 队列；若运行时迁移，增加 churn 期丢包/延迟。
- **修复建议**
  - 默认推荐 K=1（或配置默认少量 lane），并规定“每 lane 最大腿数/pps 预算”，
    超过预算才开第二 lane；不要仅按 `active_leg/pps` 做动态迁移。
  - 配对算法写成明确约束：新腿优先选已有配对腿所在 lane，但该 lane 未超预算；
    否则选最低负载 lane；建桥时若两腿不同 lane，默认走跨 lane 快路径或
    在**媒体开始前**静默迁移，禁止在有媒体流量期间裸迁。
  - 明确迁移只在 quiesce/route_remove + lane ack 后发生，保留 seq/ts/SSRC 映射；
    统计同 lane 配对命中率、因均衡失败的跨 lane 比例，并纳入验收指标。
  - 在 Linux 必须复测 K=1/2/4 pinned/unpinned（affinity.md §3 已给出方法），
    Linux 结果不得用 macOS 数字推断。

### IO-6 [Major] 轮询固定成本被低估；仅去掉全局锁/epoch broadcast 不足以解决 poll overhead

- **证据**
  - `redesign.md` §3.1.6 称去掉每轮 `is_running` 全局锁、`tx_lock`、epoch 全局锁
    和 `cond_broadcast`。
  - 这些确实是当前 `src/switch_rtp_pump.c:524-579` 的缺陷（每轮 poll 都锁
    `PUMP_GLOBALS.lock`、`epoch++`、`cond_broadcast`），但 affinity.md 的线性拟合
    表明 lane CPU 的主要项是 **~9.5–11.4 µs/poll iteration**（`kevent` 本身、
    wakeup、扫描/调度），在 0.293 polls/pkt 下约 3 µs/pkt；锁/epoch/broadcast
    只是其中一小部分。
  - 当前 pollset 上限 `SWITCH_RTP_PUMP_POLLSET_SIZE=1024`
    （`src/switch_rtp_pump.c:60`），每腿最多 2 fd（RTP+RTCP），>512 腿/lane 会
    在一轮内切片多次（performance.md P20）；新设计未定义每 lane fd 预算与
    event buffer 大小。
  - 新设计没有说明 lane 的 idle poll timeout、统计快照发布周期、控制邮箱唤醒
    是否会引入新的固定 100ms/10Hz 唤醒。
- **影响**
  - 即使消除所有锁，50pps 主场景的 poll 摊销仍可能是最大单项成本；10x 判据
    继续不可达。fd/lane 过大时事件切片会放大 poll 次数，尤其在绑定配对后某
    lane 腿数增加。
- **修复建议**
  - 去掉每轮全局锁/epoch broadcast：epoch 不发布全局变量；屏障只需在控制操作
    时按 lane ack（或每轮原子/relaxed 递增但无全局锁，且仅在需要屏障时读取）；
    正常迭代零全局同步。
  - 按 fd 数调整 epoll_wait/kevent 的 maxevents（如 256/512/1024 可配置）并
    设每 lane 最大腿数/fd 预算；超过预算拆 lane 或按配对/负载重分配。
  - 明确 lane 空闲时阻塞在 poll+控制 fd，不设固定 100ms 轮询（只有需要发布
    快照/定时器时才设最近超时）；把 idle wake 率纳入指标（建议 ≤1–10 Hz/lane，
    取决于统计快照周期）。
  - 若要减少 polls/pkt，需要区分“低延迟模式（单包即处理）”与“高吞吐模式
    （允许亚毫秒级 coalescing/批量）”；后者必须实测 p99 延迟与空闲 CPU，
    不能默认开启忙轮询。

### IO-7 [Major] 发送路径 fd/阻塞/背压/目的地址语义未定义

- **证据**
  - `redesign.md` §3.1.3 只写“同 lane 直接 sendto/sendmsg 发给对端…发送完成回收
    buffer”，未定义：使用 `sock_input` 还是 `sock_output`（存在地址族不一致或
    RTCP 独立输出 socket 的情形）、socket 是否 non-blocking、EAGAIN/ENOBUFS 如何
    处理、blocking send 是否会卡住整条 lane、目的 sockaddr 是否每包拷贝、
    symmetric RTP/远端地址学习如何更新。
  - 当前 `src/switch_rtp.c:2569` 强制 input socket non-blocking，且旧 TX 路径
    忽略/误计 sendto 失败（performance.md P2/P5）；新设计若不吸取会重演静默丢包。
- **影响**
  - lane 内阻塞发送会让一条腿的拥塞拖垮整条 lane 的所有通话；non-blocking 无
    背压策略会丢包且难定位；错误 fd 会导致源端口/地址族错误；每包
    `sockaddr_storage` 拷贝（128B）是已测到的隐形每包成本（performance.md P3）。
- **修复建议**
  - 明确 per-leg 输出 fd（支持 `sock_output`/RTCP out fd，地址族不一致也能发），
    在控制面 route_add 时解析并缓存目的 `sockaddr`（含长度/地址族），热路径
    不拷贝/不重建 sockaddr。
  - 发送必须 non-blocking；返回 EAGAIN/ENOBUFS 时按明确策略处理（短重试上限或
    直接丢弃并计数 `tx_drops`，绝不阻塞 lane/不静默计成功）；处理 ICMP/ECONNREFUSED
    等错误事件，避免重复错误触发 poll 空转。
  - 评估固定远端、非 symmetric RTP 的 eligible 腿使用 connected UDP socket
    （`send/recv`，内核缓存目的路由）以减少每包查表；明确 re-INVITE/地址变化
    时控制面 reconnect/回退，symmetric RTP 或 ICE 腿不启用 connected 快路径。

### IO-8 [Major] RTCP/DTMF/会话唤醒与 RTCP 统计映射缺少可执行语义

- **证据**
  - `redesign.md` §3.2/§3.3：控制事件上报 RTCP、DTMF/RFC2833（如需要）、socket
    错误、统计阈值/超时快照；会话线程负责 RTCP 生成/处理、超时。
  - 当前 `switch_rtp.c` 的 `read_rtp_packet`/`rtp_common_read`
    （`src/switch_rtp.c:6843-6975, 8459-8690`）把每包读取与
    `switch_ivr_parse_all_messages`、DTMF `do_2833`、timer step、jitter/状态机
    耦合；FAST_RELAY 下若会话线程仍每包返回/唤醒，收益消失。
  - 设计未说明：PT=101 DTMF 包在快路径是否仍转发、如何通知应用而不每包唤醒会话；
    会话不再消费媒体后，RTCP SR/RR 需要的输出 SSRC/seq/ts/包数/字节数如何从
    lane 统计精确映射；RTCP 包/DTMF 是否可能造成每包 session wake。
- **影响**
  - 若每收到 DTMF/RTCP 就唤醒会话，1000 腿下异常流量会造成大量跨线程唤醒；
    若永不通知，DTMF 功能码/IVR/应用事件语义破坏。RTCP SR 时间戳/SSRC/计数
    与实际转发流不一致会导致对端同步/抖动统计错误。
- **修复建议**
  - 定义明确事件分层：普通媒体包绝不上报；PT=101 DTMF 在快路径按媒体转发并
    做事件合并（一个按键事件一次/按键结束事件一次，批量通知所属会话），
    仅应用需要消费 DTMF 时通知；RTCP 低频事件按批量/掩码通知；socket 错误
    去重上报。
  - FAST_RELAY 会话等待改为“控制事件 + 有限超时”，禁用每包 timer/softtimer
    唤醒；会话线程只做信令/RTCP/超时/统计快照。
  - lane 维护每条腿输出方向的 seq/ts/SSRC 映射与转发包/字节计数；控制面定期
    发布快照（如 100ms–1s，可配置）供 RTCP SR/RR/超时检测使用，并定义快照
    精度对 RTCP 的影响；禁止每包原子更新共享快照。
  - 对 DTMF 的 seq/ts 连续性、RTCP 映射和事件时序补正确性测试（oracle）。

### IO-9 [Major] 录音 tap “lane 内 sink 写文件/编码”是阻塞 lane 的性能反模式

- **证据**
  - `redesign.md` §3.4：“lane 内维护 tap 列表：per packet copy 到 batch/ring，
    由 lane 内 sink 批量写文件/编码；不唤醒会话线程。”
  - §6 要求 `relay+record` 单独报告并设“同等目标”。
- **影响**
  - 文件 I/O、编码、磁盘抖动/反压会阻塞整条 lane，导致该 lane 所有腿 RTP 抖动
    与丢包；tap 每包拷贝是不可避免的额外成本，若同步编码进 lane 更会放大；
    1000 腿录音的写入带宽/元数据压力不可忽视。
  - “同等 10x 目标”在加录音后通常不可达，除非单独定义相对开销。
- **修复建议**
  - lane 只做“每包拷贝到 tap slab/描述符 + 入有界无锁批量队列”，**绝不**在
    lane 线程做文件 I/O 或编码；由独立 tap/sink 线程（可 per-lane 或共享池）
    批量 `writev`/大块写入（如按 64KB 或 100ms 聚合）。
  - 队列/内存有界；磁盘慢或满时按策略丢 tap 数据并计数，不反压 lane/不阻塞
    媒体转发；tap buffer 生命周期用引用/批量归还，避免每包原子引用计数。
  - 验收分开：relay+record 报告相对 relay 的额外 CPU/延迟与相对 legacy 的
    目标，明确是否仍要求 10x；不要把录音成本混入无录音 relay 数字。

### IO-10 [Major] 每包源地址/metadata 拷贝与 recv 参数未优化，存在隐藏每包成本

- **证据**
  - 当前 `src/switch_rtp_pump.c:375-418` 每包 `memset(&src,0,128)` +
    `recvmsg` 填 `sockaddr_storage` + `memcpy(&slot->src,...)`；performance.md
    P3 已指出 ~270B sockaddr 拷贝/包。
  - `redesign.md` §3.1.3 只提原地改 RTP 头，没有说明是否保留每包
    `sockaddr_storage`、是否用 `recvfrom`/`recvmsg` 捕获源地址、池 slot 元数据
    布局。
- **影响**
  - 50pps 小包场景下 128B 结构体清零/拷贝、cache line 污染不可忽略；slot 带
    `sockaddr_storage` 使每 buffer 元数据膨胀并降低 cache 密度。
- **修复建议**
  - 固定远端、非 symmetric 学习的 eligible 腿：接收用 `recvfrom(fd, buf, len,
    flags, NULL, NULL)` 不填源地址（Linux `recvmsg` 不设 `msg_name`），完全省去
    每包地址拷贝；目的地址缓存在腿热状态。
  - 若需要源校验/对称 RTP，只在控制面策略允许的路径上捕获并按实际长度比较，
    不要每包 memset 128B；明确 symmetric RTP 腿是否 eligible。
  - pool slot 元数据保持紧凑（len、flags、is_rtcp、leg id/owner 等），与 payload
    分离或按 cache line 对齐，避免把 2KB payload 与元数据混在一起造成额外 miss。

### IO-11 [Major] 头改写/seq-ts 映射的每包正确性与成本约束未冻结

- **证据**
  - `redesign.md` §3.1.3 要求原地改 12 字节头（PT/SSRC/seq/ts 偏移、marker），
    但未限定 RTP 头扩展、CSRC、padding、PT 映射表的实现方式；未说明 seq/ts
    偏移是固定 delta 还是基于上一包的增量跟踪。
  - §3.2 排除 RTCP-MUX/DTLS/SRTP/ICE，但未明确 RTP header extension、CSRC、
    RFC2833、CN、video 等 eligibility；当前 payload map 可能涉及链表/查找
    （`switch_rtp.c` 的 `payload_map_t`）。
- **影响**
  - 若按“上一包 seq/ts”递推，乱序/重复/迟到包会算错输出 seq/ts，破坏 oracle；
    若每包遍历 payload map/链表/解析扩展，增加不可控每包分支和 cache miss；
    若有 CSRC/extension 时直接改 12B 头会破坏包结构。
- **修复建议**
  - 首期 eligibility 冻结为：RTP v2、无 CSRC/无 header extension/无 padding（或
    明确仅处理无扩展已知头长）、非 DTLS/SRTP/ICE/RTCP-MUX、固定远端、同 codec、
    PT 映射表预先构建为每腿小数组/直接查表。
  - 输出 seq/ts 使用**每方向固定 delta**（`out_seq = in_seq + delta` mod 2^16、
    `out_ts = in_ts + ts_delta` mod 2^32）在控制面初始化；热路径只做模加与常量
    SSRC/PT 写入，天然正确处理乱序/重复/迟到，无需每包状态分支。
  - 解析器只做最小验证（版本/CC/扩展位/PT/长度），不满足条件走回退或丢弃计数；
    记录每包解析指令/分支成本，避免每包完整 RTP 规范化。
  - 为回绕、乱序、重复、PT 变化、CSRC/扩展包补充 oracle 测试。

### IO-12 [Major] 热路径无锁/无原子/快照/cache line 布局缺少可验证设计

- **证据**
  - `redesign.md` §3.1.4/§3.1.5/§3.2 提出紧凑每腿状态、热路径无锁无每包原子、
    统计控制面快照、RCU/refcount 保护拆腿；但未给出：
    - 跨 lane 队列/回收的同步原语（每包还是每批）；
    - 统计快照如何发布/读取（避免 torn read，且不引入每包原子）；
    - 腿热字段/冷字段/队列头尾的 cache line 对齐（Apple Silicon L1 line 128B，
      x86/Linux 64B）；
    - 控制面 quiesce 与已返回 epoll/kqueue 事件中旧 leg 指针的生命周期；
    - poll event 中的 generation 检查是否会落到每包热路径。
- **影响**
  - 容易隐藏每包 atomic RMW（seq/ts、统计、buffer refcount、队列索引共享 cache
    line 的 false sharing），或在 detach 竞态下访问已释放 leg；快照撕裂会导致
    RTCP/超时误判。
- **修复建议**
  - 明确：同 lane 腿状态由 lane 独占，普通 `uint64_t` 统计非原子递增；跨 lane
    只在批次边界做 acquire/release 发布（每批一次，不是每包）；跨 lane buffer
    归还走批量队列。
  - 统计快照采用控制面定期发布的双缓冲/seqcount（写方仅在发布周期更新序号，
    不在每包更新），或 lane 在 mailbox 处理快照请求时拷贝；会话只读稳定副本。
  - 布局：每腿热字段（peer/output leg 指针或索引、fd、dst、seq/ts delta、PT 表、
    状态/路由版本）压入 1–2 cache line；统计/控制/冷字段单独 cache line；队列
    head/tail 按 128B（arm64）/64B 对齐并隔离；避免把 per-leg stats 与热字段
    放同一行被控制面读造成抖动。
  - quiesce：控制面 route_remove 通过 per-lane mailbox 排队，lane **先处理完当前
    轮已返回事件批**再执行删除并 ack；删除 pollset 注册后才允许 close fd/free
    leg；不要在热路径每包做 generation 查找，若用事件 token 需保证 O(1) 且只在
    事件处理入口做一次；保留 CWE-672 防线；补 churn/UAF 测试。

### IO-13 [Minor] fd->leg O(1) 与 poll set 规模/事件切片细节不足

- **证据**
  - `redesign.md` §3.1.1 设计 fd->leg O(1)：pollset 事件直接携带 leg 指针；
    这是正确方向（Linux `epoll_event.data.ptr`/u64，kqueue `udata`）。
  - 但当前 `SWITCH_RTP_PUMP_POLLSET_SIZE=1024`（`switch_rtp_pump.c:60`），每腿
    RTP+RTCP 两个 fd，K=1 下 1000 腿有约 2000 fd；一轮最多返回 1024 事件，会
    产生多次 iteration（performance.md P20）。设计未给新 pollset maxevents 和
    每 lane fd 上限。
- **影响**
  - 高负载突发时一轮 poll 只处理切片，增加 poll 次数和延迟；如果分配器把过多
    配对腿堆到一个 lane，切片更频繁。RTCP fd 是否都加入 pollset 也影响事件量。
- **修复建议**
  - 按每 lane 预期 fd 数配置 maxevents（例如 256/512/1024 可调，按 fd 预算
    `events >= expected_ready` 或明确切片策略）；在负载均衡中同时约束
    legs/lane 与 fds/lane。
  - 确认 RTCP 独立 fd 的注册/事件处理成本；RTCP 低频且量小，允许合并在同一
    poll 返回批中批量处理，避免额外唤醒。

### IO-14 [Minor] 控制面邮箱/唤醒合并与统计发布周期未量化

- **证据**
  - `redesign.md` §3.2 仅提“控制命令通过 lane 控制邮箱批量处理”，未定义唤醒
    原语、pending 标志、批处理上限和统计快照频率。
  - 当前 `switch_rtp_pump.c:1150-1157`（performance.md P2）每次 TX push 都写
    1 字节 self-pipe；旧设计教训表明每包/每命令唤醒是反模式。
- **影响**
  - 控制面 churn（建腿/拆腿/改路由/查询统计）可能造成每命令 pipe 写/唤醒；
    统计快照频率过高会让 lane 每 10ms 做额外工作，过低会让 RTCP/超时检测失真。
- **修复建议**
  - 控制邮箱用 eventfd（Linux）或带 pending 标志的 pipe/kqueue user event；
    pending 已置位时不再写；一次唤醒批量处理所有 pending 命令，命令队列有界；
    拆腿/迁移 ack 使用 per-lane 完成通知，不抢全局锁。
  - 统计快照发布周期可配置（例如 100ms–1s），lane 仅在需要时唤醒发布；把
    “快照频率 vs 超时/RTCP 精度”写入设计；idle 时 lane 不因快照以外的理由
    周期唤醒。

### IO-15 [Minor] 基准与观测口径需覆盖 syscall/批次数/同 lane 比例，避免旧 bench 结论误导

- **证据**
  - `redesign.md` §6 已要求 production-faithful、真实 libfreeswitch、真实
    socket、sender 不计入 FS；但指标未显式要求 syscall/pkt 分类
    （成功 recv、EAGAIN、send、poll）、同 lane 配对比例、跨 lane 队列深度、
    tap 单独拆分、空闲 wake 率。
  - 旧 bench `bench.c:659-678` 用 `recv()` 循环到 EAGAIN、ring 8 slots、
    consumer 持锁处理整 ring、无 100ms lane timeout（performance.md P15），
    与新设计 direct relay 差异大；`README.md:153` 的 12.8 µs/pkt 仅是模型对照。
- **影响**
  - 若仍用旧 bench 或小规模模型比较，可能高估 batching 收益、漏掉 EAGAIN 和
    poll overhead；验收数字不可复现/不可证伪。
- **修复建议**
  - phase 0 增加 variant C（lane 直接同 codec relay + in-place header rewrite，
    无 session/ring）与 production-faithful legacy ticking/no-tick 同口径；
    Linux/macOS 各自报告。
  - 指标补充：`recv_syscalls/pkt`（含 EAGAIN 分开）、`send_syscalls/pkt`、
    `poll_syscalls/pkt`、events/poll、ctx/pkt（vol/invol）、每 lane CPU、
    同 lane relay 比例、跨 lane 比例/队列峰值、pool 耗尽丢包、RSS/leg 与共享
    pool 内存、p50/p99/p999 延迟、丢包/乱序/重复、tap 单独开销。
  - 使用 strace/perf（Linux）或 DTrace/instruments（macOS）抽样验证 syscall
    构成，避免只凭总 CPU 推断。

---

## 2. 与当前 pump / 旧 poll-recv 路径的成本对照

| 成本项 | 旧 poll/recv notimer 路径 | 当前 pump（lane+ring+session） | 新 lane 快路径（设计） | 能否消除 |
|---|---|---|---|---|
| 每腿独立 session 线程唤醒/调度 | 有（每包会话线程运行） | 有（cond_signal + 会话线程） | 无（仅控制事件唤醒） | **可消除** |
| 每包 ring slot 拷贝/锁/peek-pop | 无 ring，但有帧拷贝 | 有（entry lock、slot 拷贝、cond） | 无（payload 原地） | **可消除** |
| kernel→user 接收拷贝 | 1 次 | 1 次（进 slot） | 1 次（进 pool） | **不可消除**（除非内核/DPDK 等） |
| user→kernel 发送拷贝 | 1 次 | 1 次 | 1 次 | **不可消除** |
| 每包 `sendto/sendmsg` syscall | 1 次 | TX proxy 时额外队列/可能 sendto | 1 次（跨腿不能合并 sendmmsg） | **不可消除**（首期） |
| 每包 `recvmsg` syscall | 1 次（+ poll） | 1 次 + drain EAGAIN | 1 次 + macOS 若 drain 到 EAGAIN 仍多 1 次 | 成功 recv 不可消除；**EAGAIN 可优化掉** |
| poll/kevent/epoll wait 摊销 | 每 session poll(1) | 每 lane 每轮 poll | 每 lane 每轮 poll；去掉全局锁/epoch broadcast | 系统调用不可消除，可减少 polls/pkt（需 coalescing/延迟权衡） |
| 每包 sockaddr 128B 拷贝 | 视 recvfrom 实现 | 有（src memset+copy） | 可设计为无（固定远端不取 src） | **可消除** |
| 每包原子/锁 | 会话锁等 | entry lock、pump_lock、tx_lock、cond | 设计目标无；跨 lane 实现不当会复活 | 需架构约束保证 |
| RTP 头解析/改写 | RTP 解析+桥接处理 | 会话解析 + 桥接 | lane 内最小解析+固定 delta 改写 | 不可完全消除，但可最小化 |
| 每腿固定 ring 内存 | 无（有会话缓冲） | 34–68KB/腿 | 紧凑状态+共享 pool | **可消除** |
| 每包跨线程唤醒 | 会话自身线程，无跨线程 | lane→session 跨线程 | 无（跨 lane 时需批量唤醒，不是每包） | 同 lane **可消除**；跨 lane 必须批量化 |
| 录音/编码 | 会话/应用线程 | legacy 路径 | 设计 §3.4 若在 lane 内同步写会阻塞 lane | 必须移出 lane |

结论：新设计真正能消除的是**会话线程每包唤醒 + ring 交接锁/拷贝 + 每腿大 ring
内存 + 可能的 sockaddr 拷贝**；不能消除的是**内核两次数据拷贝 + 每包 recv/send
系统调用 + 最小 RTP 解析/改写 + poll 系统调用摊销**。因此 10x 是否有物理基础，
取决于基线是否包含大量 session/桥接工作，以及目标平台是否有有效 syscall 批处理
（Linux）还是只能 kqueue + 单包 syscall（macOS）。

---

## 3. 首期必须修改项（Must-fix before phase 1）

1. **重写 §6 验收判据**：platform-specific（Linux/macOS 分列）、pps/负载分档；
   区分“相对 legacy-ticking 10x”“相对 legacy-no-tick 的实际可达目标”；先完成
   phase 0 production-faithful baseline 与 direct-relay 微基准，再冻结阈值；
   明确 10x 为 stretch goal，不把物理不可达的门禁写死。
2. **修正 RX/TX 批量策略**：50pps 档不要默认每 fd `recvmmsg(16–32)`；macOS 默认
   level-triggered 单包 `recvmsg/recvfrom`，避免每包 drain EAGAIN；Linux 仅在
   确认队列深度/高 pps 时启用 `recvmmsg`，常驻复用 `mmsghdr/iovec`；明确
   `sendmmsg` 只能同 fd/同目的地，不作为跨腿批量 TX 卖点。
3. **冻结跨 lane 模型**：明确队列拓扑（每有序 pair SPSC 或每目标 MPSC 批量）、
   buffer 所有权/批量归还、输出腿状态只由目标 lane 修改、跨 lane 每批一次
   唤醒/同步；禁止用源 lane 预改目标腿 seq/ts/SSRC。
4. **冻结 lane 分配与配对/迁移**：默认 K=1 或低 K，设置每 lane 腿数/fd/pps
   预算；桥接配对优先但有容量上限；禁止活跃媒体期迁移，迁移必须 quiesce+ack；
   报告同 lane 比例与跨 lane 惩罚。
5. **写清发送语义**：per-leg 输出 fd/dst 缓存、non-blocking 与 EAGAIN/ENOBUFS
   丢弃计数、socket 错误处理、connected UDP 优化范围与回退；不得阻塞 lane，
   不得静默计成功。
6. **补齐控制面/事件/统计语义**：热路径无锁无每包原子；快照用双缓冲/seqcount
   周期性发布；普通媒体包不唤醒会话；DTMF/RTCP 合并通知；RTCP 统计来自 lane
   快照并定义精度；quiesce/删除事件顺序与 generation/refcount 方案明确。
7. **录音 tap 改为异步 sink 线程**：lane 仅 copy+batch 入有界队列；批量 writev/
   编码在独立线程；反压丢 tap 计数，不阻塞 lane；单独验收目标。
8. **删除每包 sockaddr 拷贝与冗余 metadata**：固定远端腿接收不取源地址；紧凑
   slot/腿热状态；cache line 对齐/隔离；pool 复用/尺寸分级。

---

## 4. 建议验收阈值（首期，需 phase 0 实测校准；Owner 可最终决定）

主场景：1000 路双向 G.711 同 codec relay，50pps/方向，4s load + 10s idle，
≥5 次重复，sender CPU 不计入 FS；Linux 必须在空闲/受控负载主机另测，不得复用
macOS 数字。

**Linux（目标平台优先）**
- `cpu_us/pkt <= 2.5`（首期 gate；stretch `<= 1.5`）且相对 legacy-ticking
  `>= 8x`（stretch 10x）、相对 legacy-no-tick `>= 4x`（stretch 10x 需 phase 0
  证明可达后另行收紧）。
- syscall 分布：成功 recv ≈1/pkt、成功 send ≈1/pkt、EAGAIN `<= 0.1/pkt`、
  poll `<= 0.1/pkt`（或按事件批量目标 `events/poll >= 8`）；若实现后无法达到
  需说明原因。
- 每包锁/原子操作 = 0（代码审查+perf 验证）；ctx/pkt（invol）`<= 0.3`
  （对比当前 K1 ~1.1）。
- 1000 路 RSS/腿（不含共享 pool）`<= 8KB`，总工作集显著低于旧 ring；
  idle CPU 不高于 legacy-no-tick，lane idle wake `<= 10Hz/lane`（最好 ≤1Hz）。
- 高 pps 档（10ms ptime 或 500pps/腿 突发）：`cpu_us/pkt <= 1.5`，批处理
  档 syscall/pkt 显著低于 2（证明 `recvmmsg/sendmmsg` 仅在有效队列深度下
  启用并有收益）。
- 正确性/延迟：丢包/乱序/重复不高于基线；新增 p99 延迟 `<= 1–2ms`（不含
  显式 coalescing 配置）；churn 无泄漏/UAF/死锁；同 lane 比例 `>= 90%`
  （或明确跨 lane 比例上限并单独报告其开销）。

**macOS（Apple Silicon，无 pinned affinity/无 recvmmsg）**
- `cpu_us/pkt <= 4.5–5.0`（首期 gate；这是基于 kqueue+poll+双 syscall 下界
  的合理目标，而非按 12.8/10=1.28 硬套），相对 legacy-ticking `>= 5x`，
  相对 legacy-no-tick `>= 2.5x`；stretch 目标由 phase 0 variant C 实测后
  再定。
- 明确报告 `polls/pkt`、`events/poll`、`recv/send/EAGAIN syscall per pkt`
  与 P-core/E-core 放置影响；不得宣称 macOS 达到 Linux 批量档同等上限。
- idle CPU、延迟、正确性、同 lane 比例要求同上；macOS 不启用任何伪 affinity
  （`THREAD_AFFINITY_POLICY` 返回 46，见 affinity.md）。

**relay+record**
- 单独表格：报告相对 relay 的额外 `cpu_us/pkt`、额外 p99 延迟、tap 丢包/
  队列峰值、磁盘写入速率；要求 lane 线程无阻塞系统调用，额外延迟
  `<= 1–2ms`（取决于批大小），不得用无录音数字代替。

---

## 5. 最终 Verdict

**ACCEPT WITH CHANGES**

- 架构方向（lane 独占状态、同 lane 零拷贝 relay、原地头改写、无会话每包唤醒、
  lane 级 packet pool、legacy fallback）值得推进；
- 但当前文档的 **10x 双基线硬判据未区分 macOS/Linux 且与 syscall/poll 物理
  下界冲突**，RX/TX 批量策略把 `recvmmsg/sendmmsg` 预期写得过于乐观，跨 lane
  队列拓扑/所有权/配对迁移/发送语义/控制面快照/录制 tap 存在缺口；
- 按 §3 的 8 项 must-fix 修改并完成 phase 0 实测后再进入实现阶段，否则容易
  在 macOS 上无法通过验收、或在跨 lane/录音场景引入新的每包锁、唤醒或阻塞。

---

## 第二轮复核（v2）

复核对象：`docs/review/media-dataplane/redesign.md` v2（2026-12-15，基线 `831329c032`）。
复核方式：只读核对 v2 对第一轮 IO-1..IO-15 的处置，并检查 v2 新引入的内部矛盾；
未修改设计文档或源码。

### 1. 第一轮 finding 逐条状态

| ID | 状态 | v2 对应章节与说明 |
|---|---|---|
| IO-1 | **部分关闭** | §9.3 增加“平台校准门禁”：Phase 0 在 macOS/Linux 分别测真实 legacy 与最小 syscall 下界，冲突时编码前提交 Owner 决策阈值；解决了“先写死不可达门禁”的问题。仍保留“10x 双基线”作为主目标文本，最终平台阈值须由 Phase 0 证据锁定；§9.3 条件流程成立，但建议明确写为阶段 1 出口门禁。 |
| IO-2 | **已关闭** | §3.2.2/§6/§7 默认 `batch=1`、50pps/腿不用 16–32 槽 `recvmmsg`；仅 Linux 检测 burst/高 pps 或 batch>1 时启用；§3.2.5/§6 明确不做跨 fd `sendmmsg`，同 fd 批量需 Phase 0/1 实测后另评审。 |
| IO-3 | **已关闭** | §3.2.2/§6 声明 level-triggered 每 fd 每 poll 读 1 包，不循环到 EAGAIN，避免 macOS 每包额外失败 syscall；§9.2 要求分别报告成功 recv/EAGAIN syscall。措辞“读到 EAGAIN 后不再额外发第二次失败系统调用”仍略有歧义，应以 §6 的“每 fd 每 poll 读 1 包”为准，不把探测 EAGAIN 作为常规路径。 |
| IO-4 | **已关闭（首期范围）** | §3.1 首期只支持同 lane bridge pair；无法同 lane 整对 leg 走 legacy；首期不实现跨 lane 队列，不做活跃 leg 迁移；阶段 2 跨 lane 需另行评审每目标队列 MPMC/每连接队列与内存序。消除了 SPSC 多生产者矛盾。 |
| IO-5 | **已关闭** | §3.1 默认 K=1、按活跃 leg/pps 与最大 leg 预算分配、不用 `fd % K`；配对失败整对 legacy、无活跃期迁移；§3.3 pair 原子切换与 quiesce/ack 生命周期。建议验收额外报告 FAST_RELAY eligibility/fallback 比例（仅报告同 lane 比例不够）。 |
| IO-6 | **部分关闭** | §3.2 热路径零锁/无每包原子、§6 限制每 fd 每轮包数、默认 batch=1；但 v2 删除了 v1 对“每轮 poll 不再取全局 `is_running`/`tx_lock`/epoch 锁并 `cond_broadcast`”的明确条目，且仍未定义 pollset/event 批量大小（见 N-6）。poll 本身固定成本留给 §9.3 平台校准是正确的，但需补回“每轮 poll 无全局同步/epoch 广播”约束。 |
| IO-7 | **部分关闭** | §3.2.5 已明确非阻塞 `sendto`、EINTR/EAGAIN/ENOBUFS 不重试不阻塞、不消耗 seq、不发成功统计、限速日志/错误、计 drop；§5.1 成功 sendto 才推进 seq。仍未明确发送 fd 选择（`sock_output` vs `sock_input`、地址族不一致/RTCP 输出 fd）与 connected UDP 首期是否启用（见 N-7）。 |
| IO-8 | **部分关闭** | §2.1/§5.2 首期强制排除 DTMF/CN；§3.3 控制等待/事件驱动 bridge；§5.3 规定 SR/RR 统计来自 lane 成功发送快照、RR 难等价可排除、事件队列有界 FIFO/generation/不静默丢；§5.4 控制事件队列。但引入 RTCP 出向 socket 所有权矛盾（见 N-2）及会话定时器周期唤醒问题（见 N-3）。 |
| IO-9 | **已关闭（首期）** | §2.1/§8 首期强制排除所有 bugs/录音/媒体 tap；bug/录音启动同步 quiesce 先降级；阶段 3 改为独立 sink 线程 + 有界 batch 队列，明确禁止 lane 内写文件/编码并冻结等价契约。阶段 3“relay+record 同等目标”仍缺数据，见 N-9。 |
| IO-10 | **已关闭** | §6 明确源地址按实际 family 大小写入小结构，避免固定 128B 拷贝；§3.2.3 注册时锁定 peer、源漂移/ICE/AUTOADJ 走 legacy。实现时按 v4 用 `sockaddr_in`/v6 用 `sockaddr_in6` 的 family-specific 缓冲并只比较 addr+port，避免为兼容双栈保留 128B storage 清零。 |
| IO-11 | **部分关闭** | §2.1/§3.2.3/§5.1 已冻结首期 eligibility（无 CC/X/P/CSRC/扩展/转码、PCMU/PCMA、相同 PT/ptime）、逐包最小校验、非法包丢弃、SSRC/PT/marker 参考模型、timestamp 固定偏移/回绕、映射表实现前冻结。但 seq 语义存在内部矛盾（见 N-5）。 |
| IO-12 | **部分关闭** | §3.2 单写者/零每包锁原子、§3.3 quiesce 有界超时/不回等锁、§4 唯一所有者状态机/lane 独占对象/值拷贝事件/不传 session 指针、§5.3 seqlock 双缓冲快照、§6 cache 友好布局。仍缺少事件 token/generation 的具体表示（见 N-1）与锁自由队列/快照的完整内存序协议（见 N-4）。 |
| IO-13 | **部分关闭** | §3.1/§6 增加每 lane 最大 leg 数/包池/队列上限、过载降级、每 fd 每轮包数上限；但仍未给 `epoll_wait`/`kevent` maxevents、每 lane fd 预算（含 RTCP fd）与事件缓冲大小（见 N-6）。 |
| IO-14 | **部分关闭** | §5.4 明确有界 MPSC 控制邮箱、generation/sequence、ack/取消/超时/错误码、邮箱满失败降级、每 session 有界事件队列、eventfd/pipe 合并唤醒（非每包）；§5.4/§4 禁止 lane 阻塞 session/回调 session 锁。仍缺内存序/丢失唤醒/ABA 细节（见 N-4）及快照发布周期与超时精度的量化（N-3/N-4）。 |
| IO-15 | **已关闭** | §9 要求 production-faithful、链接真实 libfreeswitch、真实 session/bridge/switch_rtp/UDP socket、路径证明、sender 独立进程不计 CPU、动态端口、JSON/CSV/退出码、三基线隔离、syscall/ctx/RSS/p99/同 lane 比例采集、Phase 0 先测后定阈值；旧 12.8/19–20 µs 明确仅诊断。 |

**第一轮结论**：15 条中 8 条已关闭（IO-2/3/4/5/9/10/15，以及 IO-1 的流程性风险通过平台校准门禁大幅收敛），
其余为部分关闭；首期范围收敛（同 lane-only、batch=1、eligibility 强制排除 DTMF/CN/录音/RTCP
能力）方向正确。v2 另外引入 5 个需要在阶段 1 编码前修正的新矛盾/缺口。

### 2. v2 新发现

#### N-1 [Major] pollset 事件无法直接携带 `(leg*, generation)`，且 generation 校验存在 UAF 语义问题

- **证据**
  - v2 §3.2.1：“pollset 事件携带 `(media_leg_t *leg, uint64_t generation)`；lane
    本地 `fd -> leg` 表，O(1) 查找，校验 generation；不匹配/旧 fd 事件直接丢弃计数。”
  - Linux `epoll_event.data` 总共只有 64 bit（union u64/ptr/fd）；macOS kqueue
    `kevent.udata` 是单个 `void *`，二者都无法同时直接装下 64-bit 指针 + 64-bit
    generation；若 event 只放 leg 指针，则校验前必须先解引用 `leg->generation`，
    在 leg 已释放/复用后正是 UAF/ABA 窗口。§4 又同时要求 fd 关闭前 generation 失效、
    在途事件校验 generation。
- **影响**
  - 按字面实现无法在 64-bit event 字段同时存指针和 generation；如果先解引用 leg
    再校验，quiesce/close 与已返回 poll 事件竞态会访问已释放内存；如果 event 放
    fd 再查表，则需确认丢事件/旧 fd 复用语义。与“热路径零每包锁/原子”和 CWE-672
    防线都相关。
- **修复建议**
  - 明确只保留一种分发机制：例如 Linux 在 `epoll_event.data.u64` 中打包
    `(slot_index:32, generation:32)`（或稳定 token 表索引），kqueue `udata` 指向
    **lane 独占且生命周期覆盖到本轮 poll 事件批处理完的稳定 token**（token 内含
    lock-free/单写者读取的 leg 索引与 generation，或 lane 本地数组索引）；
    **先校验 generation/token 再访问 leg**，不要解引用可能已释放的 leg 来拿 gen。
  - 明确 generation 宽度、回绕策略（避免 ABA）、token/leg 对象释放时点（必须在本轮
    poll 返回批次处理完 + 控制面 ack 后）；`fd -> leg` 表只在“event 只带 fd/索引”
    方案中保留，不要与直接指针方案重复语义。
  - 清理路径保持 §4 顺序：移除 pollset 注册 → 排空/处理当前 batch → 发布“无引用”
    ack → 才允许 session close fd/释放 handle。

#### N-2 [Major] RTCP 出向 socket 所有权与会话发送存在直接矛盾

- **证据**
  - v2 §4 ownership 表：`FAST_RELAY` 期间 “lane-owned: `sock_input/sock_output` 的
    读写、seq/ts/ssrc …”；session-owned：“RTCP 定时与生成、超时判断、事件/CDR”。
  - v2 §5.3：“RTCP 接收由 lane 转发到会话控制事件队列；SR/RR 生成仍由会话线程在固定
    定时器上执行”；§5.4 又提到 `tx_ctl` 低频控制发送。
  - 若 SR/RR 发送复用 `rtp_session` 的 `rtcp_sock_output` 且它与 lane 管理的
    `sock_output` 是同一 socket/同属 lane-owned 字段，session 直接 `sendto` 会与
    lane 并发写同一 socket 所有权对象，违背单写者；若 RTCP 走独立 socket，需明确
    该 socket 不纳入 lane-owned `sock_output` 集合且 RTCP 接收 fd 如何进入 pollset。
  - §5.3 事件队列“溢出策略显式（丢弃计数+控制错误/降级 legacy，绝不静默丢
    SR/RR/BYE）”：有界队列溢出时若已经丢弃 SR/RR/BYE，仅“计数+降级”并不能
    “绝不丢”；需要在溢出前高水位触发降级或为 RTCP 预留容量。
- **影响**
  - RTCP 是会话线程与 lane 都可能触碰 socket/统计边界的路径；所有权不清会导致数据
    竞争、错误的源端口/地址族或 RTCP 丢失；RTCP 事件队列溢出语义自相矛盾。
- **修复建议**
  - 明确 RTCP 出向二选一：(a) 会话生成 SR/RR 后通过 lane `tx_ctl` 控制命令由 lane
    统一 `sendto`（保持 socket 单写者）；或 (b) 明确 RTCP 使用独立
    `rtcp_sock_output`（不属于 lane-owned `sock_output`，session 独占），lane 只负责
    RTCP 输入 fd 的 poll/转发。二者在 §4 ownership 表逐字段写清。
  - RTCP 事件队列按最大 RTCP 报文大小预留容量/拷贝值；定义高水位预警（如 75%）在
    溢出前强制 quiesce 降级 legacy，而不是溢出后才降级；report BYE/SR/RR 丢弃为
    协议级错误。
  - 与 IO-12 相同，RTCP 统计快照必须覆盖 lane 已成功发送的 RTP 计数/字节/时序，
    并明确快照延迟对 SR 精度影响；RR 难等价时按 §5.3 排除出快路径即可。

#### N-3 [Major] 会话线程“固定周期 20ms/100ms 定时器”会重新引入每会话周期性唤醒，抵消快路径收益

- **证据**
  - v2 §5.3：“会话定时器按固定周期（如 20ms/100ms，按 legacy 语义）检查超时、
    `max_missed_packets`、hold timeout……”。
  - §3.3 已把 bridge 等待改为“控制事件/定时器/会话消息/挂起/结束”统一 wait；但若
    仍对每个会话（1000 calls = 2000 个 session/leg）按 20ms 周期唤醒检查，仅此一项
    就是 `2000 × 50 = 100,000 wakeups/s`（100ms 也有 20,000/s），远高于 media lane
    自身按包触发的唤醒，且每个会话线程被唤醒后还要抢锁/读快照/查状态。
  - 第一轮 affinity.md/性能报告表明每秒每会话唤醒是 ticking 基线的主要成本；快路径
    目标正是消除媒体每包会话唤醒。
- **影响**
  - 即使媒体 relay 本身无锁零拷贝，session 周期 tick 会吃掉大量 CPU 和调度开销，
    使 `cpu_us_per_pkt` / idle CPU 无法接近 10x 目标；在 2000 session 规模下尤其明显。
- **修复建议**
  - `FAST_RELAY` 会话禁止 per-session 20ms/100ms 周期 tick；改为事件驱动 + 最近
    deadline 的单次定时等待，或统一共享定时器轮/调度线程（timer wheel/时间堆）批量
    到期扫描，只在真正需要检查的 deadline（如 `media_timeout`、`max_missed_packets`
    超时、RTCP 间隔）唤醒对应会话。
  - 超时检测由 lane 在快照中维护 `last_activity`/计数器，session 读取快照只在
    deadline/控制事件时发生；定义快照最大陈旧度与 timeout 精度，确保与 legacy
    oracle 语义等价而不是机械照搬 20ms 周期唤醒。
  - 在 §9 指标中显式报告 `session wakeups/s`、`session CPU/pkt` 与 idle wake 率，
    作为 10x 判据的一部分；RTCP 生成定时也使用共享调度而非每 leg 独立粗定时器。

#### N-4 [Major] 锁自由控制邮箱、事件队列、seqlock 快照与唤醒的内存序协议未定义

- **证据**
  - v2 §5.4：session→lane 有界 MPSC 邮箱（每 lane 单消费者）、命令带
    generation/sequence、ack/取消/超时/错误码；lane→session 有界事件队列、事件值
    拷贝、eventfd/pipe 合并唤醒。
  - v2 §5.3：统计快照使用 seqlock/双缓冲（lane 写、session 读，无撕裂）；
    §3.2 热路径零锁零每包原子；§4 所有跨线程读写走“§6 快照或控制命令”。
  - 文档未给出：MPSC 入队的原子操作/ABA/队列满判定、SPSC 事件队列 acquire/release
    发布顺序、seqlock 写方 sequence 更新屏障与读方重试协议、eventfd/pipe pending
    标志与 poll 唤醒之间的顺序、quiesce stop/drain/ack 的跨线程通知顺序、pool
    buffer 所有权的发布规则；也未量化快照发布周期（每轮/每 20ms/按控制请求）与
    最大陈旧度。§4 引用的“§6 快照”实际快照定义在 §5.3/§5.4，交叉引用错误。
- **影响**
  - 在弱内存序（arm64/x86）上可能出现丢失唤醒（session 睡死）、事件重复/漏读、
    seqlock 读到撕裂快照、generation/sequence 开销失控或 MPSC ABA；TSAN 可能报
    data race；若 lane 每包/每轮发布快照，还会引入隐藏每轮原子/内存屏障成本。
- **修复建议**
  - 写出一页“并发与内存序契约”：明确 MPSC 邮箱算法（如 Vyukov bounded MPSC 的
    生产者在队列满/发布时的 release、lane 消费的 acquire；或每 session 独立 SPSC
    队列由 lane 轮询），事件队列 SPSC release/acquire，eventfd/pipe 仅在 pending
    状态从 0→1 时写且配 release/acquire（或依赖 syscall full barrier 并说明）。
  - seqlock 快照：lane 仅在**周期性快照点或控制面请求时**发布（不在每包更新
    sequence）；写方 `seq++`、release 屏障、写数据、release 发布，读方 acquire、
    读、重读 seq 校验；双缓冲则明确切换指针的原子发布与旧 buffer 回收；定义
    `last_activity`/统计快照最大陈旧度与超时判定误差。
  - 明确“零每包原子”边界：控制邮箱/事件队列/快照发布在每批/每控制事件边界允许
    一次原子/RMW；媒体每包路径不触碰任何跨核原子。quiesce 采用 per-lane 完成
    event/通知，session/lane 不互等持有锁；补充 TSAN/弱内存序压力测试。

#### N-5 [Major] “输出独立单调 seq 计数器”与“输入丢失是否产生输出间隙由 oracle 判定”自相矛盾

- **证据**
  - v2 §5.1：“seq：输出独立单调计数器，仅在实际成功 `sendto` 的 RTP 上推进；
    发送失败/丢弃不消耗 seq（与 legacy 发送失败回滚一致）；输入丢失是否产生输出
    间隙按 legacy proxy_media oracle 判定并测试”。
  - 若输出 seq 是“每成功发送一包 +1”的独立单调计数器，输入包丢失时没有收到/发送
    该包，下一成功发送包 seq 自然连续，**不可能产生输出间隙**；该算法已预先决定
    “无间隙”，不存在再由 oracle 判定“是否有间隙”的自由度。若 oracle 要求保留输入
    gap，则该计数器无法满足。
  - 同时 §3.2.4 写“按每方向 `rtp_map` 写输出 SSRC、seq、timestamp、PT/marker”，
    §5.1 又写“timestamp 按参考模型保持/固定偏移映射”，但未给出有乱序/重复/迟到
    输入时 seq/ts 的完整公式；独立计数器按到达顺序递增会改变乱序/重复包的输出
    相对顺序与 seq 语义。
- **影响**
  - 实现与 oracle 必有一方返工；可能破坏 proxy_media 逐包语义（输入丢包/乱序/
    重复/迟到、marker 边界、DTMF 阶段 2 连续 seq）；此外每包跨包状态递增 seq 在
    发送失败分支需回滚/谨慎处理，增加分支与测试复杂度。
- **修复建议**
  - 在阶段 1 前冻结精确映射公式并写入表：
    - 方案 A（推荐，固定偏移）：`out_seq = (in_seq + seq_delta) mod 2^16`、
      `out_ts = (in_ts + ts_delta) mod 2^32`，每方向 delta 在控制面初始化；天然
      保留输入 gap/乱序/重复，无每包状态分支；发送失败仅影响发送计数不改变映射，
      oracle 对输入序列的期望可直接计算。
    - 方案 B（输出独立计数器）：明确改为“输出按到达成功发送顺序连续、不保留输入
      gap”，并验证 legacy proxy_media oracle 确为此语义后再采用；同时定义重复/乱序
      包丢弃/转发策略与 marker 规则。
  - 不能同时声称“独立单调计数器”和“由 oracle 决定输入丢失是否产生间隙”；删除
    二者之一并补充回绕/失败/乱序/重复测试。

#### N-6 [Minor] pollset maxevents、每 lane fd 预算（含 RTCP）与事件缓冲仍未定义

- **证据**
  - v2 §3.1/§6 增加了 `rtp-dataplane-max-legs-per-lane`、包池/队列上限与每 fd 每轮
    包数上限，但未说明 epoll_wait/kevent 的 maxevents 数组大小、每 lane 的 fd 预算
    是否包含 RTP+RTCP socket，以及事件数组容量/切片策略。
  - §9.2 主验收为 **1000 calls = 2000 legs**（比旧 bench 1000 legs 翻倍）；若每腿
    还有独立 RTCP fd，单 lane 可能注册约 4000 fd。level-triggered 下 maxevents 过小
    会多次 poll 切片，过大则每轮初始化/扫描成本与 cache 压力上升。
- **影响**
  - K=1 默认配置下可能出现 poll 切片放大、控制/normal 事件竞争或事件数组内存配置
    失配；RTCP 事件量会额外占用 poll 返回槽。
- **修复建议**
  - 明确定义 `maxevents` 配置/推导公式（与每 lane leg/fd 预算和典型 ready 数挂钩），
    RTCP fd 单独计入 fd 预算或给出合并/轮询策略；在 §9.2 指标中报告
    `events/poll`、poll 切片次数与 RTCP fd 数量，并对 1000 calls(2000 legs) 做容量
    验证；过载时按 §3.1 降级到 legacy 而不是静默超过预算。

#### N-7 [Minor] 发送输出 fd 选择与 connected UDP 语义仍停留在“需明确”而非规则

- **证据**
  - v2 §3.2.5 仅写“非阻塞 `sendto`……直接发到对端 leg 的 out fd”；§4 把
    `sock_input/sock_output` 都列为 lane-owned；§6 写“connected/非 connected 语义
    明确”，但未定义 `sock_output` 与 `sock_input` 不一致（地址族不同/RTP 与 RTCP
    输出独立）时选择哪个 fd、是否缓存目的 sockaddr、首期是否使用 connected UDP
    socket、以及 connected 后源地址过滤对 symmetric RTP 的影响。
- **影响**
  - 实现时可能误用 input fd 导致源端口/地址族错误（旧 P5 教训），或引入非计划内
    connected socket 过滤而破坏对称 RTP；每包重建 sockaddr 也会引入隐藏成本。
- **修复建议**
  - 在 §3.2.5/§4 明确：eligible 腿在 route_add 控制命令中锁定并缓存 out fd +
    family-specific 目的 sockaddr，热路径直接复用；首期明确不启用 connected UDP
    （或列为可选优化并要求固定远端+非 symmetric RTP eligibility 与 re-INVITE
    回退），各平台一致；地址族不一致/端口替换在首期 eligibility 直接排除或回退
    legacy（§2.1 已提源端口替换，需写入 fd 规则）。

#### N-8 [Minor] “检测到 burst 时启用 recvmmsg”缺少触发/迟滞定义

- **证据**
  - v2 §3.2.2：“Linux 可在满足条件（测到 burst/高 pps 或
    `rtp-dataplane-batch>1`）时用 `recvmmsg` 批量；50pps/腿默认 `batch=1`”。
  - 未定义如何在 batch=1 时判断某 fd 出现 burst、触发阈值/迟滞、避免 lane 整体
    高 pps 时对每个 fd 都启用 16–32 槽 recvmmsg、以及超时/单包场景是否退回 batch=1。
- **影响**
  - 可能退化为所有 fd 固定高 vlen 的 setup 开销，或 burst 后长期保持低效模式；
    与 IO-2 的实测收益背道而驰。
- **修复建议**
  - 定义 per-fd 或 per-lane 的 burst 判定（例如上一轮该 fd/整轮包数/返回批大小、
    带迟滞阈值和衰减到期），或仅由显式配置 `batch>1` 开启；保留常驻复用
    mmsghdr/iovec，并记录实际每批返回包数；macOS 永远不走该分支。

#### N-9 [Minor] 阶段 3 relay+record 的“同等 10x 目标”与 §9.3 主 10x 门禁的剩余风险

- **证据**
  - v2 §9.3 仍写“`relay+record` 阶段 3 单独设同等目标”，但 Phase 0 只校准无录音
    relay 基线，录音引入每包 tap 拷贝、队列和磁盘/编码，额外成本尚未测量；阶段 3
    前无法证明同等 10x 可达。
  - §9.3 主目标仍写相对 ticking 与 no-tick 均 ≥10x，后接平台校准门禁由 Owner
    决策；需确保阶段 0 报告确实成为阶段 1 的强制出口条件，并记录 Owner 对每平台
    /负载的阈值决定（尤其是 macOS 50pps/腿）。
- **修复建议**
  - relay+record 目标改为“阶段 3 实测后单独与 Owner 冻结”；首期验收只覆盖无录音
    relay。阶段 0 报告固定包含平台下界、可达目标与 Owner 决策记录；避免实现阶段
    在未决阈值上返工。

### 3. 第二轮复核结论与更新 verdict

**更新 verdict：ACCEPT WITH CHANGES（范围收敛，有条件通过阶段 0 → 阶段 1）**

- v2 已关闭首轮多数实质问题：同 lane-only 消除了跨 lane SPSC/MPSC 矛盾；默认
  batch=1/条件 recvmmsg 消除了 16–32 槽 setup 反模式；macOS level-triggered 单包
  读取消除了每包 EAGAIN；DTMF/CN/录音/RTCP-MUX 等首期强制排除使范围可控；发送失败
  语义、控制邮箱/事件队列/所有权状态机、production-faithful benchmark 与平台校准
  门禁显著改善。
- 但 v2 仍存在 **5 个阶段 1 前需修正的设计矛盾/缺口（N-1..N-5）**：
  1. pollset 事件无法在 64-bit/void* 中直接携带 `(leg*, generation)`，且 generation
     校验前解引用存在 UAF 风险（N-1）；
  2. RTCP 出向 socket 所有权与 session 生成/发送规则冲突，溢出降级语义矛盾（N-2）；
  3. session 固定周期 20ms/100ms 定时器会重新引入每会话周期性唤醒（N-3）；
  4. 锁自由邮箱/事件队列/seqlock 快照/唤醒缺少内存序与原子协议定义（N-4）；
  5. 独立单调 seq 计数器与“输入丢失间隙由 oracle 判定”自相矛盾（N-5）。
- N-6..N-9 为次要/阶段门禁项，应在实现前或阶段 0 报告中补齐。

**阶段 1 前必须修改项（v2 增补）**：
1. 统一 poll 事件分发 token/generation 表示与生命周期，禁止先用裸 leg 指针取 gen；
2. 写死 RTCP 出向单写者路径（lane `tx_ctl` 或独立 session-owned RTCP socket）及
   事件队列高水位预降级；
3. 去掉 FAST_RELAY 每会话 20ms/100ms 周期 tick，改共享定时器/最近 deadline 事件驱动；
4. 补充并发内存序契约（MPSC 邮箱、SPSC 事件队列、seqlock 快照、eventfd/pipe pending、
   quiesce ack、pool 所有权），修正 §4 的 §6 交叉引用；
5. 冻结 seq/ts 映射公式（固定 delta 或明确无间隙计数器），删除与 oracle 的语义冲突；
6. 补齐 poll maxevents/fd 预算（N-6）、发送 out fd/connected 规则（N-7）、burst 触发
   定义（N-8）、阶段 3 目标校准（N-9）。

上述 1–5 改清后可进入阶段 1；阶段 0 的 production-faithful 基线、平台下界与 Owner
阈值决策仍为阶段 1 的强制出口门禁。

---

## 第三轮聚焦复审（v3）

复核对象：`redesign-v3.md`、`stage0-report.md`、`stage0-data/` 与
`tools/media-plane-bench/`（只读；未运行新基准、未修改源码）。范围聚焦 I/O 性能与
Stage0 数据/下界/10x 校准自洽性；基准方法论细节另见
`review-benchmark-robustness.md` 第三轮章节。

### 1. IO-1..IO-15 与 N-1..N-9 收敛状态

| ID | 状态 | 第三轮判断 |
|---|---|---|
| IO-1 | **部分关闭** | v3 §7 + stage0-report §4 已用真实基线校准：macOS 以 normal ticking 为主验收（10x ≈7.48 µs/rx-pkt @500 calls），notimer/proxy（5.75/5.53 µs）低于实测 recv+sendto 6.45 µs 下界而明确标注本机 1000 legs 不可达，Linux 待同 harness 重测；不再静默套 10x 到所有基线。残余：ticking 10x 的“理论上界 11.6x”建立在有缺陷的 single-socket blast floor 上，未含 poll/event loop/多 socket/头改写成本（I-1）；500-call 单次噪声大（I-2）；主验收从 v2 的 1000 calls/2000 legs 降为 500 calls/1000 legs 未标 Owner 决策（I-3）；阈值待 Owner 确认。 |
| IO-2 | **已关闭（继承 v2）** | v3 未重述 batch=1/条件 recvmmsg，但 v3 头部声明“v2 冲突处以本文件为准”，且未与 v2 §3.2.2/§6 的 batch=1、Linux 条件 recvmmsg、不做跨 fd sendmmsg 冲突；应继续作为契约有效。注意 v3 若意图替代 v2，需把该条显式带入，见 I-6。 |
| IO-3 | **已关闭（继承 v2）** | v3 未改变 v2 的 macOS level-triggered 单包读取/不每包 EAGAIN 语义；Stage0 基线数据未涉及新 lane 实现。v3 §5 明确 `recvfrom` 语义和 `MSG_DONTWAIT`；保留 v2 §6 约束即可。 |
| IO-4 | **已关闭** | v3 §1/§5 首期仅同 lane pair、A/主 leg 协调器唯一发起 pair 事务；无跨 lane 队列/迁移；RTCP 经 `tx_ctl` 委托 lane；跨 lane 阶段 2 另评审。 |
| IO-5 | **已关闭（需保留 v2 配置细节）** | v3 §5 同 lane pair、pair 失败整体回滚、无 half-relay；v2 的默认 K=1/最大 leg 预算/按负载分 lane 规则仍适用但 v3 未重述；建议在 v3 或附录显式引用 v2 §3.1/§7。 |
| IO-6 | **部分关闭** | v3 增加 deadline/无每会话 tick、事件队列、seqlock 快照；但仍未定义 epoll/kqueue maxevents、每 lane fd 预算（含独立 RTCP fd）与事件数组容量（N-6 未关闭）。v3 也未重述“每轮 poll 无全局锁/epoch `cond_broadcast`”约束；Stage0 floor 未测事件循环 poll 成本。 |
| IO-7 | **已关闭** | v3 §1/§2/§5 冻结首期仅 `sock_input == sock_output` 同族别名 fd、`sendto(MSG_DONTWAIT)`、EAGAIN/ENOBUFS/EINTR 丢弃/计数/限速、不重试不阻塞、seq 按 legacy 预递增不回滚、不虚增 tx_packets/octet_count；混合地址族/独立输出 fd 走 legacy；不再有旧 P5 的发送 fd 歧义。connected UDP 首期未采用，范围清楚。 |
| IO-8 | **已关闭** | v3 §1/§4 冻结 RTCP 出向由 session 生成经可靠关键 `tx_ctl` 交给 lane 发送（单写者解决 N-2），lane poll RTCP fd 并通过高优先级有界队列值拷贝上报；队列溢出计数并触发 pair 降级；DTMF/CN 首期强制排除；`last_activity`/超时/deadline scheduler 对齐 legacy；无每会话固定 tick。 |
| IO-9 | **已关闭** | v3 §3/§8 首期 eligibility 排除所有 bugs/录音/tap，录音阶段 3 独立异步 sink 线程；不在 lane 写文件/编码。 |
| IO-10 | **已关闭** | v3 §2 明确逐包校验源地址与锁定 peer；v2 §6 的按实际 family 小结构（非固定 128B storage）仍应作为实现约束。注意逐包源校验意味着不能完全省略源地址捕获；v3 选择安全优先、成本为按 family 大小填充/比较，合理，但实现须避免 128B `sockaddr_storage` 清零和完整拷贝。 |
| IO-11 | **已关闭** | v3 §2 冻结头改写表：PT/timestamp/marker 原样保留；输出 SSRC 固定；seq 每方向独立 16-bit 计数器、发送前递增、sendto 失败不回滚、丢弃不额外造 gap；payload 固定帧长；CC/X/P 非零丢弃计数（与 legacy 畸形透传的安全差异明确冻结并用 negative 用例单列）；修复 N-5 的自相矛盾；oracle 以真实 proxy legacy 逐包对照，映射表阶段 1 前冻结。 |
| IO-12 | **部分关闭** | v3 §5 已解决 N-1：epoll/kqueue udata 只存 32-bit slot index/token，不存裸 leg*；先校验 slot active+generation 再解引用；slot 在无 pollset 事件/in-flight 后才复用；generation 32-bit/回收/不再用热路径 RCU。**但 N-4 未关闭**：MPSC 邮箱、每 session 事件队列、seqlock/双缓冲快照、eventfd/pipe pending 唤醒、quiesce 强制 ack 的内存序（acquire/release、ABA、丢失唤醒、seqcount 写屏障、快照发布周期/最大陈旧度）仍未写成协议；§5 只描述结构。 |
| IO-13 | **部分关闭** | v3 §5 增加 slot/fd 生命周期/generation，但未给 maxevents/每 lane fd 预算（含 RTP+RTCP）、events/poll 目标或 leg 过载阈值；Stage0 1000 legs 单 lane 轮询实现（v3 首期）需在阶段 1 验证。 |
| IO-14 | **部分关闭** | v3 §5 有界 MPSC 控制邮箱、关键命令独立配额/可靠 completion、取消/超时/迟到 ack generation 拒绝、lane 故障 heartbeat/epoch、日志限速方向；仍未给邮箱容量/水位、eventfd/pipe pending 置位与清除顺序、快照发布周期/接口；控制/事件队列内存序归 N-4 未关闭。 |
| IO-15 | **已关闭（骨架）** | 仓库已有 `tools/media-plane-bench/{fs_stage0.c,net_floor.c,build_stage0.sh,run_stage0.sh,conf/}` 与 `stage0-data/`，真实链接 `libfreeswitch.la`、真实 session/core media/bridge/switch_rtp/UDP peer、路径证明 JSON、oracle 字段、env/data；比 v2 文档要求大幅落地。残余：指标字段/退出码/资源/环境校验不足，见基准报告与 I-4/I-5。 |

第二轮新发现状态：
- **N-1 已关闭**：v3 §5 slot index/token 方案已消除 udata 裸指针与 generation 解引用问题；实现须保证 slot 复用条件严格并补 fd ABA/旧事件测试。
- **N-2 已关闭**：v3 §1/§4 明确 RTCP SR/RR 由 session 生成、经关键 `tx_ctl` 由 lane 发送；RTCP socket/字段 ownership 写入表；溢出触发降级。“不静默丢 SR/RR/BYE”应表述为“计数+触发降级、不静默”，仍需确保降级前不丢失已排队关键 RTCP（高水位预降级/可靠 tx_ctl 足够）。
- **N-3 已关闭**：v3 §4/§6 明确无每会话 20ms/100ms 固定 tick，使用 deadline + 控制事件/共享调度或 next-deadline；阶段 1 必须用 session wakeups/s 与 idle CPU 验证。
- **N-4 未关闭（阻塞，Major）**：见 IO-12；v3 未补并发内存序契约。
- **N-5 已关闭**：v3 §2 冻结 seq 发送前递增/失败不回滚/丢弃不额外造 gap，映射以真实 proxy legacy oracle 逐包核对；删除“由 oracle 决定有无 gap”的矛盾。
- **N-6 部分关闭/未关闭**：见 IO-13/maxevents/fd 预算。
- **N-7 已关闭**：v3 首期仅同族 alias fd，发送 fd 规则明确；connected UDP 未采用。
- **N-8 未关闭（Minor，继承 v2）**：v3 未定义 burst 触发/迟滞；若 v2 §3.2.2 继续有效，需明确 per-fd burst 检测/显式 batch>1，避免 lane 全局高 pps 误开所有 fd 的 recvmmsg。Stage0 无 batch 数据。
- **N-9 未关闭（Minor）**：v3/Stage0 未给 relay+record 校准数据；阶段 3 目标仍须实测后定，不可沿用推导目标。

### 2. 第三轮新发现（I/O 与 Stage0 校准）

#### I-1 [Major] Stage0 `net_floor` 不是 production event-loop 下界，且 relay floor 有约 20% 丢包/unpaced 单 socket blast

- **证据**
  - `stage0-data/floor.jsonl`：relay 三次 `sent_target=100000`，`recv=80351/79654/80381`（约 19.6–20.4% 未收到），`cpu_us_pkt=6.39/6.44/6.38`；`net_floor.c:83-125` 单 socket `recv()` 紧循环 + 独立 out_fd `sendto`，sender 子进程无节流一次 `sendto` 100k 包，不检查 send 错误/丢弃，无 kqueue/epoll、无多 socket/50pps pacing、无 RTP 头改写，且输出 socket 不是 v3 要求的 `sock_input==sock_output` 别名。
  - `stage0-report.md` §1/§4 用 6.45 µs 作为“物理下界”计算 ticking 最大理论上界 74.8/6.45=11.6×，并称 ticking 10x“紧但理论可达”；但新 lane 还必须有 kqueue/epoll poll（affinity.md 拟合 K=1 ~9.5–11.4 µs/poll、events/poll≈3.4，约 3 µs/pkt 摊销）、多 fd 事件分发、RTP 解析/头改写、控制面/统计快照等成本，均不含在 6.45 µs 内；单 socket 阻塞 recv 与 1000 fd kqueue 的每包成本不可直接等同。
- **影响**
  - 7.48 µs/rx-pkt 的 ticking 10x 目标可能同样低于真实 lane 可达下界（6.45 + poll/改写等 ≥8–10 µs），Stage0 却把 6.45 当作上界给 Owner 做“可达”判断，存在把不可达阈值带入阶段 1 的风险；且 floor 测量本身处于过载丢包状态（20% loss），不是目标 50pps/leg lossless 场景的干净下界。
- **修复建议**
  - 增加 production-like lane floor 微基准：真实 1000 个 UDP socket、同族 alias fd、`kqueue/epoll` 事件循环、按 50pps/leg paced sender、每 fd 1 包/事件、含 12B 头解析/改写、lossless（记录 sender actual pps/recv/drop/recvmmsg/EAGAIN/syscall），在 macOS/Linux 分别跑；将其作为“可达上界”依据。
  - 修正 `net_floor`：paced/可控 offered load，校验 sender 错误与 receiver 丢包，使用与 v3 相同的 alias socket 形态；若保留 tight-loop floor，只能标为“raw recv+sendto syscall 下界（过载单 socket）”，不得直接推导 event-loop 10x 可达。
  - 若 production-like lane floor 显示 ticking 10x 也不可达，必须在阶段 1 前交 Owner 决策调整基线/阈值/平台，不硬写实现验收。

#### I-2 [Major] 校准阈值基于 loaded 主机上的 500-call 单次运行，统计证据不足

- **证据**
  - `stage0-data/env.txt`：`loadavg: 17.50 12.80 6.83`（10 核 M4，其他任务负载高）；`stage0-report.md` §2 自述“500-call 为单次”“笔记本 loadavg 波动”；`run_stage0.sh` 只对 100 calls 跑 3 reps，500 calls 每基线只跑 1 次、`seconds=2/warmup=1/idle=1`；JSON 无每 run loadavg/噪声/有效性标记。
  - 500-call ticking 的 idle cores=4.50 反高于 load 时 3.73（stage0-report 自注与单次噪声有关），说明该次运行受强噪声影响；100-call 3 次中位虽窄，但样本小且与 500 不同负载。
  - Stage0 report §4 仍把 500-call 74.80/57.46/55.29 作为 10x 目标 7.48/5.75/5.53 的唯一依据。
- **影响**
  - 7.48 µs 阈值可能因基线 CPU 被噪声/降频/P-E 核迁移抬高而偏松或偏紧；Owner 基于单次数据冻结阈值后，阶段 1 复测可能因主机噪声超阈值或假通过；不满足 v2 既有 5 次/交错/有效 run 规则。
- **修复建议**
  - 按 v2 §9 与 F8/F9：空闲或受控 Linux 主机上 5+ 次交错轮换（ticking/notimer/proxy/new 顺序轮换）、至少 4s load+10s idle（或明确记录缩短依据）、per-run loadavg/CPU 频率/有效性标记；报告 median/min-max/区间，使用保守边界（如基线低分位→目标更严格）或统计检验，而非单次点值。
  - 阶段 1 验收脚本自动拒绝噪声超标 run 并要求重复；Owner 确认阈值后写入 JSON 基线。

#### I-3 [Major] 主验收负载从 v2 的 1000 calls/2000 legs 缩为 500 calls/1000 legs，未见 Owner 决策

- **证据**
  - v2 §9.2 主验收：`1000 calls`（2000 legs，50pps/方向，G.711 20ms，4s+10s，≥5 reps）；v3 §7/stage0-report 以 `500 calls / 1000 legs` 为主校准点，阶段 1 复测矩阵为 100/500 calls；`fs_stage0.c:44` `MAX_CALLS 800`，当前 harness 不支持 1000 calls；5000 legs 因 `kern.maxprocperuid=2666` 只能外推。
  - Stage0 report §4 仅以“5000 legs 无法实测”说明外推，但没有明确记录“主验收 1000 calls → 500 calls”的范围变更或 Owner 批准。
- **影响**
  - 500 calls(1000 legs) 与 1000 calls(2000 legs) 的 per-pkt 成本、事件批量、poll/调度、内存工作集不同（尤其单 lane K=1 下 2000 legs/fd 规模）；用 500-call 阈值外推生产 2000/5000 legs 可能失真，且与 v2 验收口径不一致。
- **修复建议**
  - 在报告中显式列出负载范围变更与理由，提交 Owner 决策/确认；Linux 上应跑 1000 calls（2000 legs）并尽可能验证 5000 legs（可通过提高 RLIMIT_NPROC/多进程/降低线程的 legacy 不可行时至少新数据面路径）；`MAX_CALLS` 在 Linux/harness 侧应按目标提高或明确分平台上限。
  - 若 Owner 同意 macOS 以 500 calls 校准、Linux 以 1000/5000 legs 验收，需在 v3 与阈值表中分平台写明，避免跨平台混比。

#### I-4 [Major] `cpu_us_per_rx_pkt` 分母实际是 peer 收到的转发包（drx），不是 FS 侧 RX 包；口径与命名需冻结

- **证据**
  - `fs_stage0.c:852-854`：`us_per_rx = cpu_us / drx`，其中 `drx = rx_meas - rx_warm` 是 child peer 进程 `g_shared->rx_total`（peer 收到 FS 转发的包）；JSON `tx_packets/rx_packets` 分别是 peer 发送/peer 收到；`cpu_us_per_processed_pkt = cpu_us / (dtx+drx)` 分母是双向各计一次（约 2×drx）。
  - `stage0-report.md` §1 写“cpu_us/rx-pkt = FS CPU / peer 收到/转发对应的 RX RTP 包数”，定义模糊；500-call ticking tx=100228/rx=99994 有 0.23% 差值；若新路径发生丢包/发送失败/入向丢弃，peer rx 与 FS rx 将显著分离。
  - v3 §2 发送失败不虚增 tx_packets、丢弃计数；若 CPU 消耗在丢弃/失败包上而分母只算 peer 收到成功包，淘汰/过载场景 per-pkt 会被扭曲。
- **影响**
  - 基线/新路径可能用不同有效包集算 per-pkt，导致 10x 比较不一致（尤其丢包/失败注入或 stage1 新路径丢弃时）；与 F4“计数口径未冻结”直接相关。
- **修复建议**
  - 冻结主指标定义并写入 JSON schema：同时输出 FS 入向 RX 包（socket 成功读）、FS 出向 TX 尝试/成功/失败、peer 发出、peer 收到转发、丢包各层；主 `cpu_us_per_rx_pkt` 明确指定“FS 成功接收的入向 RTP 包”并在基线/新路径用同一定义（或明确所有比较统一用 peer 收到转发包并报告差值，但需把 CPU 中丢弃处理计入分子）；`processed-pkt` 分母写明是否双向；将字段改名为 `cpu_us_per_peer_forwarded_pkt` 或补充文档说明以免误读。
  - 对丢包/失败/池耗尽/降级场景单列 per-pkt 与 drop 计数，避免只报成功包掩盖成本。

#### I-5 [Major] Stage0 oracle/路径证明未进入退出码/脚本门禁，且 oracle 门禁不含 seq/SSRC/payload 与 ts 规则

- **证据**
  - `fs_stage0.c:831-846` `path_ok` 只检查统计/legs_forwarded/bad_ver/bad_pt/bad_len（及 proxy/timer flags），**未包含** `o_seq_gaps/o_ssrc_changes/o_payload_mismatch/o_ts_jumps`；JSON `oracle.ok` 在 938-940 行才判定（且也不含 seq_gaps/ts_jumps），`run_stage0.sh` 既不解析 JSON 也不校验 `oracle.ok`，没有验收脚本/非零退出。
  - Stage0 report §5 自述 ticking `ts_jumps=16–181` 而 `oracle.ok=true`，当前 `seq_gaps=0`、`ssrc_changes=0`、`payload_mismatch=0` 全靠人工报告；stage1 若 payload mismatch 或 SSRC 变化，harness 仍可能退出 0。
  - oracle 仅验证固定 payload 模式/PT/长度/SSRC 不变/seq 连续/ts 步进，尚未验证输入→输出 seq/SSRC/marker/ts 映射（legacy 与 new 对比）；仅骨架，v3 §2/§10 已要求差分 oracle，但 Stage0 数据未体现门禁。
- **影响**
  - 路径证明/oracle 不能自动阻断错误实现；阶段 1 回归可能“全绿”但 payload/SSRC 已坏；ticking ts_jumps 的允许范围未冻结会导致阶段 1 差分 oracle 假失败或放行坏包。
- **修复建议**
  - `path_ok`/退出码纳入 oracle 全部门禁字段；预期差异（ticking ts_jumps 等）按基线配置显式允许范围并在 JSON 标明，未知差异 fail non-zero；`run_stage0.sh` 增加 JSON schema 校验/汇总/断言退出码。
  - 阶段 1 差分 oracle 对同一输入流跑 real legacy proxy 与 new-dataplane，逐包比较归一化后（payload/PT/SSRC/seq 映射/marker/ts）字段；加入 sendto 失败/畸形包/负向 eligibility/并发路由/churn 用例如 stage0-report §5 所列，纳入自动门禁。

#### I-6 [Minor] v3 文本与 v2/Stage0 的细节继承和交叉引用需整理

- **证据**
  - v3 §1 写“≥10x（按 §9 分平台校准）”，但 v3 全文只有 §1–§8，没有 §9（应为 §7 或 stage0-report §4）；v3 未显式列出 v2 §3.2/§6 的 `batch=1`、条件 recvmmsg、level-triggered 单包/EAGAIN、poll maxevents/fd 预算、cache line 布局等 I/O 细节是否继续有效；头部仅说“冲突处以本文件为准”。
  - v3 未重述配置项（`rtp-dataplane-threads=auto|N`、`rtp-dataplane-batch=1`、`rtp-dataplane-max-legs-per-lane`）与默认 K=1/leg 预算；若 v3 是唯一实现契约会丢失这些决定。Stage0 report 的 `proxy ticking` 实际 `timer_legs=0`（`calls500-proxy-ticking.json` path_proof），名称与实际配置不符，需在基线表标注。
  - Stage0 report §4 的绝对阈值（≤7.5 µs/rx-pkt、≤0.037% core/leg、≤0.38 cores/1000 legs）未在 v3 §7 明确引用/确认；v3 仅写“验收建议（待 Owner 确认）”，Owner 决策流程未记录为阶段 1 出口条件的具体产物。
- **影响**
  - 实现者可能按 v3 文字遗漏 v2 已冻结的 I/O 约束（batch/EAGAIN/maxevents）；文档交叉引用错误影响评审可追溯性；基线命名混淆 proxy/no-timer。
- **修复建议**
  - v3 增加“继承 v2 条款清单（除下列冲突/覆盖外继续有效）”或直接合并 I/O 契约；修正 §9 引用为 §7；明确基线表（proxy_media 为 no-timer 独立分支，不叫 proxy ticking）与 Owner 阈值决策是阶段 1 启动前置产物。
  - 保留 v3 明确的 N-1/N-2/N-3/N-5 修复；把 N-4 内存序、N-6 maxevents/fd、N-8 burst 触发写入 v3 或附录后冻结。

### 3. 第三轮 I/O 结论与更新 verdict

**更新 verdict：ACCEPT WITH CHANGES（范围/设计契约基本可接受；Stage0 校准与若干 I/O 基准口径需修正后再冻结阶段 1 阈值）**

- v3 已关闭第二轮关键设计矛盾：同 lane-only pair + 无跨 lane/迁移、单写者所有权/RTCP `tx_ctl`、无每会话 tick、poll 事件 slot index+generation、seq/头改写规则冻结、首期 eligible/fallback 严格白名单；IO-1..IO-15 中大部分关闭或显著收敛。
- 仍阻塞阶段 1 阈值冻结与 I/O 性能可证伪性的项：
  1. **N-4 内存序协议未写**（IO-12/IO-14）：MPSC 邮箱、事件队列、seqlock/双缓冲快照、eventfd/pipe pending、quiesce ack 的 acquire/release/ABA/无丢失唤醒与快照发布周期；
  2. **I-1 floor 口径不成立**：raw 单 socket 过载丢包 blast 不能作为 event-loop production 下界，ticking 10x“理论可达 11.6x”未计 poll/多 fd/头改写，不能直接据此确认；
  3. **I-2 统计证据不足**：500-call 单次在 loadavg 17.5 主机上，缺 5 次交错/有效 run/区间；7.48 µs 阈值应重测后再冻结；
  4. **I-3 负载范围变更未确认**：500 calls/1000 legs 替代 v2 1000 calls/2000 legs；需 Owner 决策并在 Linux 跑更大矩阵；
  5. **I-4 计数分母未统一**：`cpu_us_per_rx_pkt` 实际 drx=peer 收到转发包，需冻结定义并同口径对比；
  6. **I-5 oracle/路径门禁未入退出码**：seq/SSRC/payload/ts 规则要纳入自动 fail；
  7. **N-6/N-8/I-6**：maxevents/fd 预算、burst recvmmsg 触发、v2 条款继承/§9 交叉引用、Stage0 指标/schema/环境指纹补齐。
- 上述 I-1..I-5（以及 N-4）修正后，可进入阶段 1；Stage0 当前数据可作为“真实 legacy 基线远高于旧 standalone 模型、notimer/proxy 10x 在 macOS 1000 legs 下与 floor 冲突”的有效初步证据，但尚不足以冻结最终 10x 验收阈值。

---

## 第四轮聚焦复审（v4）

复核对象：`redesign-v4.md`（重点 §1.3、§3、§4.2、§5.1/§5.3、§6.5/§6.6、§8.1–§8.4）、
`stage0-linux-report.md`（含 2026-12-15 补测的 §7）、`stage0-data-linux/lane-floor.jsonl`
与 `tools/media-plane-bench/lane_floor.c`（只读审查；未运行新基准、未修改源码）。
范围聚焦 I/O 性能契约闭合：poll token / maxevents / fd 预算 / 批量策略 / 内存序 /
发送 fd 与 sendto/sendmmsg / benchmark floor / 10x 口径与 Stage0 证据自洽性。
注：复核期间 `stage0-linux-report.md` 有更新，下列行号以当前副本为准，引用时同时给出章节号。

### 1. 第三轮残余项与 I/O 契约闭合状态

| ID | 状态 | 第四轮判断 |
|---|---|---|
| N-4 | **部分关闭（Major，仍阻塞）** | v4 §6.6 已补 MPSC 槽 seq、completion refcount、`pending_bits` 检查-再等待、slot/fd generation、seqlock 发布顺序与 ownership 表要求，方向正确；但仍缺可直接实现的原子协议：seqlock 数据字段非原子读写在 C11 下是 data race/UB，“ver 奇数 acq_rel→写字段→release 偶数”缺 odd 后的 release fence；唤醒协议在“condvar 或 eventfd 读”之间二义，未指定与 legacy `read_frame` 阻塞等待的衔接及 eventfd 清除顺序；MPSC ring 的 seq 阶段编码/head-tail 回收/ABA 未冻结；RTCP 事件缓冲池跨线程归还路径未定义。见 IO4-01、IO4-02。 |
| N-6 | **部分关闭（Major）** | v4 §1.3 已给 `max-events` 默认 256（64..1024）、`max-legs-per-lane` 默认 1024（64..8192）并把 RTCP fd 计入预算；但“1024 legs（含 RTCP fd）计入预算”不是可校验的每 lane fd 上限；§2.4 允许 RTCP in/out 为不同对象（每 leg 最多 3 fd），§6.5 token 只有 1 个 slot_index，未定义 RTP/RTCP 多 fd 到 slot/token 的映射、`MAX_SLOTS`、`maxevents` 与 fd 数/事件处理预算/内存数组容量的关系；也未规定每 fd 每轮包上限数值。见 IO4-03。 |
| N-8 | **未关闭（Major）** | v4 §1.3 只写“仅按 per-fd burst 检测或显式 >1 时用 recvmmsg；默认 batch=1”，未定义 burst 判定指标、阈值、迟滞/衰减、退出条件、per-fd 状态、mmsghdr/iovec 常驻复用及每批返回包数统计；§3 仍只描述 `sendto(MSG_DONTWAIT)`，§8.2 floor 又要求 `recvmmsg+sendmmsg` 变体，二者实现许可与 sendmmsg 部分发送/失败语义未对齐。见 IO4-04。 |
| I-1 | **部分关闭（Major）** | 已新增 `lane_floor.c` 多 lane paced 50pps/leg、alias fd、12B 改写、peer 实际消费与多 lane 数据，不再只有单 socket blast，方向满足第三轮要求；但新 harness 存在测量窗口计数错位（events/polls/recvmmsg_calls 含 warmup/drain）、边界 backlog 使 rx>tx 仍标 lossless、延迟桶下界/>1s 裁剪、batch=16 常开而非契约 batch=1/条件 burst、缺少 busy-poll/io_uring/AF_XDP/RTCP/部分矩阵；且 stage0-linux-report §7 表与原始 JSONL 有不一致/不可追溯行。见 IO4-05..IO4-08。 |
| I-2 | **部分关闭（Major）** | v4 §8.1 已冻结 5+ 次交错、loadavg/pps 有效 run 规则、median/min-max/IQR/CI、≥4s+2s+10s 窗口与无效 run 非零退出，契约正确；但当前 Stage0 Linux 2000/5000 基线仍单次、§7 lane floor 每配置单次（loadavg 约 8.7–13.4），尚无重复/区间/有效性标记；阈值冻结证据仍不足，待阶段 1 按 v4 规则复跑。 |
| I-3 | **已关闭（Scope）** | v4 §8.1 已记录 Owner 2026-12-15 决策：主验收为同语义 proxy legacy ≥10x，生产档 2000 calls（4000 legs）/5000 calls（10000 legs）为目标，`calls=1 pair=2 legs=2 sessions`、50pps/leg 冻结；明确要求移除 `MAX_CALLS=800` 并区分实测/外推档。残余只是 floor 矩阵未覆盖 1000 legs 等档，归 I-1/IO4-08。 |
| I-4 | **已关闭** | v4 §8.1 已冻结主指标 `cpu_us_per_peer_forwarded_pkt = RUSAGE_SELF / peer_rx_forwarded`（旧 `cpu_us_per_rx_pkt` 仅兼容别名）、同时输出 `fs_rx_rtp_valid`/`fs_tx_rtp_attempt/success/drop`/`peer_tx_rtp`/`peer_rx_forwarded` 及各层 drop；`processed-pkt=(peer_tx+peer_rx)` 双向口径明确，RTCP CPU 计入分子、分母只计 RTP；验收仅用 lossless 有效 run。 |
| I-5 | **部分关闭（契约关闭，实现待落地）** | v4 §8.3 已冻结 `path_proof && oracle` 入退出码、全量结构/映射 oracle 字段、逐包唯一 payload、schema v1、runner 非零退出、差分 oracle 与负向/故障/并发矩阵，契约层面关闭第三轮 I-5 缺口；但当前 Stage0 harness/runner 仍是骨架初值，v4 已要求阶段 1 测量前先更新工具并复跑基线，须作为阶段 1 启动硬门禁验证。 |
| I-6 | **基本关闭（Minor 文档残余）** | v4 修正 §9→§8 引用、统一基线命名、显式声明优先级 v4>v3>v2 并在头部/§1.3/§3/§6.1/§8 承接 v2 的 batch=1、Linux 条件 recvmmsg、macOS LT 单包、不做跨 fd 合并等；仍有个别继承细节未落成清单（如每轮 poll 无全局锁/epoch broadcast、MAX_SLOTS），以及拼写/交叉引用小错，见 IO4-10。 |

I/O 专项闭合检查：

- **poll token**：`token=((uint64_t)generation<<32)|slot_index`、64-bit 平台、校验 `slot<MAX_SLOTS && state==ACTIVE && gen==slot.generation`、RETIRED 保留一轮、32-bit generation wrap 触发 DRAINING 已写（§6.5）；**但未定义多 fd/leg 的 slot 分配与 MAX_SLOTS**（IO4-03）。
- **maxevents / fd 预算**：配置项和范围已加；**fd 预算公式、RTP+RTCP 多 fd 计数、slot 容量、事件数组与每轮处理预算关系未冻结**（IO4-03）。
- **批量策略**：默认 batch=1 与 Linux-only/条件 recvmmsg 已声明；**burst 触发/迟滞/衰减与 mmsghdr 复用缺失**，sendto-only 与 floor 的 sendmmsg 口径需对齐（IO4-04）。
- **内存序**：控制邮箱、completion、pending_bits、seqlock、slot/generation 均有文字契约；**C11 seqlock UB、唤醒原语二义、ring/回收与 RTCP 池所有权仍需精确化**（IO4-01/02）。
- **send fd / send 语义**：RTP 仅同族 alias fd + `sendto(MSG_DONTWAIT)`、失败不回滚 seq/不虚增成功计数、RTCP 出向经 `tx_ctl` 已清晰；**sendmmsg 若被采用缺 per-message 失败/部分发送/seq 与统计映射**（IO4-04）。
- **benchmark floor / 10x 口径**：v4 §8.1 已在口径上关闭：10x 不放宽不降档、生产 2000/5000 calls 为目标、naive epoll floor 不是物理墙、实测差距继续优化；**但 Stage0 Linux §7 的 lane floor 计量与报告仍不能作为可信 lossless floor 证据**（IO4-05..IO4-08）。

### 2. 第四轮新残余 finding

#### IO4-01 [Major] v4 §6.6 内存序契约仍有 C11 数据竞争、唤醒原语二义与 MPSC/回收细节缺口（N-4 未完全关闭）

- **证据**
  - `redesign-v4.md:398-404`：seqlock 写者为“`ver` 奇数（acq_rel）→写字段（**非原子但单写者**）→release 偶数”，读者“acquire 读 ver/retry/acquire fence 校验”。在 C11 内存模型下，读者并发读取非 `_Atomic` 字段仍是 data race/UB；奇数 store 为 acq_rel 也不能阻止后续数据写入被重排到奇数标记之前（需要 release fence 或原子字段 relaxed 操作），TSAN 按字面实现会报竞争或需依赖编译器扩展。
  - `redesign-v4.md:392-397`：唤醒协议同时写条件变量/`eventfd` 读二选一：“若需睡眠用带 deadline 的等待（condvar 或 eventfd 读）”；condvar 需互斥锁保护谓词检查-睡眠，eventfd 需明确“读清空/计数器持久非零/边缘或水平”的顺序，v4 未冻结其一，也未说明与 §6.1 `WAIT_CONTROL_READY` 会话线程接入 legacy `switch_core_session_read_frame` poll/cond 的具体唤醒路径。仅靠“睡眠前再查 pending”不能替代原子化检查-睡眠。
  - `redesign-v4.md:380-391`：MPSC ring 只有“每槽 `_Atomic uint32_t seq`，producer ticket/CAS 占槽，store seq release，consumer load acquire，批处理按序回收”，未给 seq 状态编码（空闲/已占/已发布/已回收）、初值、head/tail 更新序和槽回收 acquire/release、满时回绕/ABA、多生产者头阻塞处理；completion 的 `done` 等待谓词与 `cancelled`/超时竞争、refcount 减引用内存序亦未写成伪代码。
- **影响**
  - 阶段 1 若按文字直接实现，易出现 seqlock 撕裂/UB、会话丢失唤醒或忙轮询、MPSC 槽复用 ABA/释放后读写；TSAN/ASAN 门禁可能无法稳定通过，或错误地“通过”真实设备上的弱内存序重排。
- **修复建议**
  - 在 `switch_media_plane_pvt.h` 实现前冻结伪代码：seqlock 所有数据字段用 `_Atomic`（relaxed 读写）或以“写入奇数→release fence→store 字段→release 偶数，读者 acquire ver→读字段→acquire fence→校验”并注明依赖编译器/平台；或改用 per-leg snapshot 原子双缓冲 + acquire/release index。
  - 冻结唯一唤醒原语（推荐 eventfd/pipe 常驻非阻塞读 + `pending_bits` 为“快速掩码”，明确 eventfd 计数器饱和与 EAGAIN 处理、消费者先 drain 再检查 pending 的精确顺序），并列出与 legacy session wait hook 的对接点。
  - 写出 MPSC ring 的 seq 编码/状态机、producer/consumer 完整 acquire/release 序、满/头阻塞策略、槽回收与 generation；completion 给出 cancel/timeout/done/refcount 状态机与等待谓词；加入 TSAN 与并发压力/弱序测试用例。

#### IO4-02 [Major] RTCP 事件缓冲池与 per-leg 队列的跨线程所有权/归还路径未定义

- **证据**
  - `redesign-v4.md:193-203`：每 leg RTCP 队列容量 4、每 lane 共享事件缓冲池 256×2048B，事件“值拷贝”入队；溢出条件为“leg 队列或 lane 池满”并触发必达 `DOWNGRADE_REQUIRED`。但未说明事件进入 per-leg 队列后由谁释放/归还 256 池项：若 256 项是 lane 池 lease，session 消费跨线程归还必须有 MPSC/原子 free-list 协议；若只是拷贝，256 池与 1024 legs×4 队列容量关系及拷贝发生在哪个上下文未定义。
  - `redesign-v4.md:186-189`、`404-406`：所有权表只列 RTCP socket/字段/统计，未把 RTCP 事件缓冲/队列 slot 生命周期纳入 ownership；§4.1 又说 session 消费时按 legacy 字段名 fire 事件，消费与 lane 溢出降级并发时的事件有效性/版本未冻结。
- **影响**
  - 正常 RTCP 事件流可能因池项无法回收而快速耗尽，触发非必要 `RTCP_QUEUE_OVERFLOW` 永久降级；或 session/lane 并发读写缓冲产生 UAF/撕裂，破坏 §4 必达降级与无静默丢失断言。
- **修复建议**
  - 冻结 RTCP 事件内存模型：优先给出 lane 侧固定预分配“每 leg ring 4 × 事件固定结构”或明确共享池 lease + 返回协议（谁写、谁读、何时归还、原子序、满时策略），并把该结构/生命周期加入 §6.6 ownership 表与 TSAN 用例；测试覆盖 session 慢消费、lane 溢出、pair quiesce 同时发生及缓冲计数不泄漏/不误降级。

#### IO4-03 [Major] 每 lane fd 预算、多 fd slot/token 映射、MAX_SLOTS 与 maxevents 关系未闭合（N-6）

- **证据**
  - `redesign-v4.md:52`：`rtp-dataplane-max-legs-per-lane=1024`，仅注“含 RTCP fd 计入预算；预算满 pair 整体 legacy”，没有独立 `max-fds-per-lane` 数值或“leg 数→fd 数”公式；§2.4（`90-95`）允许 `rtcp_sock_input`/`rtcp_sock_output` 不同对象，一个 leg 可有 RTP alias fd + RTCP input + RTCP output 最多 3 fd，且两者“均按 §4/§6 登记”。
  - `redesign-v4.md:356-376`：token 仅编码 `(generation, slot_index)`，未定义同一 leg 的 RTP/RTCP 多 fd 如何映射到 slot（独立 slot 还是 token 内含 fd 类型），`MAX_SLOTS` 未给数值/与 `max-legs-per-lane` 关系；`maxevents` 默认 256 仅说明是 epoll/kevent 数组容量，未定义事件处理预算/每 fd 每轮包上限数值、事件数组与 1024 legs（或 2048/3072 fd）的关系及 kqueue 侧数组/udata 校验。新增 floor 用 `MAX_EVENTS=1024`（`lane_floor.c:34,119,143`）且不含 RTCP fd，与 v4 默认 256 不一致。
- **影响**
  - `pair_add` 容量校验、slot 表和 pollset 注册可能对 RTCP-on 双 fd/三 fd 配置漏计或溢出；实现者可能只按 leg 数分配 slot 表却把多个 fd 都塞进同 token，导致无法区分 RTP/RTCP 事件或错误解引用；maxevents 默认值下事件批量行为的容量测试未定义。
- **修复建议**
  - 在 §1.3/§6.5 冻结：`max-fds-per-lane`（或明确 `max-legs-per-lane` 是 leg 上限而 fd 上限=Σ per-leg fd 并由 `MAX_SLOTS` 覆盖）、slot 表按“可 poll fd”建项且 token 编码 slot→(leg, fd_kind)，RTCP output 若无需 poll 也明确是否登记/fd 预算/错误检测；给 `MAX_SLOTS` 具体数与 `maxevents` 的边界（如 `maxevents>=min(64, fd)`、每轮事件预算/每 fd 包上限）；在阶段 1 测试 1024 legs RTCP-on 三 fd、`maxevents` 64/256/1024、kqueue/epoll 两平台及预算满整体回滚。

#### IO4-04 [Major] N-8 burst 检测/迟滞/复用与 sendmmsg 契约仍缺失；当前 floor 却常开 batch=16

- **证据**
  - `redesign-v4.md:53` 仅写“仅 Linux 且仅按 **per-fd** burst 检测或显式 >1 时用 `recvmmsg`；默认 50pps/腿 batch=1”；未定义 per-fd burst 状态、触发阈值（上一轮该 fd 返回包数？单次 recv 后仍有数据？队列深度？）、迟滞窗口/衰减/退出 batch=1、每轮每 fd 最大批次数；`redesign-v4.md:148-151` 也未要求 mmsghdr/iovec 常驻复用、统计实际每批返回包数与批大小分布。
  - `lane_floor.c:175-209`：mmsg 模式每次事件都在栈上创建并 `memset(in_m/out_m)` 全部 `mmsghdr/iovec`，总是 `recvmmsg(fd, ..., batch=16)` 后 `sendmmsg`，未实现条件 burst/默认 batch=1；数据 `lane-floor.jsonl:3-4` 中 4000 legs 2 lanes 时 `recvmmsg_calls=592849`、`batches_gt1=6069`（绝大多数调用只返回 1 包），`cpu_us_pkt=7.3319` 反而略慢于同档 epoll 的 `7.2566`；1 lane 时 `lat` p50 幂次桶 32768（≥32ms 队列延迟）却仍以 5.00 µs offered 口径讨论 floor。
  - `redesign-v4.md:139-143` 冻结发送为 `sendto(MSG_DONTWAIT)`，而 `redesign-v4.md:504-506` 要求阶段 1 floor 覆盖“`recvmmsg+sendmmsg` 批量吸收”，却未定义若实现采用 per-fd `sendmmsg` 时的部分发送返回值/逐条错误（`mmsghdr.msg_len`）、EAGAIN/ENOBUFS 时哪些包已消费 seq、哪些计 `tx_drops`、每批包数与 `tx_packets/octet_count` 关系；v2“不做跨 fd sendmmsg/合并”在 v4 头部以“send 不做跨 fd 合并”继承，但未明确同 fd sendmmsg 是否首期允许。
- **影响**
  - 实现者可能照 floor 对所有 fd 固定高 vlen recvmmsg/每事件重建 mmsghdr，低负载 50pps/腿退化（已由 floor 2-lane 数据体现）；或引入 sendmmsg 后破坏 §3 的 seq/统计/失败注入不变量。
- **修复建议**
  - 定义 per-fd（可配 per-lane）burst 判定：例如仅当该 fd 单次事件期望/实测 backlog>1 或显式 `batch>1` 时启用 recvmmsg，设置连续 N 轮低批回退/衰减；默认 batch=1 单包走 `recvfrom`；per-lane 预分配、仅重置 `msg_len` 复用 mmsghdr/iovec，禁止事件内 memset/分配；计数 `recv_batches[]`、每批返回包数直方图、EAGAIN 次数并纳入 JSON。
  - 明确发送 batching 契约：若首期仅 sendto，则 §8.2 的 sendmmsg 只作 floor 评估并注“不授权的实现选项”；若允许同 fd sendmmsg，则冻结部分发送逐条映射（成功前 k 包消费 seq/计成功，失败包按 sendto 语义）、哪些错误触发 downgrade/计数、无跨 fd 合并及与 alias fd/源地址规则一致。用 batch=1 vs 条件 burst vs 无条件 b16 在 4000/10000 legs 多 lane 下补对照数据。

#### IO4-05 [Major] lane_floor 测量窗口计数错位与边界 backlog，使 events/syscall/batch 统计和“lossless”结论不可复核

- **证据**
  - `lane_floor.c:399-409` 只在测量窗口前后快照 `tx_total`/`rx_total`/`cpu`/`lat_buckets`；但 `events/polls/recvmmsg_calls/batches_gt1` 存在 lane 线程 `lane_arg_t` 中，程序退出 join 后于 `lane_floor.c:420-424` 汇总，包含 warmup 1s、测量后 100ms drain 及 join 期间，未在 `cpu0`/`cpu1` 处快照。数据直接暴露矛盾：`lane-floor.jsonl:4`（4000 legs mmsg 2 lanes）`rx=400003` 而 `recvmmsg_calls=592849`、`events=592849`；`lane-floor.jsonl:10`（10000 legs mmsg 6 lanes）`rx=1000004` 而 `recvmmsg_calls=1488533`；`:11`（8 lanes）`rx=999968` 而 `recvmmsg_calls=1496745`，均不可能发生在 2s 测量窗口。
  - `lane_floor.c:217-218` `tx_errors` 收集但 JSON 输出（`438-450`）未打印；sendmmsg 后只取 `sent>0` 累加 tx、未检查 `sent<got` 或逐条 `out_m[b].msg_len` 错误；FS 侧 socket 接收 EAGAIN/错误/丢弃无计数。测量窗口起点未做 warmup drain/seq 边界隔离，导致 `rx` 可含 warmup 尾部 backlog 或跨边界在途包：例如 `lane-floor.jsonl:3` rx=401825 > tx=400103（+0.43%）、`:6`（10000 epoll 4 lanes）rx=1,060,549 > tx=999,874（+6.1%）、`:9`（mmsg 4 lanes）rx=1,003,754 > tx=1,000,129；而 `stage0-linux-report.md:281-292` 仍把 `:4`、`:9`、`:10` 等标为 “lossless”，把 `:6` 作为 5000 calls 4-lane 对比依据。
- **影响**
  - events/poll、recvmmsg/batch、syscall-per-pkt 等关键 floor 指标被 warmup 稀释/放大，无法用于对比或优化归因；rx>tx 的“lossless”行实际混入 backlog 或计数偏差，可能掩盖丢包/队列延迟；基于 offer 口径与 rx 口径的选择不一致（`cpu_us_pkt` 与 `cpu_us_per_offered_pkt`）进一步使 10x 对比可被口径挑选。
- **修复建议**
  - 在所有共享/每 lane 计数器（`tx/rx/events/polls/rmm/bgt/tx_errors/drops/EAGAIN/lat`）同一测量边界快照差分；warmup 结束前 `stop_tx` + drain + 边界对齐（或按 seq 区间配对统计），禁止把跨边界在途包计入 lossless；JSON 输出 `tx_errors`、sendmmsg partial/error、rx 侧错误、drop/overload、`valid_run` 与失败原因，并按 |rx-tx|/offered 与 pps 偏差阈值自动判无效；修正报告 §7 表格只引用有效 lossless 行。

#### IO4-06 [Major] 延迟幂次桶是下界且裁剪 >1s 样本，报告口径会低估/误读队列延迟

- **证据**
  - `lane_floor.c:267-273`：只对 `nsent > tsent && nsent - tsent < 1s` 的包记录 latency 到 `lat_buckets`/`lat_samples`；>=1s 的转发包仍计入 `rx_total` 但不计入延迟分布。`lane_floor.c:269-270,431-436`：桶索引为 `floor(log2(us))`，输出 `1ULL << b` 是桶下界（实际延迟在该值与 2 倍之间）。
  - `stage0-linux-report.md:275` 虽写“幂次桶 p50/p99 延迟近似下界”，但 §7 表 `281-292` 仍直接列 bucket 数值，例如 `:284` p50/p99=32768/65536（实际 p50≥32.8ms、p99≥65.5ms）却同时标 “200k lossless”、并以 5.00µs 说明 2000 calls floor 低于 7.71 目标；`:289` p50=262144（≥262ms）、`:287` p50=65536（≥65ms）。且字段名 `p50_bucket_us`/`p99_bucket_us` 未在下界、裁剪和样本缺失上自解释。
- **影响**
  - 读者容易把 32768 当精确 32.8ms 或忽略 >1s 尾部；裁剪 >1s 后 p50/p99 可能显著偏低（尤其过载/队列堆积行），latency 数据不能与 v4 §8.2 要求的 p50/p99 精确统计/有效 run 判定混用；用高延迟 backlog 行的 offered 口径结论宣称“floor 低于目标”会误导阶段 1 可行性判断。
- **修复建议**
  - 将字段改名为 `p50_lower_bound_bucket_us` 等，并新增 overflow/clipped 样本数与最大/均值估计（或有界 HDR 直方图）；不要从延迟分布剔除 >1s 包而不计数，应在 JSON 明确 `lat_clipped_over_1s`；报告表直接标注“≥”和裁剪计数，延迟目标/生产约束单列；阶段 1 用精确 p50/p99（peer 记录 send ts、共享 ring 配对，v4 §8.3）复测。

#### IO4-07 [Major] Stage0 Linux 报告仍未完全对齐 Owner 10x 决策与 lane-floor 原始数据，含不可追溯行

- **证据**
  - `redesign-v4.md:451-460` 已记录 Owner 2026-12-15 决策（10x 不放宽不降档，生产 2000/5000 calls 为阶段 1 目标，naive floor 不是物理墙），但 `stage0-linux-report.md:70-87` §1 第 4 条仍保留“10x 在该负载段不可达”“5000 calls 的 proxy/notick 10x 不现实…或调整负载/阈值”，§5 `203-223` 表判断列仍写“不可达/不可承诺”，与同文 `228-240` Owner 更新和 §7 结论不一致（历史观察未标 superseded）。
  - `stage0-linux-report.md:286`（4000 calls? 2000 calls mmsg b16 4 lanes，cores 2.80、cpu_us 13.99、“前期数据”）在 `stage0-data-linux/lane-floor.jsonl` 11 条数据中不存在对应记录，无法追溯/复现；§7 表将多个存在 rx/tx 边界偏差或 p50≥32ms/65ms 的行统一标“lossless”（`:284,290`）或把 `:6` rx=1.06M 行写成 “500k (含 warmup backlog)” yet 观察段 `296-300` 称“5000 calls 4 lane epoll/mmsg 可 lossless”；§7 每配置只有单次运行、无重复/CI/有效 run 字段，不符合 v4 §8.1 阈值冻结前证据要求。
- **影响**
  - 评审/实现者可能引用过时“调整阈值/不承诺 5000 calls”结论，与 Owner 冻结决策冲突；不可追溯/单次数据进入 floor 判断会污染后续阶段 1 目标与优化方向分配。
- **修复建议**
  - 清理/标注 stage0-linux-report 历史章节为“Owner 决策前观察（已被 v4 §8.1/§7 取代）”；§7 表逐行从 JSONL 机器生成并标注 `source_json`、有效 run/边界偏差/延迟下界、`acceptance` 标志；删除不可追溯行或补原始 JSON；按 v4 §8.1 至少 5 次交错重复、报告 median/IQR/CI 与 loadavg 后才能作为阶段 1 校准输入。保持“10x 不放宽、不降档；当前 floor 只是优化起点”。

#### IO4-08 [Major] 新增 lane floor 覆盖与模型仍不满足 v4 §8.2 自定的 production-like 清单

- **证据**
  - `redesign-v4.md:498-511` 要求覆盖 1000/4000/10000 sockets、50pps/腿 paced、多 lane（L=1,2,4,8,...）、同族 alias fd、最小 12B 头解析/改写、真实 offered load，至少覆盖 epoll、recvmmsg+sendmmsg（batch 1..32 按 fd burst 条件触发）、busy-poll、评估/原型 io_uring multishot 或 AF_XDP，并记录 syscall 数/批大小分布/lane 间负载/丢包/p99。
  - `lane-floor.jsonl` 仅 11 条：4000 legs 只跑 lanes 1/2（无 4/8），10000 legs 只跑 lanes 2/4/6/8（无 1），完全没有 1000 legs（500 calls）与 1000-call 对应 2000 legs；所有 mmsg 固定 batch=16，无 batch=1/条件 burst 对照，无 busy-poll/io_uring/AF_XDP 数据；`lane_floor.c` 未实现源地址校验/family sockaddr 比较、版本/CC/X/P/PT/帧长校验、固定 2048B 池/每 leg 路由/控制命令/RTCP fd/统计快照/deadline，syscall 仅记录被 warmup 污染的 recvmmsg_calls（`lane_floor.c:188,438-450`，无 sendto/recvfrom/sendmmsg 分别计数），无 lane 间负载分布与真实 drop/EAGAIN 统计。
- **影响**
  - 用该简化 floor 得出的“2000 calls floor 5.00/7.26µs、5000 calls 4 lane 约 7.9µs”不足以证明生产 zero-copy lane 的可达性，也不足以指导 io_uring/AF_XDP 等路线取舍；阶段 1 若跳过补测直接编码，可能在错误模型上调优。
- **修复建议**
  - 将当前 lane_floor 标注为“简化多 lane syscall 参考，非完整 production floor”；阶段 1 按 v4 §8.2 补齐矩阵（1000/4000/10000，L=1/2/4/8，batch=1/条件 burst/b16，RTCP-off/on），加入真实校验/池/控制命令/统计/RTCP 与精确 syscall 分类、批大小分布、lane 间利用率、drop/EAGAIN/p99；实现并实测 busy-poll 与 io_uring/AF_XDP 原型（给安装/复杂度/回退路径），再与真实 zero-copy lane 一起作为 10x 证据；不得因当前 naive floor 高于目标而改 10x 口径。

#### IO4-09 [Major] lane 控制唤醒通道缺失，且心跳/快照周期配置默认 50ms 与 §5.1 ≤10ms 要求矛盾

- **证据**
  - `redesign-v4.md:55-57` 配置默认 `control-timeout-ms=50`、`heartbeat-ms=50`（范围 10..500）、`fault-timeout-ms=500`；但 `redesign-v4.md:227-229` 要求“最大检查延迟 ≤10ms……lane 心跳/快照更新周期 ≤10ms”。按默认 50ms heartbeat，§5.1 的 ≤10ms 快照/检查周期与配置表直接冲突（除非另有每 10ms 定时唤醒，而 §5.1 同时要求无 deadline 时不注册周期 tick）。
  - `redesign-v4.md:364-367` 每轮固定顺序 ①`poll_wait` ②数据事件 ③控制命令 ④退役 ⑤心跳/快照；§6.6 只定义 session 消费侧 `pending_bits`+eventfd/pipe 唤醒，未定义 session/producer 写入 lane 控制邮箱后如何唤醒阻塞在 epoll_wait/kevent 的 lane（pollset 中无 lane 控制 eventfd/pipe fd 及其 token，也无最大 poll 超时冻结）。`pair_add`/`quiesce`/`tx_ctl`/`reset_activity` 依赖 control-timeout-ms=50ms，若 lane 正阻塞于 poll_wait（或事件洪峰中），ack 延迟/超时会触发错误回滚或 quarantine；心跳只在 poll 边界更新，poll 超时若大于 heartbeat/fault 阈值会使 Supervisor 误判 lane fault。
- **影响**
  - 可能发生关键控制命令饥饿/超时导致的 handoff 失败、RTCP 延迟/降级、supervisor 误判 fault 与不必要 quarantine；默认 heartbeat 50ms 与 10ms 超时检查承诺无法同时满足。
- **修复建议**
  - 在 pollset 中预留 lane 控制唤醒 fd（eventfd/pipe 或 kqueue EVFILT_USER）及专用 token/slot，纳入 fd 预算与 maxevents；冻结 producer 入队→`fetch_or`/seq release→写 eventfd 的序，lane 每轮 event 处理前后 drain；`poll_wait` 超时取 `min(next_snapshot_deadline, next_heartbeat, next_control_timeout)` 并给数值约束；统一 heartbeat/snapshot 默认值与 §5.1 ≤10ms 要求（或将检查延迟/最大陈旧度按 heartbeat 参数化并在配置范围/验收门禁中强制），测试事件洪峰下 pair_add/quiesce/RTCP tx_ctl ack 延迟与超时回滚。

#### IO4-10 [Minor] v4/报告文档交叉引用、拼写与重复标题清理；声明与 JSON 字段需一致

- **证据**
  - `redesign-v4.md:483` 出现误入的非中文词“另 گزارش `cpu_us_per_fs_rx_valid_pkt`”；`redesign-v4.md:7-9` 称 v2 I/O 细节在 §8 显式继承，实际分散于 §1.3/§3/§6.1/§8，且未把“每轮 poll 无全局锁/epoch cond_broadcast”等 v2 条款列入显式清单；§8.2 `494-497` 将既有 net_floor 的 epoll 模式称为 “paced single-lane naive empirical floor”，而 `stage0-linux-report.md:177-180` 说明其 relay sink 无消费者、不是交付吞吐，需统一措辞。
  - `stage0-linux-report.md:242` 标题重复 “`## 6. 复现命令## 6. 复现命令`”；§7 `275` 称 JSON 记录 “recvmmsg/sendmmsg 调用”，实际 JSON 无 sendmmsg 计数（且 events/polls 含 warmup，见 IO4-05）。
- **影响**
  - 文档可读性/可追溯性下降，实现者可能误读 sendmmsg 字段或继承清单；不影响架构 verdict，但应在冻结 v4 前修正。
- **修复建议**
  - 修正错字/重复标题，补一份“v2 继承条款清单（含每轮 poll 无全局锁、batch=1、条件 recvmmsg、macOS LT 单包、兼容字段）”；统一 net_floor epoll 标注与 §7 JSON schema 字段说明。

### 3. 第四轮结论与 Verdict

**Verdict：ACCEPT WITH CHANGES（设计方向与 10x 口径可接受；以下 I/O 契约/floor 计量项修正并复跑后才能冻结阶段 1 启动）**

- v4 已实质关闭第三轮多数关键缺口：
  - Owner 决策与验收口径（10x 不放宽不降档、生产 2000/5000 calls 目标、naive floor 非物理墙、继续优化多 lane/批量/busy-poll/io_uring/AF_XDP）已写入 §8.1；
  - 主指标分母/别名、同语义 proxy legacy 基线、RTCP-off/on 矩阵、5+ 交错有效 run、测量窗口、schema/路径/oracle 退出码与差分 oracle 契约显著完整（I-3/I-4 关闭，I-5 契约关闭待实现）；
  - poll token+generation/retired/slot wrap、无每会话 tick、同族 alias fd、sendto 失败语义、RTCP 有意修正与 tx_ctl 单写者、batch=1 与 Linux 条件 recvmmsg 继承均已明确；
  - 新增多 lane paced alias-fd lane floor 数据证明 2000/5000 calls 下多 lane 可接近/达到 target pps 的量级，并暴露低批量 recvmmsg 固定成本与 5000 calls 仍有 ~15%+ 差距（与“继续优化、不降档”一致）。
- 仍阻塞阶段 1 冻结的 must-fix：
  1. **IO4-01/IO4-02（N-4）**：给出 C11 可实现的 seqlock/MPSC/completion/pending 唤醒精确协议，冻结 RTCP 事件缓冲池所有权与归还；补 TSAN/并发门禁。
  2. **IO4-03/IO4-09（N-6/poll）**：冻结每 lane fd 预算（含 RTP+RTCP 多 fd）、slot/token 映射与 MAX_SLOTS、maxevents 关系；补 lane 控制唤醒 fd/token/poll timeout，解决 heartbeat 50ms 与 ≤10ms 快照/检查矛盾。
  3. **IO4-04（N-8/send）**：冻结 per-fd burst 触发/迟滞/衰减、mmsghdr/iovec 常驻复用与批统计；明确 sendmmsg 是否首期允许及部分发送/错误/seq/统计契约（或仅作 floor 评估）。
  4. **IO4-05..IO4-08（benchmark floor）**：修复 lane_floor 测量窗口/计数器快照/tx_errors/部分发送/边界 drain；延迟改为下界+overflow 明示或精确统计；Stage0 Linux 报告清理不可追溯行与过时结论、按 5+ 有效 run 机器汇总，补齐 v4 §8.2 的多 lane/batch 条件/RTCP/busy-poll/io_uring/AF_XDP 覆盖后再作为阶段 1 证据。
  5. **IO4-10**：文档拼写/重复标题/继承清单与 JSON 字段一致性清理。
- 10x 口径不因本轮 floor 数据放宽；当前 lossless 多 lane floor 在 5000 calls 仍高于 6.84µs 目标，应按 Owner 要求以真实实现与生产级 floor 继续优化证明（含多 lane、批量、busy-poll/io_uring/AF_XDP），不得把 naive epoll/mmsg floor 当物理墙或降档依据。完成上述 must-fix 后，可进入阶段 1 编码与 Stage 1 harness/oracle 落地。

---

## 第四轮复核（v4.1）

复核对象：`redesign-v4.1.md`（只读；对照本报告第四轮 IO4-01..IO4-10 与
`redesign-v4.md`/Stage0 Linux 报告）。范围：I/O 性能契约闭合性与新增矛盾。
不改 Owner 口径：**10x 验收不放宽、不降档；Linux 2000/5000 calls 生产档为目标；
floor 继续按实测差距优化（多 lane/批量/busy-poll/io_uring/AF_XDP），不作为降档依据**。

### 1. IO4-01..IO4-10 逐项状态

| ID | 状态 | v4.1 核对结论 |
|---|---|---|
| IO4-01 (N-4) | **部分关闭（Major，仍有阻断）** | v4.1 §4（`98-132`）：所有共享字段/快照字段改 `_Atomic` + seqlock（奇数 acq_rel→relaxed 字段→偶数 release，读者 acquire ver/retry，无半更新返回）基本消除 C11 data race，方向正确；唤醒冻结为 eventfd/nonblocking pipe 且给出 producer/consumer 顺序（`107-117`），不再混用 condvar。**但 MPSC 环算法存在 head 回退错误/未定义，completion 缺少执行中状态导致 cancel 与执行竞争**（见 IO4.1-01/02）；另 seqlock 读者最终 ver 校验应为 acquire 读（而非仅 acquire fence）与 pipe drain/refcount 细节待明确（IO4.1-07）。 |
| IO4-02 | **基本关闭（Minor 残余）** | `133-139` 取消跨线程共享池 lease，改每 leg 嵌入式固定 `rtcp_ring[4]`（可配 1..8），lane 单写/ session 单读，满计数+可靠 fault bit，quiesce 要求 session drain 后降级；所有权方向闭合，跨线程归还问题消除。残余：head/tail 的原子 load/store 序未逐句写死、session 不运行/慢消费时 quiesce drain 非阻塞策略、8192 legs×8×~2KB 内存与零初始化预算（IO4.1-03）。 |
| IO4-03 (N-6) | **已关闭（文档契约）** | `140-158` 新增 `max-fds-per-lane=2048`（128..16384）、`MAX_SLOTS=32768`，每 polled fd 独立 slot，token 冻结为 `slot:16|role:3|generation:45`，校验 slot/state/role/generation/kqueue ident，CONTROL_FD 固定 slot，RTCP output 仅发送也登记 ownership/budget，maxevents clamp 到 `min(config, active_polled_fds)`；多 fd/role 歧义消除。小注：默认 2048 仅覆盖 1024 legs×2 fd，三 fd 配置会按预算整体拒绝（需在文档明确/测试）；`active_polled_fds` 含 CONTROL_FD 及 clamp 下限保护待补。 |
| IO4-04 (N-8/send) | **已关闭（阶段 1 范围简化）** | `159-167`：阶段 1 默认 batch=1 严格 `recvfrom+sendto`，不启用自动 burst；仅显式 `batch>1` 在 Linux 用 per-fd `recvmmsg`，mmsghdr/iovec 预分配常驻复用且不整数组 memset；首期发送只 `sendto(MSG_DONTWAIT)`，`sendmmsg` 仅 floor 评估，后续启用再冻结部分发送语义；JSON 增加每批返回包直方图/batch>1/EAGAIN。N-8 以“移除自动 burst、仅显式配置”闭合，合理。残余：`§7` floor 矩阵仍写“batch=1/条件 burst/显式16”与“不实现自动迟滞”略不一致（IO4.1-06）。 |
| IO4-05 | **契约已补，工具待落地** | `310-318` 明确当前 `lane_floor` 仅是 simplified syscall reference、非 production floor；要求 Stage1 修正 tx_errors、sendmmsg partial/错误、events/polls/rmm/bgt 与 tx/rx 同边界快照、lat_clipped、字段改名、不再把 backlog 行标 lossless。修复口径完整；当前工具/数据尚未按此更新，属 Stage1 前置门禁（IO4.1-08）。 |
| IO4-06 | **契约已补，工具待落地** | `306-307,310-318`：lossless 用 seq/窗口对齐且 `lat_clipped==0` 或标 diagnostic；字段改 `p50_lower_bound_bucket_us`/`p99...`；Stage1 要精确 p99。方向闭合，实际 lane_floor 仍为旧幂次桶/裁剪实现，须在 Stage1 工具中验证（IO4.1-08）。 |
| IO4-07 | **契约已补，报告待执行** | `300-309,319-323` 冻结 5+ 交错 legacy/new、median/min-max/IQR/95% CI、有效 run 规则，Stage0 历史单次/lossy 数据标 preliminary/acceptance:false，旧“降档/不可达”章节标 Owner 决策前观察、修正拼写/重复标题/proxy 命名，v4.1 取代 v4 冲突。文档要求明确；需实际修改 Stage0 Linux 报告与 JSONL 可追溯性后再作为 Stage1 校准输入（IO4.1-08）；有效 run loadavg 阈值较 v4 放宽见 IO4.1-05。 |
| IO4-08 | **契约已补，执行待验证** | `310-318,324-326` Stage1 production-like floor 矩阵覆盖 1000/4000/10000 sockets、lanes 1/2/4/8、batch=1/显式16（及条件 burst 措辞）、RTCP-off/on、epoll/kqueue、busy-poll、io_uring multishot/AF_XDP 原型，要求 per-pkt/批直方图/syscall 分类/lane 负载/drop/EAGAIN/p99 精确；不满足继续优化、不改 10x 口径。满足第四轮要求，须在 Stage1 实际产出数据（IO4.1-08）。 |
| IO4-09 | **基本关闭（Major 残余见下）** | `85-88,168-177`：heartbeat 默认改 **10ms**（范围 1..500）、每 poll/控制检查点 ≤10ms 更新，idle poll timeout 取 min(next heartbeat/snapshot/deadline/control tick)；CONTROL_FD 注册 pollset/token 并写 eventfd 唤醒；每轮切片控制检查 `control-check-packets=64`、`max-fd-packets=batch`、单轮总包 ≤`maxevents*batch`（默认 256），关键命令单包间处理，flood 下 quiesce ack/心跳有界。原 50ms vs ≤10ms 矛盾已解决，控制唤醒通道已补。残余：session 直接 acquire 读 lane-owned `last_activity_ns` 的跨线程生命周期未定义（IO4.1-04）；新配置项未补入统一配置表、邮箱非空原子标志序未写（IO4.1-06/07）。 |
| IO4-10 | **文档项已列，待落实** | `319-323` 已列出修正 `گزارش` 拼写、重复标题/交叉引用、proxy-ticking 命名、Stage0/mac 早于源码说明、旧章节标注。尚未见报告实际清理（属收尾项）。 |

### 2. 残余阻断/需修正项（IO4.1-xx）

#### IO4.1-01 [Major，阻断] MPSC 环的 `head` 尾部 `head.store(ticket+1, relaxed)` 会回退并发预留，且满判定/消费 tail 语义未冻结

- **证据**：`redesign-v4.1.md:118-126`：“生产者……用 `head` ticket/CAS 非阻塞占槽……store payload（plain/relaxed）→ `seq.store(ticket+1, release)` → `head.store(ticket+1, relaxed)`；消费者 tail 检查 `seq.load(acquire) == tail+1`……完成后 `seq.store(tail+capacity, release)`，tail 前进；满判定用 head/tail 差。”
- **问题**：
  - 若 `head` 是 ticket/CAS 预留指针，则两个生产者 P1 先 CAS 占 ticket0（head=1）、P2 占 ticket1（head=2）；P2 先完成写 `head.store(2)`，P1 随后完成写 `head.store(1)` 会把 `head` **回退为 1**，后续生产者再次领 ticket1，破坏 Vyukov 序列环。若 `head` 是发布指针而另设 reservation，则文中未定义。标准 Vyukov MPSC 入队只需 CAS `enqueue_pos` 占位后按 `seq.store(pos+1, release)` 发布，不应在完成后再写 `head`；或需分离 `reserve_tail`/`publish_head` 并说明 CAS 次序。
  - “槽未 ready 即返回 `MEDIA_PLANE_BUSY`”要求先 acquire 检查目标槽 `seq == pos` 再 CAS `head`，失败/满规则、空闲队列初值、`capacity` 与 `head/tail` 差值/取模溢出、消费 `tail` 是否 `_Atomic`/release/acquire、`seq` uint32 回绕均需写死；否则会覆盖未消费槽或重复执行命令。
  - `关键环=64` 但保留区 `quiesce/remove 16 + pair_add 16 + tx_ctl/reset 32 = 64`；配置范围 `16..256`（`124-126`）若设为 16..63 保留区总和超过容量，未定义拒绝/等比缩减；`key-ring` 也需与普通环 256 的关系/满策略一致。
- **修复建议**：给出可直接实现的 MPSC 伪代码（建议独立 `reserve_head` 仅 CAS 占位，不追加尾部 store；满检查在 CAS 前基于 slot seq；消费者单线程 `tail` 本地/Atomic release 回收；明确容量 2 的幂与 uint32 seq 回绕）；关键环校验 `key-ring >= 64` 或保留区按比例/显式校验；加入多生产者并发/满/回绕/头阻塞测试与 TSAN。

#### IO4.1-02 [Major，阻断] completion 缺少 RUNNING/执行中状态，cancel/timeout 可与 lane 执行竞争导致“已取消但副作用已发生”

- **证据**：`redesign-v4.1.md:127-132`：completion 状态仅 `INIT/ENQUEUED/DONE/CANCELLED`；`timeout/cancel` 由 producer CAS state→CANCELLED、release 自己 ref；`lane 执行前检查 cancelled，完成 CAS state DONE、store result release、write wake、release ref`。
- **问题**：
  - 若 lane 检查 `cancelled` 通过（仍为 ENQUEUED）并开始执行 `pair_add`/`quiesce`/`tx_ctl` 等命令，此时 producer 超时仍可 CAS ENQUEUED→CANCELLED 成功；session 认为命令未执行并回滚 legacy/quarantine，而 lane 随后执行了 pair_add 或发送，产生 half-relay/状态泄漏；lane 结束时 CAS DONE 失败，结果丢弃，调用方无法得知副作用已发生。
  - 缺少 lane 取得执行权的 CAS（`ENQUEUED→RUNNING`）与取消窗口定义；也未定义 `CANCELLED` 后 lane 是否仍 consume/释放环槽、完成后 wake 使用哪个 wake 对象引用（session teardown 与 lane 迟到 ack 的 wake ref 生命周期）、refcount 的 `fetch_sub(acq_rel)` 和 free 前 acquire 序。
- **修复建议**：状态机扩为 `INIT→ENQUEUED→RUNNING→DONE` + `CANCELLED`；lane 在检查取消后以 CAS `ENQUEUED→RUNNING` 独占执行权，producer cancel 只能 `INIT/ENQUEUED→CANCELLED`；若已 RUNNING 则 cancel/timeout 只记录超时但必须消费/等待 DONE（或对 quiesce/remove 幂等完成并显式回交结果）；定义 RUNNING 后的超时回滚/隔离规则、completion 持有 wake 引用与 refcount 内存序，补 cancel 与执行竞争/迟到 ack/对象释放测试。

#### IO4.1-03 [Major] RTCP ring head/tail 原子同步、quiesce drain 非阻塞与内存预算未完全冻结

- **证据**：`redesign-v4.1.md:133-139`：lane 单写 `head`（`_Atomic uint32_t`, release），session “只读 `tail` 前项并拷贝后 `tail.store(..., release)` 归还”；满则 `rtcp_event_drops++`+fault；quiesce 后 lane 停写，session 先 drain ring 再完成降级；容量配置 1..8（默认 4）计入 lane 内存/fd 预算。
- **问题**：
  - 未明确 `tail` 为 `_Atomic` 且 session 读取项前需 `head.load(acquire)`、lane 写前需 `tail.load(acquire)` 判断空/满；否则 session 可能在 lane 尚未 release 发布前读取半写项，或 lane 在 session tail 归还前覆盖项；SPSC 单向可见性需要完整的 acquire/release 序。
  - quiesce 要求 session drain ring 后再降级，若 session 线程已挂起/被 kill/不运行，lane 若等待 drain 会阻塞 quiesce ack/timeout；需定义“不等待 session drain”的回收/丢弃规则（例如 lane 停止写后剩余项计 drop 或移交 session pending 位后即 ack，pair 状态保留 ring 直到 session 释放/超时回收），且 tail==head 保证不在无 session 推进时死锁。
  - 8192 legs × 8 项 × (~2048B+sockaddr+解析值) 单 lane 约 130+MB，未给默认/最大内存预算、是否惰性分配/清零成本；lane 池与 fd/内存预算需明确上限，避免初始化 OOM/启动延迟。
- **修复建议**：冻结 SPSC ring 的精确 load/store 序（head release/tail release、对端 acquire）、空满判定与容量掩码；quiesce 不依赖 session 主动 drain 完成 ack 的路径与超时后回收；给出 ring 默认容量/内存计算公式与最大 legs 测试；加 TSAN/慢消费/不消费/quiesce 并发测试。

#### IO4.1-04 [Major] session 直接 acquire 读取 lane-owned `last_activity_ns` 的跨线程生命周期/复用未定义

- **证据**：`redesign-v4.1.md:70-80`：lane 为每 leg 维护 `_Atomic uint64_t last_activity_ns`，合法 RTP/RTCP 到达时 relaxed store；media_timeout 判定时“session 直接 acquire 读 `last_activity_ns`（或发同步 `activity_query` 取当刻值）”。
- **问题**：
  - 该变量位于 lane 的 leg/slot 存储，lane 在 quiesce/remove 后可复用/释放 slot、重建 leg（`v4.1 §4` 允许每 slot generation 递增）；session 若保存裸地址/指针直接读，在过期事件、状态竞态或迟到 deadline 时可能读到已复用 leg 的 activity（ABA）或已释放内存（UAF）；直接读也绕过 pair 状态机/出队同步。`activity_query` 同步 key 命令路径未说明其 completion/timeout 与超时回滚语义（且 key 命令满/超时策略见 `179-186`）。
  - relaxed store + acquire load 对单个 64-bit 值原子性足够，但缺 seed/quiesce 边界下“最后一次更新”的可见性及超时判定与 quiesce 并发规则（quiesce 后 session 不应继续读 lane 存储）。
- **修复建议**：冻结 `last_activity_ns` 的存储归属/生命周期：放在 session/registry-refcounted 的 leg 状态或带 generation 校验的只读快照对象，session 仅在持有 pair handle/状态 FAST_RELAY 且通过 lane handle 校验时读取；quiesce/remove 先使 session 侧失效再释放/复用 slot；或统一走 `activity_query` 并规定 key 命令超时/降级行为。补 quiesce/remove/slot 复用/迟到 deadline 竞态测试与 ASAN/TSAN。

#### IO4.1-05 [Minor] 有效 run 的 loadavg 门限较 v4 放宽且未说明，lossless 容差需冻结计数定义

- **证据**：`redesign-v4.1.md:302-308`：有效 run `loadavg1_start <= max(2.0, 0.5*ncpu)` 且 `loadavg1_end <= max(2.0, 0.75*ncpu)`；对比 `redesign-v4.md:469-472` 原为 `loadavg1_start <= max(2.0, 0.25*ncpu)`。另新增 lossless `|peer_tx - peer_rx_valid| / peer_tx <= 0.2%`。
- **问题**：80 核主机上 start 门限从 20 放宽到 40、end 60，可能准入此前会被剔除的噪声 run；未见理由/Owner 记录。0.2% 容差需定义是否排除 warmup 边界、seq 窗口对齐、计数基于哪一侧（peer_tx 成功/attempt），避免用容差吸收真实丢包/发送失败。
- **修复建议**：保持 v4 保守门限或记录明确依据；lossless 容差用 seq/窗口对齐的 peer_rx_forwarded_valid 与 peer_tx_attempt 定义并输出分子/分母，配合 pps 偏差、tx_errors、lat_clipped 字段一起作为 `valid` 判定；不因容差放宽 10x 口径。

#### IO4.1-06 [Minor] 配置/契约文字不一致：新配置未补入统一表，floor “条件 burst” 与阶段 1 无自动 burst 冲突

- **证据**：`redesign-v4.1.md:85` 改 heartbeat 默认 10ms（范围 1..500）并新增 `rtp-dataplane-max-fds-per-lane`、`coordinator-tick-ms=100`、`key-ring=64`、`control-check-packets=64`、`max-fd-packets`，但 v4/v4.1 无统一 §1.3 配置表更新（范围/默认/热改/校验）；`redesign-v4.1.md:159-163` 明确“不实现自动迟滞（留阶段 2）”，而 `redesign-v4.1.md:315` Stage1 floor 矩阵仍列“batch=1/条件 burst/显式16”；`145-146` `maxevents` clamp 到 `min(config, active_polled_fds)` 未说明 active_polled_fds=0 或是否含 CONTROL_FD 时的下限。
- **修复建议**：更新统一配置表与校验（key-ring>=保留区和等）；将 §7 “条件 burst” 明确为 floor benchmark 评估模式/显式 batch>1（或删除与阶段 1 契约冲突的措辞）；明确 maxevents clamp 下限（至少 1/CONTROL_FD）与 max-fds 默认 2048 下三 fd 配置行为。

#### IO4.1-07 [Minor] 唤醒/管道/引用计数与 seqlock 读者细节需写成可执行序

- **证据**：`redesign-v4.1.md:100-117,233-241`：seqlock 读者“acquire 读 ver…→relaxed load…→acquire fence/读 ver”，未明确最终 ver 校验为 acquire 读或等价 seqcount 模式；wake_fd 为 eventfd 或 nonblocking pipe，但仅在 eventfd 语义下写“`read(wake_fd)` 清计数（EAGAIN 已清）”，pipe 需循环 drain 到 EAGAIN、写部分/满处理；`media_plane_wake_t` refcount 释放/关闭 wake_fd 的 `fetch_sub` 内存序及 session/lane 注册/取消注册竞争未逐句冻结。
- **修复建议**：在 pvt 头写 seqlock 读写伪代码（读者最终 ver load acquire；写者 odd/even 序显式）与 wake fd 统一 read-drain 循环、write EAGAIN 处理、wake object refcount `acq_rel` 释放/最后引用关闭；补 wake fd 复用/负向测试。

#### IO4.1-08 [Gate，非设计阻断] IO4-05..08 的工具/报告改造与 Stage1 生产级 floor 尚未实际执行

- **证据**：`redesign-v4.1.md:289-327` 对 Stage1 harness/oracle/schema/有效 run/lane_floor 修正/floor 矩阵/历史报告清理给出完整门禁，但当前 `tools/media-plane-bench/lane_floor.c`、`stage0-data-linux/lane-floor.jsonl` 与 `stage0-linux-report.md` 仍是第四轮指出的旧实现/旧表（含 warmup 计数错位、下界裁剪桶、不可追溯行）；`redesign-v4.1.md:330-338` 也把 harness/oracle/floor 工具扩展列为阶段 1 第 2-4 步。
- **修复建议**：作为阶段 1 验收硬门禁先落地并复跑：lane_floor 同边界全计数快照/tx_errors/partial send/clipped 字段/精确 p99；Stage1 新 harness/oracle 全退出码 + 差分 oracle；补齐 v4.1 §7 生产级 floor 矩阵（含 RTCP-off/on、batch=1/显式16、busy-poll、io_uring/AF_XDP 原型）与 5+ 有效 run 报告；未完成前不得把当前 lane-floor 数据用于 10x 结论或降档。

### 3. 第四轮复核（v4.1）结论与 Verdict

**Verdict：ACCEPT WITH CHANGES（v4.1 显著收敛 IO4-01..10，方向与 Owner 10x 口径可接受；但 IO4.1-01/02 为实施前必须修复的阻断项，IO4.1-03/04 需补精确契约；IO4.1-05..08 为门禁/文档收尾项）**

- v4.1 已实质关闭或基本关闭第四轮绝大多数 I/O 项：
  - seqlock 改为全 `_Atomic` + 版本协议、唯一 eventfd/pipe 唤醒、RTCP 每 leg 嵌入式 ring 取消跨线程池、token `slot/role/generation` + 每 polled fd slot + `max-fds-per-lane`/`MAX_SLOTS`、阶段 1 明确 batch=1+显式>1 与 sendmmsg 仅 floor、heartbeat 10ms 与 CONTROL_FD pollset 唤醒/切片轮询预算、Stage1 harness/oracle/floor/有效 run 文档门禁均已写入；IO4-03/04/09（契约）及 IO4-02（方向）基本闭合，IO4-05..08 从“缺失”变为“阶段 1 落地门禁”。
- 仍阻断阶段 1 实现/验收的前置项：
  1. **IO4.1-01（Major）**：MPSC 环尾部 `head.store(ticket+1, relaxed)` 会导致多生产者 head 回退/重复 ticket，必须按 Vyukov 标准或分离 reserve/publish 重写并冻结满/回收/回绕语义；同时校验 key-ring 保留区（默认 64 vs 范围 16..256）。
  2. **IO4.1-02（Major）**：completion 缺 RUNNING 状态，timeout/cancel 与 lane 执行有竞争，可能“已取消但副作用已发生”，必须冻结状态机/取消窗口/refcount 与 wake 所有权。
  3. **IO4.1-03/04（Major）**：补 RTCP ring 的 SPSC head/tail acquire/release、quiesce 不阻塞 drain 与内存预算；冻结 `last_activity_ns` 的 session 读取生命周期/generation 校验，消除 UAF/ABA。
  4. **IO4.1-05/06/07**：不得无依据放宽有效 run 门限；统一配置表与“条件 burst”措辞；写清 seqlock/pipe drain/refcount 可执行序。
  5. **IO4.1-08（Gate）**：实际落地 Stage1 harness/oracle/lane floor 修正与生产级 floor 数据后再开始正式 10x 验收；10x 目标不放宽不降档，按实测差距继续优化多 lane/批量/busy-poll/io_uring/AF_XDP。

---

## 第四轮复核（v4.2）

复核对象：`redesign-v4.2.md`（只读；只核对 v4.1 残余 IO4.1-01..08 及新增
HIGH/MEDIUM 矛盾）。Owner 口径不变：**10x 不放宽、不降档；Linux 2000/5000 calls
生产档为目标；floor 继续按实测差距优化**。

### 1. IO4.1-01..08 逐项状态

| 项 | 状态 | 复核结论 |
|---|---|---|
| IO4.1-01 MPSC | **已关闭（附 Minor）** | `redesign-v4.2.md:127-143` 改为标准 Vyukov：`seq[i]=i`、producer acquire 检查槽 seq + CAS `enqueue_pos` 占位（acq_rel）+ `seq.store(pos+1, release)` + CAS 失败重读/BUSY；consumer acquire 检查 `seq==pos+1`、`seq.store(pos+capacity, release)`、`dequeue_pos.store(pos+1, release)`；无 `head.store(ticket+1)` 回退，多生产者/回绕语义成立。残余：关键环容量范围 64..256 与固定保留区 96 冲突（IO4.2-02，Minor）。 |
| IO4.1-02 completion | **已关闭** | `144-151` 增加 `RUNNING`：取消仅 `ENQUEUED→CANCELLED`，lane 执行副作用前 CAS `ENQUEUED→RUNNING`；已 RUNNING 时 timeout/cancel 失败转 `WAIT_RECLAIM` 等 DONE/心跳/fault，不再假定无副作用或提前复用；lane `RUNNING→DONE` store result release/wake/release ref，refcount 0 free、迟到 ack 按 generation/seq 丢弃。状态机闭合。 |
| IO4.1-03 RTCP ring | **部分关闭（1 Medium）** | `82-95` 已给动态 `rtcp_ring[cap]`（默认4，1..8）、每 leg ~9KB 预算/预留/失败释放、满 drop+DOWNGRADE_REQUIRED、quiesce 非阻塞 ack、remove 后延迟释放到 session drain/quarantine；但读端 acquire 序未写且文字为“session 读 tail 后写 tail”（应为读 head），且与 `157-164` drain 释放 data pool 不等待 session handle/ring 的规则冲突（见 IO4.2-01，Medium）。 |
| IO4.1-04 activity_query | **已关闭（附 Minor）** | `152-156` session 不再直接解引用 lane-owned `last_activity_ns`，改 `activity_query` 关键命令返回 `(slot,generation,valid,last_activity_ns)` completion，消除 slot 复用 UAF/ABA；lane fault/timeout 按 heartbeat 新旧重试/退避/挂机策略明确。小注：8 槽保留区在大量同步到期的重试/退避与 BUSY 处理语义可再明确（IO4.2-03，Minor）。 |
| IO4.1-05 有效 run | **已关闭** | `203-219` 恢复 `loadavg1_start <= max(2.0,0.25*nCPU)`、加 end `0.35*nCPU`（自身负载计入记录）；窗口去首尾 10ms、`actual_pps`/`peer_rx_forwarded_valid` 按 seq/time 窗口配对；`loss_ratio<=0.2%`、tx_errors=0、path/oracle/schema、lat_clipped=0；5+ 交错、IQR/median>10% 加跑至 n=9 否则换主机；10x 用 median baseline/new 同配置同分母且 both valid。门限与口径闭合。 |
| IO4.1-06 配置/floor | **已关闭（附 Minor）** | `185-189` 补 max-fds-per-lane=2048、key-ring=128、control-check-packets=64、coordinator-tick-ms=50、heartbeat-ms=10；“条件 burst”明确阶段 1 无自动 burst、仅 batch=1 或显式 >1 Linux recvmmsg，与 v4.1 §4 一致。残余：key-ring 范围 64..256 与保留区 96 冲突（IO4.2-02）。 |
| IO4.1-07 seqlock/wake | **已关闭** | `165-177` 全原子字段 seqlock（奇数 acq_rel→relaxed 字段→偶数 release；读者 v1 acquire/字段 relaxed/acquire fence/v2 校验重试）、唯一 pipe/eventfd 唤醒（producer fetch_or release+write，consumer drain→exchange acq_rel→drain→recheck→poll）、wake refcount session+lane/pair 与关闭顺序、无丢失唤醒论证成立；仅 refcount 内存序可在 pvt 头明确（Minor）。 |
| IO4.1-08 工具/报告/Stage1 门禁 | **已关闭（Gate 待执行）** | `201-252` 冻结 oracle 字段/退出码/valid 公式/floor 模型矩阵/schema/构建身份/lane_floor 修正与 Stage0 报告清理，`254-264` 把 harness/oracle/schema/runner 与 lane_floor 修正列为阶段 1 第 1 步、再实现核心；文档契约闭合，实际工具与数据仍须按 §5 落地后才能作为 10x 验收证据。 |

### 2. 残余/新增 finding

#### IO4.2-01 [Medium] RTCP ring 读端 acquire 语义未写明，且 drain 释放 data pool 与 per-leg ring 延迟释放存在生命周期冲突

- **证据**
  - `redesign-v4.2.md:87-95`：仅写“lane 写 `head`（release），session 读 `tail` 后写 `tail`（release）”；未明确 `head/tail` 为 `_Atomic`、session 在拷贝 ring 项前 `head.load(acquire)`、lane 写前 `tail.load(acquire)` 判断空/满（且“session 读 tail”应为读 head）。
  - `redesign-v4.2.md:93-95`：`remove 完成后 session 仍可读取 ring 中待处理事件（leg 内存延迟释放到 session drain/remove ack 或 quarantine 回收）`；但 `redesign-v4.2.md:157-164` 又说 drain 停止/join lane 后“等待命令 completion 结算后释放 data pool；**不等待 session handle 归零**”，之后 handle API 仅访问 registry 返回 `LANE_STOPPED`。若待处理 RTCP ring 位于 data pool/leg 内存内，drain 释放 pool 时 session 仍可能持有 ring 并读取其中事件，存在 UAF；若 ring 移出 pool 则需说明其归属/refcount 与释放点。
- **影响**：macOS arm64 平台缺少 acquire 可见性可能读到未发布/半写 RTCP 事件；drain 与慢消费 RTCP 事件并发可产生释放后读取（违反 ASAN/UAF 门禁）。
- **修复建议**：冻结 RTCP ring 精确 SPSC 序（`head/tail` `_Atomic uint32_t`；lane `head.store(release)`、session `head.load(acquire)` 后拷贝、`tail.store(release)`；lane 侧 `tail.load(acquire)` 判满/空；修正“读 tail”文字）；明确 ring 内存从 lane data pool 独立出来由 each-leg refcount/registry 持有，或 drain 在释放 pool 前等待所有 pending RTCP ring handle/ref 归零；补慢消费+drain+session 销毁并发 ASAN/TSAN 测试。

#### IO4.2-02 [Minor] `key-ring` 配置范围 64..256 与固定保留区 96 冲突

- **证据**：`redesign-v4.2.md:140-143` 写默认 `128`（范围 `64..256`），保留区 `quiesce/remove 24 + pair_add 16 + rtcp_generate_tx 16 + activity_query 8 + tx_ctl/reset_activity 32 = 96，spare 32`；若配置 64..95 则保留区总和 96 > 容量，静态断言/入队检查无法成立。
- **修复建议**：把范围下限改为 96/128 或按比例缩放/动态校验 `capacity >= sum(reserved)`，并在配置校验中拒绝非法值；补边界配置测试。

#### IO4.2-03 [Minor] `activity_query` 8 槽突发与 `media_plane_wake_t` refcount 内存序细节

- **证据**：`redesign-v4.2.md:140-143,152-156` 仅 8 槽 activity_query 保留；大 pair 数同时 media_timeout 到期/重试时可能持续 BUSY，虽要求 heartbeat 新鲜时重试/退避，但未明确 BUSY 时 deadline 重排/不误挂机与公平性；`175-177` wake refcount 最后 release 关闭 fd 未写 `fetch_sub(acq_rel)`/acquire 序。
- **修复建议**：明确 activity_query BUSY 时的退避/重排 deadline/不误挂机规则与批量到期压力测试；在 pvt 头冻结 wake refcount 原子序与 fd 关闭前序。

#### IO4.2-04 [Gate，非文档阻断] Stage1 harness/oracle/lane_floor 与 Stage0 报告实际改造尚未执行

- **证据**：`redesign-v4.2.md:242-252,254-264` 要求立即修正 lane_floor/报告并先落 Stage1 harness/oracle/schema/runner；当前仓库 `lane_floor.c`/`lane-floor.jsonl`/`stage0-linux-report.md` 仍是旧实现/旧表（旧 warmup 计数错位、下界桶、不可追溯行等）。
- **影响/建议**：文档契约已给出但不等于执行；按 §6 顺序作为阶段 1 第 1 步实际落地并复跑，未完成前不得用旧 floor 数据作 10x 结论或降档依据。

### 3. Verdict

**Verdict：ACCEPT WITH CHANGES**（IO4.1-01..08 中设计级阻断已基本收敛：Vyukov MPSC、completion RUNNING、activity_query、有效 run、seqlock/wake、配置/floor 文字均关闭；仍剩 **IO4.2-01 Medium** 的 RTCP ring acquire 序与 drain/data-pool/ring 生命周期冲突需补一行级契约/所有权说明后进入阶段 1；其余为 Minor/Gate，不改变 Owner 10x 不放宽不降档与继续优化 floor 口径。）

若将 IO4.2-01 视为实现前可立即修正的文档细节（不改架构），可视为“无 HIGH 阻断、带一处 Medium 待补”；但按严格“无 HIGH/MEDIUM 阻断才 ACCEPT”规则，本轮不给无条件 ACCEPT，先补 RTCP ring/drain 生命周期与 acquire 序即可 ACCEPT。

---

## 第四轮复核（v4.3）

复核对象：`redesign-v4.3.md`（只读；核对 IO4.2-01 及新增 HIGH/MEDIUM）。

### 1. IO4.2-01 闭合核对

- **RTCP ring 读端 acquire 序：已关闭。** `redesign-v4.3.md:20-29` 冻结精确
  SPSC 序：lane 先写 `slot[head%cap]` payload，再 `head.store(head+1, release)`；
  session `h=head.load(acquire)` 判空、读 `slot[tail%cap]`（release/acquire 保证
  可见）、拷贝本地后 `tail.store(tail+1, release)`；lane 判满用本地 head 与
  `tail.load(acquire)`（`head-tail>=cap`）；session 不写 head、lane 不读 tail
  内容除满判定；满计数+可靠 fault bit；quiesce 后 lane 停写、session 按序 drain。
  读取端可见性与覆写互斥闭合。
- **drain/leg 释放生命周期：已关闭。** `redesign-v4.3.md:8-19,30-31`：每 leg
  `media_plane_leg_t` 独立 refcount（lane active 1 + A/B session handle 各 1），
  ring/快照/路由/统计随 leg 分配；quiesce/remove ack 时 lane 移出 poll、
  `active=false`、释放 lane active 引用但不释放 leg/ring；session 持有 handle leg ref
  可安全读 ring/drain，最后一个 ref 归零才释放独立 leg slab/malloc 中的 leg/ring
  （不依赖已释放的 lane 全局 data pool，后者仅容纳非引用计数 buffer）；drain 不等待
  session handle 归零只释放非 refcounted pool；session 永不 release 时保留并告警，
  不 UAF；pair_add 失败逆序回滚无泄漏。与 v4.2 §4 drain 规则不再冲突。

### 2. 新增项检查

- coordinator fencing/heartbeat 分离（`33-44`）属架构/并发修正，未引入 I/O 性能
  契约矛盾；`coordinator_heartbeat_ns` 与 `coordinator_token` 分离、旧 token
  拒绝与心跳刷新校验逻辑自洽。
- 残余仅为实现细节级小注（非 HIGH/MEDIUM）：leg refcount 的 `fetch_add/sub`
  acquire/release 序、`active` 字段原子序与 ring 满判定时间戳可在 pvt 头实现时明确；
  v4.2 遗留 IO4.2-02 key-ring 范围 64..256 vs 保留区 96、IO4.2-03 activity_query
  8 槽突发/BUSY 退避、IO4.2-04 Stage1 harness/lane_floor/报告落地仍按 Minor/Gate 跟踪。

### 3. Verdict

**Verdict：ACCEPT**

IO4.2-01（RTCP ring acquire 序与 drain/leg 释放生命周期）已关闭，未发现新
HIGH/MEDIUM 阻断；可按 v4.2/v4.3 顺序进入阶段 1（先落地 Stage1 harness/oracle/
schema/runner 与 lane_floor 修正，再实现核心数据面），Owner 10x 不放宽、不降档、
floor 继续按实测差距优化口径不变。
