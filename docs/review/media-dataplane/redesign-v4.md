# FreeSWITCH 事件循环媒体数据面 Redesign v4（第三轮聚焦复审残余收敛稿）

状态：按第三轮聚焦复审（R-01..R-10、V3-01..V3-07、R3-01..R3-06、G1..G6、
I-1..I-6、B-1..B-7 等）收敛契约；待第四轮聚焦复审。未实现核心媒体代码，未提交、
未 push。日期：2026-12-15。基线：`831329c032`。

优先级：**v4 > v3 > v2**；v2 的 I/O 细节契约（batch=1 默认、Linux 条件 recvmmsg、
macOS level-triggered 单包读取不每包 EAGAIN、send 不做跨 fd 合并、lane 热路径
零锁/零每包分配/包池固定）在本文件 §8 显式继承，不再遗漏。Stage 0 数据见
`stage0-report.md` / `stage0-data/`（macOS）与 `stage0-linux-report.md` /
`stage0-data-linux/`（Linux 172；Zig 构建库 + parity 26/26 PASS）。

## 1. 首期范围、唯一决策、配置与重入（冻结）

### 1.1 首期范围（不变项）

- 首期 fast relay **只覆盖 `CF_PROXY_MEDIA` 同 codec relay（PCMU/PCMA）**，普通
  non-proxy bridge 固定 legacy；normal ticking/notick 仅作基线/阶段 2 候选。
- RTP 参考模型：**仅 RTP 包改写语义**以真实 proxy_media legacy 分支为唯一 oracle
  （见 §3）；RTCP 语义见 §4（有意协议修正，不再是 proxy legacy 缺陷的复制）。
- 独立非 RTCP-MUX RTCP 可关闭或启用：关闭时无 RTCP socket；启用时 lane poll
  `rtcp_sock_input`、会话按 deadline 生成 SR/RR 经关键 `tx_ctl` 由 lane 发送。
  RTCP-MUX/RTCP passthru/`fire_rtcp_events`/AVPF/RTCP-on-RTP 首期排除。
- DTMF/CN 首期强制排除：`te/recv_te`、telephone-event 协商、`cng_pt`/AUTO_CNG、
  带内 DTMF、DTMF 注入/回调/`bridge_filter_dtmf` 需求全部 legacy。
- 仅同地址族、`sock_input == sock_output` 别名 fd；混合地址族/独立 RTP 输出 fd
  legacy。**只允许同 lane pair**；跨 lane、leg 已在其他 lane 活跃、活跃迁移均
  legacy（同 lane 限制同时写入本表与 §2 eligibility）。
- answered 且 bridge 已建立、lead frames/media ack/`switch_ivr_bridge_display` 完成、
  callstate `CCS_ACTIVE` 后才允许发起进入 FAST_RELAY 握手。

### 1.2 运行期降级与重入（R-02 冻结）

- 首期 **任何运行期降级后本 call 永久 legacy（`LEGACY_PERMANENT`），不再重入
  FAST_RELAY**；`pair rebuild` 不提供首期 API（留阶段 2 另评审）。触发包括
  re-INVITE/PT/codec/ptime/地址族/端口变化、hold/pause/mute、transfer/rebridge、
  hangup、媒体 bug/录音增删、telephony_event/cng_pt、set_remote_address、DTMF/播放
  注入、channel flag/message/state 影响媒体、RTCP 设置变化。
- 唯一例外是首次进入前的 AUTOADJ 初始等待：建桥时 `SWITCH_RTP_FLAG_AUTOADJ` 仍在
  且未显式关闭时，本 call 处于 `LEGACY_BRIDGE_AUTOADJ_WAIT`；在 legacy 读路径收到
  首个源地址确认且标志清除后重新评估 eligibility **一次**并尝试首次握手；超时未确认
  则本 call 维持 legacy；一旦进入 FAST_RELAY 后任何降级都按永久 legacy。
- 降级原因码写入 leg/pair 统计（`downgrade_reason`），churn 测试断言无重入、无
  half-relay。

### 1.3 配置项、默认值与范围（R-10 / I-6 / N-4 冻结）

| 配置 | 默认 | 范围/语义 |
|---|---|---|
| `rtp-dataplane` | `off` | `off`/`proxy`/`auto`；阶段 1 `auto` 等价 `proxy`（普通 bridge 不可进入），其它值按 `off` 并告警；初始化后热改只影响新 call |
| `rtp-dataplane-threads` | `1` | `auto`（阶段 1 解析为 1）或 1..64；lane 数初始化后不可热改 |
| `rtp-dataplane-max-legs-per-lane` | `1024` | 64..8192 legs（含 RTCP fd 计入预算；预算满 pair 整体 legacy，不拆对） |
| `rtp-dataplane-batch` | `1` | 1..32，仅 Linux 且仅按 **per-fd** burst 检测或显式 >1 时用 `recvmmsg`；默认 50pps/腿 batch=1 |
| `rtp-dataplane-max-events` | `256` | 64..1024，epoll_wait/kevent 事件数组容量 |
| `rtp-dataplane-control-timeout-ms` | `50` | 10..200；handoff/quiesce/coordinator ack 硬超时 |
| `rtp-dataplane-heartbeat-ms` | `50` | 10..500；lane 每轮 poll 边界更新 heartbeart epoch |
| `rtp-dataplane-fault-timeout-ms` | `500` | 100..5000；连续无心跳达到此值判定 lane fault |
| `rtp-dataplane-batch-pool` | `256` | 每 lane 共享 RX/RX0 包池与 RTCP 事件缓冲数；耗尽丢弃计数并有界告警 |
| `rtp-dataplane-rtcp-ring` | 每 leg 4 事件（共享池 256×2048B） | RTCP 有界高优先级队列；溢出按 §4 必达降级 |

- `rtp-dataplane` 启用时若 `rtp-pump-threads>0`：拒绝启用（有效 `off`，ERROR 日志），
  不改变旧 pump 配置；reload 只允许改新 call 生效的字段（队列容量/timeout 上限等
  可热改项列在实现文档），不可热改项尝试修改时回滚旧值并记录。
- 平台支持矩阵：Linux（epoll）+ macOS（kqueue）为支持目标；编译期
  `SWITCH_MEDIA_PLANE_SUPPORTED` 在其它平台为 0（始终 legacy）。`MSG_DONTWAIT` 不可用
  或非 64 位平台不进入 fast path（不使用 `#define MSG_DONTWAIT 0` 造成阻塞发送）。

## 2. Eligibility 完整谓词（R-04 / V3-06 冻结）

`switch_media_plane_eligible()` 默认 deny；所有条件必须同时满足，并逐项有负向测试：

1. **核心路径**：`CF_PROXY_MEDIA` 与 `SWITCH_RTP_FLAG_PROXY_MEDIA` 均已置位；非
   `CF_PROXY_MODE`/bypass；endpoint 必须走核心 media+真实 `switch_rtp_t`
   （首期允许 core-media RTP endpoint 白名单：mod_sofia；基准测试 endpoint 仅以
   显式 test-only 注册且不得在生产配置启用）；无自定义 `io_routines` 绕过、
   `switch_core_session_passthru()` 为 false；`event_hooks.read_frame == NULL &&
   event_hooks.write_frame == NULL`；无 `CF_JITTERBUFFER`/`CF_JITTERBUFFER_PLC`/
   `CF_CNG_PLC`，`rtp_session->jb == NULL && vb == NULL`。
2. **codec/帧长/PT**：PCMU/PCMA 同 PT 白名单，固定 ptime/帧长（20ms=160B；其它
   ptime 需先冻结表并测试，首期仅 20ms），`cur_payload_map/pt/recv_pt/read_impl`
   一致，无转码/多流；`smode/rmode` 必须为双向 `SENDRECV`，`sendonly/recvonly/
   inactive` 一律 legacy。
3. **RTP 标志/状态**：拒绝 `SWITCH_RTP_FLAG_USE_TIMER`（proxy legacy 本身无 timer）、
   `RTCP_MUX`、`RTCP_PASSTHRU`、`VAD`、`DETECT_SSRC`、`BYTESWAP`、`RAW_WRITE`、
   `AUTOFLUSH`、`STICKY_FLUSH`、`NACK`、`MUTE`、`GOOGLEHACK`、`PASS_RFC2833`、
   `BUGGY_2833`、`AUTO_CNG`、`UDPTL`、`VIDEO`、`TEXT`、`RTCP_AUTOADJ`、
   `SECURE/SECURE_SEND/SECURE_RECV`、`FLUSH`（运行期见触发）、`ENABLE_RTCP` 按
   下条处理；`rtp_bugs` 必须为 0（无自定义 bug flags）；无 `ICE/STUN/DTLS/SRTP`
   （crypto 为 `CRYPTO_INVALID`，无 `CF_SECURE`）。
4. **RTCP**：若 `SWITCH_RTP_FLAG_ENABLE_RTCP` 未设置，允许无 RTCP；若设置：要求
   `rtcp_sock_input != NULL && rtcp_sock_input != sock_input`、
   `rtcp_sock_output != NULL && rtcp_sock_output != sock_output && != sock_input`；
   `rtcp_sock_input` 与 `rtcp_sock_output` 可同一对象（RTCP 自身别名）或不同对象，
   均按 §4/§6 登记；`rtcp_interval > 0`；禁止 `fire_rtcp_events`/AVPF/RTCP-MUX/
   passthru；`rtcp_from_addr`/remote 地址族与 RTP 一致。
5. **DTMF/CN/业务路径**：`te/recv_te == 0`、`cng_pt == 0`、无带内 DTMF 检测/注入、
   无 `CF_ACCEPT_CNG`、无 `bridge_filter_dtmf`、`input_callback`、
   `bridge_generate_comfort_noise`、`bridge_pre_execute_app`、`exec_after_bridge`、
   `transfer_after_bridge`、`bypass_media_after_bridge`、`execute_on_media_timeout`、
   `execute_on_audio_change`、`rtp_rewrite_timestamps`、`rtp_pass_codecs_on_reinvite`；
   无 `CF_HOLD`/`CF_HOLD_ON_BRIDGE`/`CF_LEG_HOLDING`/`CF_SUSPEND`/`CF_AUDIO_PAUSE_*`/
   `CF_BRIDGE_NOWRITE`、无 early media、无未 answered、`track_duration == 0`
   （`SESSION_HEARTBEAT`/`read_frame_count` 依赖者 legacy）、callstate 已 `CCS_ACTIVE`。
6. **bug/录音/tap**：`session->bugs == NULL`，无 `SSF_MEDIA_BUG_TAP_ONLY`，无会议/IVR/
   放音/录音/检测/注入；任何 bug 增删或媒体 API 变更按 §6.6 先 quiesce。
7. **AUTOADJ**：`SCMF_DISABLE_RTP_AUTOADJ`/`disable_rtp_auto_adjust` 为真且
   `AUTOADJ` 未置位，或按 §1.2 进入 `LEGACY_BRIDGE_AUTOADJ_WAIT` 并在首包源确认后
   清除；未清前永不 `pair_add`。
8. **超时/队列/拓扑**：`max_missed_packets == 0`（>0 legacy，见 §5）；无旧 pump；
   `sock_input == sock_output` 同地址族、无活跃别处、同 lane 容量预留、RTCP fd 独立
   校验通过。
9. **最终冻结**：A coordinator 在 `WAIT_CONTROL_READY` 后持有 pair coordinator 锁
   重新取 eligibility 快照（通道/引擎/rtp 字段），lane 在 `pair_add` 事务中再校验
   注册句柄/fd/family/generation/不可变快照；任何字段变化或校验失败整体拒绝，
   不发生 half-relay。所有 runtime 触发经 coordinator 串行（见 §6）。

## 3. RTP 头改写、运行时校验与发送失败（V3-06 / R-08 冻结）

RTP 合法/非法包分类与动作如下（所有 drop 均计数、限速日志，不作为 RTCP 字节）：

| 分类 | 判定 | 动作 |
|---|---|---|
| 截断/超长 | `recvmsg` 返回 `MSG_TRUNC` 或 len > 2048 | 计数 `oversize_drops`，丢弃，不 downgrade |
| 短包/零长 | len < 12 或 0 | 计数 `short_drops`，丢弃 |
| version 非 2 | 头部 version != 2 | `bad_version++`，丢弃 |
| CC/X/P | 任一非 0 | `bad_ccxp++`，丢弃（安全边界，与 legacy proxy 畸形透传有意差异） |
| 源地址/端口不符 | 源 sockaddr 与锁定 peer 不一致（按实际 family 长度比较，非 128B 清零） | `source_drops++`，丢弃 |
| PT 意外 | 合法 RTP，PT 不在协商白名单（`recv_te/cng_pt` 已在 eligibility 排除） | `bad_pt++` 丢弃；同 leg 100ms 窗口内累计 ≥3 包触发 pair 降级（单/双 stray 包不降级），防单包 DoS |
| payload 帧长不符 | 合法 RTP/PT 但 payload len != 期望帧长 | `bad_frame_len++`，丢弃并**立即触发 pair 降级 `PAYLOAD_LEN`**（不再永久静默丢包；降级后后续流由 legacy 处理） |
| 输入 SSRC 变化 | 合法包，SSRC 与上包不同 | 不降级；输出 SSRC 固定；`input_ssrc_changes++`；timestamp 仍原样保留（与 legacy proxy 输出一致） |
| 合法转发 | 上述全部通过 | 原地改写 12B 头并按 §2 映射 |

- **PT/帧长/SSRC/marker/ts/seq 映射表**（与 legacy proxy 逐包 oracle）：
  - version 保持 2；CC/X/P 首期恒 0；payload 不拷贝/不改写（零拷贝原地改头）；
    PT 保持协商值；marker 原样保留；timestamp 原样保留（不做 ts 重算/偏移）；
  - 输出 SSRC 固定为每方向选定 SSRC；输出 seq 每方向独立 16-bit，**发送前递增**
    （`seq++` 后 `sendto`），`sendto` 失败不回滚、丢弃不额外造 gap；
  - 输入 SSRC 改变不改变输出 SSRC；丢弃/畸形包不消耗输出 seq。
- **发送语义**：同 lane 直接 `sendto(MSG_DONTWAIT)`，socket 不改 blocking 选项；
  `EAGAIN/ENOBUFS/EINTR` 不阻塞、不重试、计 `tx_drops`，seq 已按上条消费；不虚增
  `tx_packets/octet_count`；错误限速日志。**有意差异（R-08）**：legacy proxy 阻塞
  `sendto` 会阻塞/重试；首期接受非阻塞丢弃并以失败注入 oracle 断言：seq 已递增、
  `tx_drops++`、成功统计不增、下一包 seq 连续。
- **quiesce 丢弃规则**：lane 单线程；quiesce 在当前 poll 批/命令边界处理，停止
  新 RX/TX；`recvmmsg` 已读入但尚未改头的批量残余直接丢弃，**不消耗 seq/不改统计
  成功计数**，计 `quiesce_drops`；已开始改头/发送的单包由 lane 完成发送后再 ack。
  因此 quiesce 强制停止本身不制造 seq gap（真实 `sendto` 失败才会按上条消费 seq）。
- **datagram 缓冲**：lane 固定 2048B 池；`recvmsg` 使用 `MSG_TRUNC` 检测超长；
  源地址存 family 大小联合体（AF_INET 16B/AF_INET6 28B）并校验 `msg_namelen`；
  `recvmmsg` 仅在启用时逐条校验 `msg_len`/`msg_flags & MSG_TRUNC`/error 并按
  `rtp-dataplane-batch` 上限处理，不 loop 到 EAGAIN。

## 4. RTCP：有意协议修正、事件、队列与校验（V3-01 / R-05 / R3-04 / R3-05）

### 4.1 参考模型冻结（解决 V3-01 冲突）

- **RTP 包映射**仍唯一以 proxy_media legacy 为 oracle。
- **RTCP 明确为有意协议修正/偏离 legacy proxy 的缺陷行为**：legacy proxy 写分支
  不更新 `last_write_ts`/`sent_pkt_count`、无 RTP timer 导致 `rtcp_stats` 不推进、
  永远走 RR 分支；fast path **不复制这些缺陷**。RTCP oracle = RFC3550 字段关系 +
  确定性 stats 快照 + legacy normal bridge 的 `RECV_RTCP_MESSAGE`/`rtcp_frame`
  事件语义对照；另记录 RTCP-enabled proxy legacy 行为作为“已知偏差参考”，不要求
  数值相等。
- **SR**：仅当该方向 `successful_sent_packet_count > 0` 时发送 SR，否则 RR（与
  legacy `!sent_pkt_count` 判断一致但计数按 fast 实际成功发送维护）。字段：
  `ssrc = 输出 SSRC`；`ntp = 当前 wall clock 转换`；`rtp_ts = 最后成功发送 RTP 包
  的 wire timestamp`；`packet_count = 成功 sendto 的 RTP 包数（每流起始计数）`；
  `octet_count = 成功 sendto 的 payload 字节数`；RR report block 按 lane 入向统计
  生成（下述 RR 统计）。`tx_ctl` 发送成功才计入 `rtcp` 发送统计；失败不阻塞、计数
  限速日志。
- **RR 统计**：lane 对原始入向头按 peer SSRC/seq 维护 `extended_max_seq/cycles/
  base_seq/expected/recv/lost/fraction` 与 interarrival jitter（到达时间用单调时钟
  换算到 RTP timestamp 单位，明确不同于 legacy `timer.samplecount` 缺陷，纳入
  RFC 对照）；按 `rtcp_interval` 重置 period 字段；`last_recv_lsr_local/peer` 在
  收到合法 SR 时更新。`stats.rtcp` 的写者是 lane，session 只读版本化快照。
- **接收/发送事件**：
  - `SWITCH_EVENT_RECV_RTCP_MESSAGE`：首期 fast 必须按 legacy 语义产生（该事件在
    legacy `switch_core_media_read_frame` 无条件由收到的 RTCP 触发，与
    `fire_rtcp_events` 无关）。lane poll RTCP fd 读合法包，用纯解析辅助产出
    `switch_rtcp_frame_t` 值拷贝 + 原始字节 + 接收时 `Last-RTP-Timestamp/RTP-Rate`
    快照，入 §4.2 队列；session 消费时按 legacy 相同字段名/格式 fire 事件。
  - `SWITCH_EVENT_SEND_RTCP_MESSAGE`：由 `fire_rtcp_events` 控制，首期 eligibility
    排除该变量，故不产生（与 legacy 未设置时一致）。
  - RTCP BYE 不触发挂机动作（保持 legacy）；RTCP 源地址校验与 RTP 同族锁定；非法
    RTCP 丢弃计数，不触发 downgrade（除队列溢出）。
- **所有权**：`rtcp_sock_input`/`rtcp_sock_output`/`rtcp_from_addr`/`rtcp_frame`/
  `stats.rtcp`/`rtcp_interval`/`rtcp_last_sent` 全部纳入 §8 ownership 表；lane
  独占写，session 通过快照读取；session 生成 RTCP 包通过关键 `tx_ctl` 命令交给
  lane，lane 校验包长/RTCP header/type/generation/目标 fd 后发送。

### 4.2 RTCP 队列与必达降级（R3-04）

- 每 leg RTCP 队列容量 4（高优先级，配置范围 1..32）；每 lane 共享 RTCP 事件缓冲池
  256 项 × 2048B（配置范围 64..1024）；每条事件值拷贝：`(slot, generation)`、
  实际 family 长度源码 sockaddr、原始 RTCP 字节（<=2048，超长按 `MSG_TRUNC` 丢弃
  计数）、长度、解析后的 `rtcp_frame` 字段、`last_rtp_ts/rate`；无裸指针。
- 溢出（leg 队列或 lane 池满）：`rtcp_event_drops++`，并在 leg/pair 持久状态置
  `DOWNGRADE_REQUIRED` bit（`_Atomic uint32_t`）+ 原因 `RTCP_QUEUE_OVERFLOW`；该
  bit 通过**不可溢出的可靠通道**通知：per-session `_Atomic reliable_fault_bits`
  + eventfd/pipe 唤醒（与丢失唤醒协议见 §8），并同时出现在每次关键命令 completion
  与心跳快照中。coordinator 观察到后发起 `pair_quiesce`（LEGACY_PERMANENT）；即使
  唤醒丢失，下一次 deadline/命令也必读到。溢出前已入队事件仍按 FIFO 交付；溢出后
  告警限速。测试：灌满 leg 队列与 lane 池，断言必达降级、无死锁、无静默丢失。

## 5. 超时、last_activity、统计快照与挂机 schema（R-06 / V3-04 冻结）

### 5.1 超时算法

- **`max_missed_packets`**：首期 eligibility 要求 `max_missed_packets == 0`；配置 >0
  的通道走 legacy（不尝试在无逐包 read 循环下仿造 legacy read-timeout 计数）。
- **`media_timeout`**（>0 时）：lane 维护 `last_activity_ns`（单调纳秒），更新事件：
  - 合法 RTP：源锁定、version==2、CC/X/P==0、PT 合法、帧长合法、未因 quiesce 丢弃
    ——到达即更新（无论 sendto 是否成功）；
  - 合法 RTCP：RTCP fd 收到且长度/version/RTCP 解析/源锁定通过——更新；
  - 会话调用 `switch_rtp_reset_media_timer()` 经 `reset_activity` 关键命令——清零并
    更新为当前时间（记录 epoch）；
  - 非法包/源伪造/截断/坏 PT/坏帧长/未知 proto 一律**不更新**（这是相对 legacy
    `read_rtp_packet` 在源校验/PT 校验前就对任意非零字节更新 `last_media` 的**有意
    安全差异**，单列 oracle：伪造/畸形风暴在 fast 不续命，legacy 会续命；合法流
    停止时两者都触发超时）。
- **判断**：session 的 deadline scheduler 记录 `deadline_ns = last_activity_ns +
  media_timeout*1e6`；到期时读 lane 快照确认 `now - last_activity_ns >=
  media_timeout*1e6`（用 `>` 与 legacy `check_timeout` 对齐，且以 snapshot 最新值
  为准），触发 `switch_channel_execute_on(channel, "execute_on_media_timeout")`
  （eligibility 已排除该变量，通常 no-op）并
  `switch_channel_hangup(channel, SWITCH_CAUSE_MEDIA_TIMEOUT)`。
- **最大检查延迟**：deadline 调度线程/每会话等待必须保证在系统正常负载下超时检查
  延迟 ≤10ms（测试用假时钟 + 真实计时断言）；lane 心跳/快照更新周期 ≤10ms。
- 无 `media_timeout` 且无其他 deadline 时，会话不注册周期 tick（保持 Stage0
  notimer/proxy 空载水平）。

### 5.2 挂机/错误映射

| 事件 | fast 动作 | 挂机原因/返回 | oracle |
|---|---|---|---|
| `media_timeout` 到期 | execute_on_media_timeout + hangup | `SWITCH_CAUSE_MEDIA_TIMEOUT` | 假时钟/真时钟时间 ±10ms |
| `max_missed_packets >0` | 不 eligible | legacy `-2`/原行为 | 负向 eligibility 断言 |
| RTP/RTCP socket 致命 error（POLLERR/EBADF/不可恢复 recv 错误） | 停止 pair、标记 fault、session 走 legacy hangup 流程 | 与 legacy 注入同 cause（不新增自定义 cause） | 注入 socket error 对比 |
| SRTP/DTLS/ICE 错误 | 不 eligible（legacy） | legacy | 负向 eligibility |
| hangup/transfer/rebridge/re-INVITE | coordinator `LEGACY_PERMANENT` quiesce 后走 legacy 结束流程 | 与原 channel hangup 相同 | churn/事件顺序 |
| lane fault/quarantine（R3-02） | 媒体停止，session 不 close/free，直接 channel hangup | 原 hangup cause；无 lane 依赖 | 故障注入 |
| RTCP 队列溢出 | 必达 `DOWNGRADE_REQUIRED` → quiesce → `LEGACY_PERMANENT` | 不挂机（仅降级） | 溢出注入 |

### 5.3 统计快照 schema（seqlock 发布，lane 单写者）

- 快照版本/epoch/`slot+generation`；`inbound`/`outbound` 的 `switch_rtp_numbers_t`
  全字段：`raw_bytes/media_bytes/packet_count/period_packet_count/media_packet_count/
  skip_packet_count/jb_packet_count/dtmf_packet_count/cng_packet_count/
  flush_packet_count/largest_jb_size`、`last_proc_time/jitter_n/jitter_add/
  jitter_addsq/variance/min_variance/max_variance/std_deviation`、`lossrate/
  burstrate/mean_interval/loss[]/last_loss/recved/last_processed_seq/flaws/
  last_flaw/R/mos/error_log`；`rtcp` 全字段（`packet_count/octet_count/peer_ssrc/
  last_rpt_ts/ssrc/csrc/last_pkt_tsdiff/inter_jitter/last_rpt_ext_seq/last_rpt_cycle/
  period_pkt_count/pkt_count/sent_pkt_count/rtcp_rtp_count/high_ext_seq_recv/cycle/
  bad_seq/base_seq/cum_lost/last_recv_lsr_local/last_recv_lsr_peer/init`）；
  `read_count`、`last_rx_ns/last_tx_ns/last_activity_ns`、`tx_drops/quiesce_drops/
  bad_*_drops/source_drops/rtcp_event_drops/input_ssrc_changes`、`downgrade_reason`。
- `error_log` 用 lane 预分配有界 ring（默认 8 个 `error_period`）保存最近周期，快照
  值拷贝；不 per-packet malloc。
- `jitter/variance/loss/burst/MOS/check_jitter` 使用从 legacy 抽出的**无锁纯函数**，
  输入为 lane 本地状态/快照，输出逐字段对照 legacy golden；`do_mos` 只在 session
  读副本上计算并返回调用者，不写 lane-owned shared stats。
- 快照发布：不每包发布；lane 在控制命令边界（RTCP 请求/stats 请求/quiesce/每
  10ms deadline/心跳）把汇总复制进 seqlock 双缓冲；session 读取重试直到版本稳定
  （最多 4 次后重读，永不读半更新字段）。

## 6. Handoff、pair 协调、所有权、内存序与故障隔离（R-01/R-07/R3-01/R3-02/R3-03/V3-05）

### 6.1 状态机与双线程切换握手（R-01 冻结）

pair 状态（由 A coordinator 持有并串行，lane 内保存对应 pair token 状态）：
`LEGACY_BRIDGE` → `WAIT_CONTROL_PAUSED` → `WAIT_CONTROL_READY` →
`PAIR_ADD_PENDING` → `FAST_RELAY` → `QUIESCING_FAST` → `LEGACY_PERMANENT`
（以及 `LANE_FAULT_QUARANTINED`、`CLOSING`）。

1. **进入 gate**：A bridge 线程确认 §1.1 条件 + §2 eligibility（含 CCS_ACTIVE/lead
   frames/media ack/display）；持 coordinator 锁进入 `WAIT_CONTROL_PAUSED`，向 B
   发送 `PAUSE_MEDIA(token)`（channel message/协调事件 + session control wake），
   A 自身退出 `read_frame/write_frame` 调用（当前帧处理完后不再调用），进入
   `WAIT_CONTROL_READY` 等待 B ack，超时 `control-timeout-ms`。
2. **B 暂停确认**：B 的 session 线程在 wake hook 中被唤醒（若阻塞在 legacy
   `switch_core_session_read_frame` 的 poll/cond，wait 必须接入控制 eventfd/
   wake_session_thread 使 read 返回 BREAK），完成当前帧后不再调用 read/write，
   回复 `PAUSED_ACK(token)` 并进入 `WAIT_CONTROL_READY` 等待；B 在任何时刻不得在
   未收到 `FAST_ENTER(token)` 前回到 legacy read/write。
3. **pair_add**：A 收到 B ack 后在 coordinator 锁下重做最终 eligibility 快照，向
   lane 发关键命令 `pair_add(pair_token, legA_handle, legB_handle, genA, genB,
   immutable_cfg_snapshot, eligibility_snapshot)`；lane 在邮箱边界原子校验双方
   句柄/fd/同族/容量/RTCP fd 规则/不可变字段（选一条 lane，两条腿一起注册或一起
   拒绝），成功写 ack 并开始 poll；A 收到 ack 后状态转 `FAST_RELAY` 并向 B 发
   `FAST_ENTER(token)`，双方 session 线程进入控制等待（§7）。B 在收到 enter 前已暂停
   read/write，故不存在双读者。
4. **失败/超时回滚**：B ack 超时 → 状态回 `LEGACY_PERMANENT`（原因
   `HANDOFF_TIMEOUT`/`PAUSE_NACK`），A 发 `RESUME_LEGACY` 使 B 恢复 legacy bridge
   （或挂机）；`pair_add` 拒绝/超时 → 若 lane 正常返回错误，双方回 `LEGACY_PERMANENT`
   并 `RESUME_LEGACY`；若 lane 无响应/超时 → 进入 §6.4 quarantine，禁止 close/free，
   session 直接挂机。不会出现 A fast/B legacy 的 half-relay。
5. **coordinator 生命周期**：coordinator 对象属于 A 的 bridge 控制上下文（带
   `pair_token`、epoch、owner），B 通过 `coord_request` 消息请求 A 串行执行
   transfer/hangup/降级；A 挂机/异常退出时，在退出路径同步发起 `pair_quiesce/remove`
   （超时按 §6.4）；若 A 线程消失且 coordinator lease 超时（`control-timeout-ms`），
   B 成为 acting coordinator：lane 健康时 B 用同一 `pair_token` 发幂等
   `pair_quiesce/remove` 完成拆除；lane 故障时 B 进 quarantine 并直接 channel
   hangup。双方同时挂机/请求 remove：pair token 幂等，lane 对第二个请求返回
   `ALREADY_QUIESCED/REMOVED`，双方都完成挂机，不得互相等待。
6. **quiesce 顺序**：`pair_quiesce`/`remove` 处理顺序：先完成当前正在处理的单包/
   当前结果批中已声明要完成的操作（见 §3），停止新 RX 派发/停止 TX，按 §3 丢弃规则
   处理未发残余，发布最终快照，ack；超时 `control-timeout-ms` 强制停止：丢弃未发
   残余（不计 seq），仍发布快照并 ack。session 收到 ack 后才恢复 legacy 读写或
   close/replace fd。快照回交完整字段：输出 SSRC、下一 seq/最后 seq、last_write_ts
   （最后发送 timestamp）、last_rtp_hdr、last_media/last_activity、RTP/RTCP stats
   全字段、RTCP peer_ssrc/period/cum/base/high_ext_seq/last_recv_lsr/sent_pkt_count/
   rtcp_last_sent、src/remote addr、generation；legacy 应用后下一包 seq/SSRC 与
   快照连续（首包验证无跳变/无重复）。

### 6.2 反向握手与 quiesce 失败

- 反向退出仍由 A coordinator 发起，流程与进入对称：A 在 coordinator 锁下决定降级，
  向 B 发 `QUIESCE_REQUEST`，双方停止调用 legacy? 快路径下双方本来就在 §7 控制等待，
  不读 media；lane quiesce ack 后 A 发 `LEGACY_RESUME` 给 B，双方进入 legacy bridge；
  若任一 ack/超时按 §6.4。

### 6.3 媒体 bug/录音 quiesce 顺序（R-07）

- `switch_core_media_bug_add`（及 pause/resume/remove/flush/swap）入口：若目标
  session 处于 FAST_RELAY/QUIESCING，先在**不持有 `bug_rwlock`/会话锁**的情况下
  通过 coordinator 发起同步 quiesce 并等待 ack（超时按 §6.4）；quiesce 成功且双方
  恢复 legacy bridge 后才执行 `SWITCH_ABC_TYPE_INIT` 回调、挂链；若 quiesce/入队
  失败或超时，返回错误且**不执行 INIT、不挂链**（已分配资源回滚）。remove/pause/
  resume/flush 同理先降级再操作；禁止持 `bug_rwlock`/channel lock 等待 lane
  completion（锁顺序固定：不持锁等待 lane；必要快照只在锁内短暂复制）。测试覆盖
  INIT 并发新增/删除/失败回滚/首帧监听。

### 6.4 故障隔离与 QUARANTINE（R3-02 冻结）

- 任何关键命令（pair_add/quiesce/remove/tx_ctl）入队失败、session 等待 ack 超时、
  heartbeat 超时或 lane 显式 fault：若 leg 仍 LANE_OWNED，session **禁止** close/
  replace/free fd、slot、leg/route、`switch_rtp_t` 或复用 handle；进入
  `LANE_FAULT_QUARANTINED`，把 pair/leg/rtp 引用移交 quarantine registry（引用计数
  由 lane/quarantine 持有；fd 不关闭；session destroy 只丢 session 侧引用，相关
  对象延迟释放），设置持久 `FAULT_QUARANTINED` reason 与告警（限速一次），并立即
  通过不依赖 lane 的 channel hangup/状态机完成挂机（media 停止/不再读写 socket）。
- Supervisor（非 lane 线程）监控每 lane `heartbeat_epoch`（每 poll 边界更新，即使
  flood 下每轮至多 `max-events`+控制命令保证心跳）；超过 `fault-timeout-ms` 标记
  lane fault、停止该 lane 新 `pair_add`、向相关 session 置可靠 fault bit 并唤醒；
  session 收到后走上述 quarantine/hangup。Supervisor 尝试请求 lane drain/停止并
  join；只有确认 lane 线程已停止或显式释放 ack 后，quarantine registry 才可关闭
  fd、释放 leg/route/rtp 引用（回收失败则保留至进程退出并有上限告警，禁止 UAF/
  stale fd）。lane 迟到 ack 只可用于回收，不可复活已 quarantine 的 pair。
- 初始化/关闭状态机：`UNINIT -> INIT -> RUNNING -> DRAINING -> STOPPED`；
  部分初始化失败逆序清理；`DRAINING` 禁止新 pair_add，通知所有活跃 pair quiesce，
  超时转 quarantine，lane join 后释放 pool；迟到 session handle 返回
  `LANE_STOPPED`；运维 drain API（CLI/event_socket）幂等并有统计/告警。reload 只
  影响新 call，不能销毁/重启运行中 lane（需显式 drain）。

### 6.5 事件 token / slot 生命周期（R3-01 冻结）

- epoll `data.u64` / kqueue `udata`（64-bit 平台）编码
  `token = ((uint64_t)generation << 32) | slot_index`；lane 的 slot 表含
  `_Atomic uint32_t state`（FREE/RESERVED/ACTIVE/RETIRED/QUARANTINE）与
  `_Atomic uint32_t generation`；事件处理必须 `slot < MAX_SLOTS`、state==ACTIVE、
  event.generation == slot.generation 全部成立才解引用，否则
  `stale_event_drops++` 丢弃。**不允许只存 32-bit slot 无 generation 的方案**。
- 复用/ retire 顺序：每轮 lane loop 固定顺序：①`poll_wait` 取事件数组；
  ②处理全部数据事件（token 校验/收包/路由，含每 fd 包上限）；③处理当前批结束时
  的关键控制命令优先、再普通控制命令（quiesce/remove 在此停止新 RX/TX）；
  ④执行 pollset `epoll_ctl DEL/EV_DELETE` 与 fd close 退役；⑤更新心跳/发布快照。
  slot RETIRED 后至少保留完整一个后续 poll 迭代（且确认 `in_flight==0`，lane 单线程
  天然无跨轮 in-flight）才可复用；任何旧 token 事件在复用前/后都因 generation 不匹配
  丢弃计数。generation 32-bit：wrap（到 0xFFFFFFFF 后再分配）时该 lane 进入
  `DRAINING`，停止新 pair、等活跃 slot 退出后重置 generation 或销毁重建；加
  debug hook 测试 wrap。quiesce/remove 后的旧事件已在 ③ 前处理完；kqueue 已复制
  到用户数组的旧事件同样按 token 丢弃，Epoll kqueue 的 LT/边缘语义均覆盖测试。
- 新 pair `pair_add` 校验 fd：UDP socket、family AF_INET/AF_INET6、合法端口、
  `sock_input==sock_output`、RTCP fd 非 RTP 别名（RTCP 自身可同/异 fd）、fd 未在
  其他 slot/lane 活跃；重复/非法 fd 整体拒绝并计 `pair_add_rejects`。

### 6.6 控制邮箱、关键命令与内存序契约（R3-02/R3-03）

- 每 lane 控制邮箱：关键命令独立有界环（默认 64 槽，pair_add/quiesce/remove/
  tx_ctl/reset_activity），普通命令环（默认 256 槽）；session→lane MPSC 用
  `_Atomic` ring sequence（每槽 `_Atomic uint32_t seq`，producer ticket/CAS 占槽，
  store seq release，consumer load acquire，批处理按序回收）；关键环满立即返回
  `MEDIA_PLANE_BUSY`，普通命令满立即失败/走 legacy，绝不阻塞或丢失关键命令。
  所有命令带 `(pair_token, leg_slot, generation, seq)`；lane 执行前校验 generation
  与状态。
- completion 对象/迟到 ack：每条关键命令分配 refcounted completion（producer 持
  一引用，lane 持一引用直到完成）；生产者等待用条件变量/control wake + 超时；
  超时/cancel 时 producer 置 `_Atomic cancelled` 并释放自己引用；lane 完成后
  store result/done release、唤醒、release 自己的引用；对象在 refcount 0 释放，
  迟到 ack 由 session 以 generation/sequence 拒绝并记录，不触碰已释放对象。
- 唤醒协议（check-then-wait 无丢失）：每 session `_Atomic uint32_t pending_bits`
  + eventfd/pipe；生产者先入队/置 fault bit，再 `atomic_fetch_or(&pending_bits,
  bit, release)`，再写 eventfd（EAGAIN 忽略）；消费者循环：清本地位
  `atomic_exchange(&pending_bits, 0, acq_rel)` → drain 队列/deadline/fault →
  重新 load pending 检查；若需睡眠用带 deadline 的等待（condvar 或 eventfd 读），
  唤醒后重复；消费者在检查与睡眠之间再次检查 pending，保证不会误睡。
- 内存模型：所有跨线程共享控制变量/指针/索引/计数版本必须是 C11 `_Atomic`
  （明确 `relaxed/acquire/release/acq_rel`），禁止普通/`volatile` 双写；64-bit
  字段要求 8 字节对齐（`_Alignas(8)`，依赖 64 位平台；32 位平台关闭 fast path）；
  seqlock 写者：`ver` 奇数（acq_rel）→写字段（非原子但单写者）→release 偶数，
  读者 acquire 读 ver/retry/acquire fence 校验；slot active/generation、邮箱
  seq、事件 head/tail、pending bits 均按上述原子序。私有头
  `switch_media_plane_pvt.h` 必须列出完整 `switch_rtp_t` 字段 ownership 表
  （lane-owned/session-owned/snapshot-only）和结构体 padding/cache-line 布局，
  并在实现前经 C/TSAN 审查。
- FAST_RELAY 期间 session API 白名单（允许）：channel/session 控制/signal/
  messages/private event/hangup/kill、读 stats/get_stats 快照副本、生成 RTCP/
  `tx_ctl`、deadline 注册/等待、eligibility 查询；**禁止/改道**：
  `switch_rtp_read_frame/write_frame`（fast 不调用）、直接 socket send/recv、
  `switch_rtp_set_remote_address`/`set_telephony_event`/`set_cng_pt`/flag
  setter/`ping`/`check_rtcp_and_ice`/`break`/`reset_media_timer`/`destroy` 等
  直写或关闭 API：`break`/reset/设置类走 coordinator 控制事务（多数触发降级），
  `destroy` 必须先 quiesce ack；`switch_rtp_get_stats`/`do_mos` 只读快照/本地副本。
  API 清单与负向测试加入阶段 1 门禁；TSAN 覆盖双线程读写。

## 7. Bridge/会话控制等待与事件等价（R-05/R-06/R-09 冻结）

- FAST_RELAY 下 `audio_bridge_thread` 不调用 read/write media；等待源：
  1) 会话控制事件：hangup/transfer/re-INVITE/UNBRIDGE/bridge 消息/channel 状态/
     private event/kill signal/coordinator token/FAST_ENTER/LEGACY_RESUME；
  2) deadline：RTCP 生成、media_timeout、bridge end timeout、coordinator/handoff
     timeout；
  3) 可靠 fault bit（§4.2/§6.4）；
  唤醒走 §6.6 的 pending_bits + eventfd/pipe + session wake hook；`switch_rtp_break`
  和 channel kill/hangup 必须立即唤醒（不等下一 deadline）。
- 等价清单与 gate（逐项测试）：
  - 进入前必须完成并断言：answered、bridge active、`switch_core_session_media_ack`/
    `switch_ivr_bridge_display`/media ack 事件、lead frames（DEFAULT_LEAD_FRAMES）、
    `CCS_ACTIVE`、`bridge_pre_execute_app`/`api_on_bridge_start`（若设置则不 eligible
    或已在 legacy 完成；本首期列入排除）；
  - FAST 中保留/等价事件：hangup/双挂/原因传播、bridge end、CDR/统计快照、
    transfer/rebridge（先降级 legacy）、private event/UNBRIDGE、channel event、
    media_timeout 挂机、RTCP RECV 事件、deadline 唤醒；`track_duration`/
    `SESSION_HEARTBEAT`/`read_frame_count` 依赖者首期不 eligible（§2）；
    `execute_on_*` 媒体相关首期不 eligible/legacy；DTMF/播放/会议/IVR/转录不 eligible。
  - session 线程在 fast 只做控制/定时/RTCP/统计/事件；任何媒体包发送只有 lane 写；
    RTCP 包发送只经 `tx_ctl`（无每包唤醒，RTCP 低频定时）。空载 CPU 目标：aligned
    Stage0 notimer/proxy idle 水平（≤0.01 cores/10000 legs，Linux 实测旧 proxy
    0.004 cores；最终阈值随 Owner 档位冻结）。

## 8. 基准、oracle 与验收契约（R-03/V3-02/V3-03/V3-07/G1..G6/I-1..I-6/B1..B7）

### 8.1 基线对齐与 Owner 门禁

- **阶段 1 主验收基线唯一：同语义 `proxy_media legacy`**，且 legacy/new 两侧使用
  完全相同的 eligibility/RTCP/timeout/堆配置（分别跑 RTCP-off 与 RTCP-on 两个
  矩阵）；normal ticking/notick 只作为跨阶段/产品参考报告，不允许在阶段 1
  proxy-only 实现上用 normal ticking 作为 10x 通过判据（G1/V3-02）。若 Owner 要
  对 normal ticking 10x，明确列为阶段 2 目标。
- **Owner 决策（2026-12-15 追认）：10x 验收不放宽、不降档；生产档 2000/5000
  calls 的 10x 是阶段 1 目标**。Stage 0 的 epoll-relay floor 只是单线程朴素
  `epoll_wait+recv+sendto` 低批量模型，不是物理墙；Linux `recvmmsg+sendmmsg`
  已实测 5.96µs，且多 lane、批量吸收、busy-poll、io_uring、AF_XDP 等均有优化
  空间。阶段 1 必须用真实 zero-copy lane 实现与生产级 floor 实测证明是否达到
  10x；达不到时按实测差距继续优化实现/floor，不得改口径或把 10x 降档。
- 验收平台/负载矩阵：生产档 Linux 2000 calls（4000 legs，200kpps）与 5000
  calls（10000 legs，500kpps）为目标；macOS 数据保留为平台参考/校准（受线程
  上限约束）。主指标/平台阈值仍需冻结为阶段 1 出口记录，但目标 factor 固定为
  相对同语义 `proxy_media legacy` ≥10x；不得改用 normal ticking 基线。
- 负载与规模口径冻结：`calls`=1 个 bridge pair=2 legs=2 sessions；50 pps/leg
  （双向各 50pps），PCMU/PCMA 20ms；报告必须区分实测档与外推档；Stage 1
  harness 需移除 `MAX_CALLS=800` 限制（按平台/内存预算或分进程），macOS 仍受
  `maxprocperuid` 标注限制；Linux 已有 100/500/2000/5000 calls 数据（1000 calls
  可按需补跑）。
- **统计有效性（G2/I-2/B-2）**：主验收档每模式 legacy/new 至少 5 次交替顺序
  （cooldown 交错，避免热/冷时钟偏差）并交错平台/配置；每 run 记录 loadavg1_start/
  end、host/CPU/频率（可测时）、是否有效；有效 run 规则：`loadavg1_start <=
  max(2.0, 0.25*ncpu)`、目标 pps 实际偏差 ≤1%（不能达目标则无效）、path_proof/
  oracle 全绿、无未声明丢包/错误、sender tx_errors=0；无效 run 剔除并记录，报告
  median、min–max、IQR、95% CI（n≥5）；阈值冻结用保守下界（baseline 低分位对应
  更严格目标）或明确规则；验收脚本对噪声/无效 run 非零退出，不静默接受。
- **测量窗口**：主验收每 run ≥4s measure + ≥2s warmup + ≥10s idle（或 Owner
  书面同意缩短并记录）；诊断 quick run 必须标记 `acceptance:false`，不可混入
  主表。计数边界：warmup 后 baseline snapshot，measure 结束 snapshot，idle 由
  `stop_tx` 后 drain 100ms 再测；计数只统计窗口差分。
- **主指标冻结（I-4/B-4）**：JSON 同时产出：
  - `fs_rx_rtp_valid`（FS socket 成功读取且通过合法性校验的入向 RTP 包）、
    `fs_tx_rtp_attempt/success/drop`、`peer_tx_rtp`、`peer_rx_forwarded`、各层
    drop（bad_*/source/oversize/short/tx_drops/quiesce_drops/rtcp_event_drops）；
  - 主验收指标 **`cpu_us_per_peer_forwarded_pkt`** = FS 进程 CPU（`RUSAGE_SELF`，
    不含 peer）/ measure 窗口 peer 收到并逐包校验通过的转发 RTP 包 `peer_rx_forwarded`；
    明确旧字段 `cpu_us_per_rx_pkt` 是兼容别名，不再称“FS RX”；另 报告
    `cpu_us_per_fs_rx_valid_pkt`；`processed-pkt` 明确为 `(peer_tx + peer_rx)` 双向
    各计一次，不作 10x 判据；失败/过载注入场景单列 per-pkt 与 drop 计数，验收
    仅用 lossless 有效 run 的主指标。
- **RTCP 覆盖（V3-01/V3-02/G5）**：阶段 1 harness 在主场景同时跑 RTCP-off 与
  RTCP-on（独立双 socket、周期 SR/RR、BYE、丢包/乱序注入），RTCP-on 的
  `tx_ctl`/快照/事件生成 CPU 必须计入 FS CPU 分子、分母只计 RTP 包并同时报告
  RTCP 包数/秒；oracle 覆盖 §4 字段与事件。

### 8.2 平台下界方法（G3/I-1/B-1；按 Owner 要求扩展）

- 现有 `net_floor` 的 flood `recv/relay/recvmmsg` 标注为 raw single-socket syscall
  reference（必须同时报告 received/sent 与丢包率）；epoll 模式标注为同机
  paced single-lane naive empirical floor。**该 naive epoll-relay 不是物理墙**，
  不得据此得出“10x 不可达”结论。
- 阶段 1 必须补测 **production-like 多 lane floor**：覆盖 1000/4000/10000
  sockets（对应 500/2000/5000 calls）、50pps/腿 paced、多 lane 线程
  （L=1,2,4,8,...）、同族 alias fd、最小 12B 头解析/改写，均要求真实 offered
  load（2000 calls 200kpps、5000 calls 500kpps）与记录 offered/received/drop/
  events-per-poll/包批大小/syscall 分类；至少覆盖：
  1. 多 lane `epoll_wait+recvfrom+sendto`（alias fd）；
  2. 多 lane `epoll_wait+recvmmsg+sendmmsg`（批量吸收，batch 1..32，按 fd burst
     条件触发）；
  3. busy-poll 变体（短时轮询/epoll busy-poll，注意 CPU 计入分子）；
  4. 评估/原型 io_uring multishot recv/send 或 AF_XDP 可行性（若采用，输出
     per-pkt 成本、安装/复杂度与回退路径，不得只给估算）。
- 记录每包 syscall 数、批大小分布、lane 间负载、丢包与 p99；只有生产级 lane
  floor 与真实 zero-copy lane 数据用于证明 10x；若仍低于 10x，按实测差距继续
  优化 lane/floor（多 lane、批量、busy-poll/io_uring/AF_XDP 等），不得改口径。

### 8.3 Stage 0 harness/oracle 门禁修正（V3-03/G6/I-5/B-5/B-6）

以下为阶段 1 harness 必须落地的契约（当前 Stage 0 数据为骨架初值，不满足最终
硬门禁；实现阶段 1 前先更新工具并复跑基线）：

- `path_proof.ok && oracle.ok` 都进入进程退出码；`oracle.ok` 必须包含结构门禁
  `bad_version/bad_pt(按协商 PT 白名单参数化)/bad_len/bad_frame_len/bad_ccxp/
  source_drops/seq_gaps/ssrc_changes/payload_mismatch/marker_mismatch/seq_map/
  ts_map/ssrc_map/pt_map`；畸形/注入 negative 用例单独标记 allowed 字段，其它
  一律 fail；`seq_gaps` 等不得再被排除。
- payload 改为**逐包唯一可验证模式**（含 leg/seq/nonce 或 hash），oracle 保存
  输入/输出逐 seq 期望表验证字节保序、重复/错序/截断/改写；PT 白名单参数化支持
  PCMU/PCMA；ts 规则按 mode 冻结：proxy/fast 期望 ts 原样/固定步进（结构门禁
  ts_jumps=0），normal ticking 的现行 ts_jumps/stats_in-out 差值必须在阶段 2 使用前
  做逐包 trace 归因（flush/CNG/丢包/时间戳重写），不得作为合法基线的未解释差异；
  阶段 1 proxy oracle 不使用 normal ticking 数据。
- JSON schema v1（阶段 1 落盘/校验）：`schema_version`, run_id/timestamp,
  host/kernel/CPU/cores/freq/loadavg_start/end, commit, binary/lib sha256,
  CFLAGS/config snapshot, offered/actual pps, sender CPU/errors, FS rx/tx/drop
  分层计数, RTCP 配置/统计, path_proof, oracle, 主指标别名, syscall/pkt 分类
  （Linux perf/eBPF 或 lane 内置计数；macOS 明确不可测替代）、RSS 峰值/稳态/
  每 leg、p50/p99/p999 延迟（peer 在共享 ring 记 send 时间戳，按 seq 配对计算，
  不改包字节）、ctx_vol/invol、idle 窗口、有效 run 标记/失败原因。
- `run_stage0`/阶段 1 runner：动态分配端口、不得覆盖已有数据目录、逐 run schema
  校验、`path_proof && oracle && pps 偏差 && loss 阈值` 任一失败即停、非零退出并
  保留 JSON/日志/perf/sched 失败证据；输出 median/IQR/min-max/CI 汇总。
- 新增差分 oracle：同一输入流并行跑 real legacy proxy 与 new dataplane，逐包比较
  归一化映射（payload 逐字节、PT、seq 映射、SSRC 映射、timestamp、marker）；RTCP
  按 §4 独立 RFC 断言 + 事件字段对照；negative/failure 矩阵：sendto EAGAIN/
  ENOBUFS 注入、畸形/CC/X/P/未知 PT/帧长变化/SSRC 变化、带 telephone-event/CN/
  AUTOADJ 未清的 negative eligibility、普通 bridge negative、pair 并发切换/
  双方挂机、队列/池溢出、RTCP 队列溢出、lane 故障/心跳超时/ack cancel/迟到 ack、
  slot 复用/旧事件/ generation wrap、长 churn/soak 与 fd/RSS 泄漏。

### 8.4 文档/标签一致性（G7/B-7）

- 基线名称统一：`normal ticking`、`normal notick`、`proxy_media(non-timer)`；
  历史文件名中的 `proxy-ticking` 保留但报告/表格标注实际 `timer_legs=0`。
- v3 的 §9 引用改为 v4 §8；v2 I/O 继承条款显式列在本文件 §6.1/§8 与 §1.3；
  Owner 阈值确认模板要求平台/负载/RTCP/主指标/重复规则签字后才开始阶段 1 编码。

## 9. 阶段与门禁

- 阶段 0：已完成 macOS/Linux 真实基线 + Zig Linux 构建/parity（26/26）+ 校准
  报告；基础 harness/oracle 可作证据，但上述 §8.3 的 schema/门禁/差分/Rtcp/latency
  扩展需在阶段 1 测量前先落地并复跑基线。
- 阶段 1（Owner 已定生产档 2000/5000 calls 10x 固定目标；第四轮聚焦复审关闭
  残余后启动）：先补测多 lane+recvmmsg/sendmmsg 等生产级 floor，再实现 lane
  内零拷贝数据面内核、同 lane pair 握手/状态机、RTCP 有意修正、deadline/timeout、
  C11 内存序、quarantine/supervisor、§8.3 harness/oracle 与
  TSAN/ASAN/UBSAN/fuzz 门禁；真实实现按实测差距持续优化直到达到 10x 目标；
  默认 off、不改普通 bridge/DTMF/CN/SRTP/ICE/录音。
- 阶段 2：普通 bridge（normal ticking oracle）、DTMF/CN 单写者、RTCP 扩展等另评；
  阶段 3 录音 async tap 另评；每阶段独立多角色审查 + QA 后提交，不 push。
